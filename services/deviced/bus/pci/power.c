/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * Switches a PCI function on before its driver starts. See power.h.
 *
 * The order is that of Linux v6.12 (pci_power_up, pci_set_full_power_state and
 * pci_restore_bars in drivers/pci/pci.c):
 * 1. Read the power state. Nothing more happens in D0.
 * 2. Run _PS0 of the function's ACPI node. Firmware may do more in it than change the
 *    state.
 * 3. Read the state again. If it is still not D0, write D0 to the register, wait and
 *    read once more.
 * 4. Write every BAR again from deviced's record. A function may lose its BARs on the way
 *    from D3 to D0, and a firmware method may clear them.
 *
 * Linux goes on with a function that does not reach D0. deviced gives it no driver.
 *
 * Each access holds the PCI critical section. It is not held for _PS0, as the method may
 * access configuration space through deviced itself, nor for the wait.
 */

//#define __TRACE

#include <bus/pci/acpi-node.h>
#include <bus/pci/bars.h>
#include <bus/pci/config.h>
#include <bus/pci/device.h>
#include <bus/pci/host-private.h>
#include <bus/pci/power.h>
#include <os/syslog.h>
#include <os/usched/job.h>
#include <stdio.h>

// How long a function is left alone after a write that takes it from D3 to D0. Linux waits
// as long (PCI_PM_D3HOT_WAIT). It waits less from D1 and D2, which get the same time here.
#define __POWER_ON_DELAY_US (10U * 1000U)

// What a register reads when the function does not answer.
#define __NO_ANSWER 0xFFFFU

// The length of a list of all BAR numbers, "0 1 2 3 4 5", with the ending zero.
#define __BAR_LIST_LENGTH (PCI_BAR_COUNT * 2U)

/**
 * What came of _PS0.
 */
enum __PowerMethod {
    // The function has no ACPI node, or its node has no _PS0.
    __PowerMethodMissing,
    __PowerMethodRan,
    __PowerMethodFailed
};

// Reads the power register at offset. Its state is D0 when the two low bits are 0.
static uint16_t
__ReadPower(
    _In_ PciDevice_t* device,
    _In_ unsigned int offset)
{
    uint16_t value;

    PciCriticalSectionEnter();
    value = PciRead16(device->Host, device->Bus, device->Slot, device->Function, offset);
    PciCriticalSectionLeave();
    return value;
}

// Finds the power register of a function. Returns 0 when the function has none.
static unsigned int
__FindPowerRegister(
    _In_ PciDevice_t* device)
{
    unsigned int capability;

    PciCriticalSectionEnter();
    capability = PciFindCapability(device->Host, device->Bus, device->Slot, device->Function, PCI_CAPABILITY_ID_POWER);
    PciCriticalSectionLeave();
    return capability != 0 ? capability + PCI_POWER_CONTROL_OFFSET : 0;
}

// Runs _PS0. A failure does not end the power step, as the register may still work.
// Linux ignores it as well.
static enum __PowerMethod
__RunMethod(
    _In_ PciDevice_t* device)
{
    oserr_t status;

    status = PciAcpiNodePowerOn(device);
    if (status == OS_ENOENT) {
        return __PowerMethodMissing;
    }
    if (status != OS_EOK) {
        WARNING("PciPowerOn: _PS0 of %u:%u:%u.%u failed (%u), the power register is used alone",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function, status);
        return __PowerMethodFailed;
    }
    return __PowerMethodRan;
}

static const char*
__MethodName(
    _In_ enum __PowerMethod method)
{
    switch (method) {
        case __PowerMethodMissing: return "no _PS0";
        case __PowerMethodRan:     return "_PS0 ran";
        case __PowerMethodFailed:  return "_PS0 failed";
    }
    return "unknown";
}

// Writes D0 to the power register and waits until the function may be used.
static oserr_t
__WritePower(
    _In_ PciDevice_t* device,
    _In_ unsigned int offset)
{
    int status;

    PciCriticalSectionEnter();
    PciWrite16(device->Host, device->Bus, device->Slot, device->Function, offset, 0);
    PciCriticalSectionLeave();

    // The function must not be accessed before the time is over.
    status = usched_job_sleep_us(__POWER_ON_DELAY_US);
    if (status != 0) {
        ERROR("PciPowerOn: the wait for %u:%u:%u.%u failed (%i), it gets no driver",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function, status);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

// Lists the BARs of a mask by number, or "none".
static void
__ListBars(
    _In_  unsigned int bars,
    _Out_ char         text[__BAR_LIST_LENGTH])
{
    size_t used = 0;

    if (bars == 0) {
        snprintf(text, __BAR_LIST_LENGTH, "none");
        return;
    }
    for (unsigned int i = 0; i < PCI_BAR_COUNT; i++) {
        if (bars & (1U << i)) {
            used += (size_t)snprintf(&text[used], __BAR_LIST_LENGTH - used, "%s%u", used != 0 ? " " : "", i);
        }
    }
}

oserr_t
PciPowerOn(
    _InOut_ PciDevice_t* device)
{
    char               bars[__BAR_LIST_LENGTH];
    const char*        written = "was not needed";
    enum __PowerMethod method;
    unsigned int       offset;
    unsigned int       restored;
    unsigned int       oldState;
    uint16_t           power;
    oserr_t            status;

    offset = __FindPowerRegister(device);
    if (offset == 0) {
        TRACE("PciPowerOn: %u:%u:%u.%u has no power management capability",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function);
        return OS_EOK;
    }

    power = __ReadPower(device, offset);
    oldState = power & PCI_POWER_STATE_MASK;
    if (oldState == 0) {
        return OS_EOK;
    }

    method = __RunMethod(device);
    power = __ReadPower(device, offset);
    if (power != __NO_ANSWER && (power & PCI_POWER_STATE_MASK) != 0) {
        // Logs its own failure.
        status = __WritePower(device, offset);
        if (status != OS_EOK) {
            return status;
        }
        written = "was written";
        power = __ReadPower(device, offset);
    }

    // A register that reads all ones is not in D0 either.
    if ((power & PCI_POWER_STATE_MASK) != 0) {
        ERROR("PCI %u:%u:%u.%u can't be switched on from D%u, it gets no driver: %s, the power register %s and reads 0x%x",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function, oldState,
            __MethodName(method), written, power);
        return OS_EDEVFAULT;
    }

    status = PciRestoreBars(device, &restored);
    if (status != OS_EOK) {
        ERROR("PCI %u:%u:%u.%u gets no driver, a BAR did not take its address after D%u (%u)",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function, oldState, status);
        return status;
    }

    __ListBars(restored, bars);
    DEBUG("PCI %u:%u:%u.%u is switched on from D%u: %s, the power register %s, BARs written: %s",
        device->Host->Identification.Segment, device->Bus, device->Slot, device->Function, oldState,
        __MethodName(method), written, bars);
    return OS_EOK;
}

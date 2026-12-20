/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * The V3D power domain and reset of the power management (pm) block of the
 * BCM2711 (Raspberry Pi 4) and BCM2712 (Raspberry Pi 5).
 *
 * The V3D node names "power-domains = <&pm 1>" (GRAFX_V3D) and
 * "resets = <&pm 0>" (V3D). The driver serves only those two numbers. Every
 * other domain and reset is refused with OS_EINVALPARAMS, so a device that
 * names one fails its prepare.
 *
 * The kernel uses the same block: kernel/arch/aarch64/boards/rpi/power.c
 * writes its watchdog registers (PM_RSTC, PM_RSTS, PM_WDOG at 0x1c to 0x24)
 * for a reboot and a power off. The driver writes only the GRAFX register and
 * the bridge, and must leave the watchdog registers alone.
 *
 * The hardware:
 * - One bit switches the GPU: bit 6 (V3DRSTN) of the GRAFX register of the
 *   pm block. Set lets the GPU out of reset, clear holds it in reset. The
 *   register is at 0x10c on the BCM2711 and at 0x304 on the BCM2712.
 * - Every write to the pm block and to a bridge block must carry the
 *   password 0x5a000000 in its top byte. The hardware ignores a write
 *   without it. The value written is (value & 0x00ffffff) | 0x5a000000.
 * - On the BCM2711 the GPU reaches the rest of the chip through a bus bridge
 *   in the "rpivid_asb" range. The bridge has a master side (control
 *   register at 0x0c) and a slave side (0x08). In a control register, bit 0
 *   asks the side to stop and bit 1 reports that it has stopped. The
 *   register at 0x20 reads 0x62726467 ("brdg") when the bridge is there.
 *   The tree gives this range 0x20 bytes, so the identity register sits
 *   just after its end, in the same 4 KiB page. deviced publishes the range
 *   with 0x24 bytes (firmware/boards/bcm.c).
 * - The BCM2712 has no such bridge.
 *
 * Power on, done by the deassert of reset 0:
 * 1. Set bit 6 of the GRAFX register.
 * 2. BCM2711: clear the stop request of the master side, then wait until it
 *    reports that it runs (bit 1 reads 0).
 * 3. BCM2711: the same for the slave side.
 * Power off, done by the assert of reset 0, is the reverse: stop the slave
 * side and wait until bit 1 reads 1, the same for the master side, then
 * clear bit 6.
 *
 * Linux waits at most 1 microsecond for a bridge to answer. The driver reads
 * the control register up to PM_BRIDGE_ACKNOWLEDGE_READS times without
 * sleeping. Each read crosses the bus, so this waits far longer than Linux
 * would and still answers deviced well inside its deadline.
 *
 * Order that this block relies on:
 * The GPU's clock (firmware clock 5) must run while bit 6 changes and while
 * the bridge stops or starts. deviced gives that order:
 * firmware/bindings/dependencies.c records the dependencies of a node by
 * kind (power domains, supplies, clocks, resets), and
 * dependency/consumer/prepare.c acquires the plan in that order and releases
 * it in reverse order. So the clock is switched on before reset 0 is
 * deasserted, and switched off only after it is asserted again. The power
 * domain is switched on before the clock, which is why it does no work.
 *
 * Power domain 1 is accepted and does nothing. The only switch this domain
 * has is the reset bit, which reset 0 handles. On the BCM2711 the parent
 * GRAFX domain needs no work either: when "rpivid_asb" exists, the firmware
 * has already powered it.
 *
 * Users of reset 0: deviced counts them (dependency/controller/switch-owner.c)
 * and sends the deassert for the first and the assert for the last. Until
 * 2026-12-20 deviced's own pm owner let one device at a time hold reset 0
 * and refused a second with OS_EBUSY. No bundled tree has a second device
 * that names it. A driver resets the GPU with DeviceReset, or with
 * DeviceStop followed by DevicePrepare.
 *
 * No register access before the first request: setup maps the ranges and
 * reads nothing. QEMU's raspi4b machine reads zero from the bridge identity
 * register, so a power on there fails with OS_EDEVFAULT before anything is
 * written.
 *
 * Failures:
 * - A bridge whose identity register reads anything else than 0x62726467
 *   fails the power on with OS_EDEVFAULT before anything is written.
 * - A bridge side that does not answer in time fails the step with
 *   OS_ETIMEOUT. The driver then undoes, in reverse order, every step it has
 *   done, the failed step included, because its write may have reached the
 *   hardware. A failed power on ends with the GPU powered off, and a failed
 *   power off ends with the GPU powered on, and deviced keeps its token for
 *   a retry.
 * - When a step of that undo fails as well, the driver logs it, still runs
 *   the remaining undo steps, and marks the GPU as faulted. The driver then
 *   no longer knows the state of the bridge, and an access through a bridge
 *   that is half stopped can hang the bus. A faulted GPU is never powered on
 *   again. Every later power on fails with OS_EDEVFAULT. Only a power off
 *   that completes in full clears the fault.
 */

#include <ddk/utils.h>
#include <string.h>

#include "pm.h"

/**
 * @brief The steps of a power on, in the order a power on runs them. A power
 * off runs them from last to first. The BCM2712 skips the bridge steps.
 */
enum __PmStep {
    __PmStepResetBit = 0,
    __PmStepMaster,
    __PmStepSlave,
    __PmStepCount
};

static const char* const g_pmStepNames[__PmStepCount] = {
    "reset bit",
    "bridge master side",
    "bridge slave side"
};

/**
 * @brief The direction of a step: towards a running GPU, or towards a GPU
 * held in reset.
 */
enum __PmDirection {
    __PmDirectionOff,
    __PmDirectionOn
};

// Finds a name in the "reg-names" list of a node. The position in the list
// is the index of the range in the device's resources.
static oserr_t
__FindRange(
    _In_  const DeviceFirmwareNode_t* node,
    _In_  const char*                 name,
    _Out_ uint32_t*                   index)
{
    const char* names;
    uint32_t    length;
    uint32_t    offset = 0;
    uint32_t    position = 0;

    names = (const char*)DeviceFirmwareNodeProperty(node, "reg-names", &length);
    if (names == NULL || length == 0 || names[length - 1] != '\0') {
        return OS_ENOTSUPPORTED;
    }

    while (offset < length) {
        if (strcmp(names + offset, name) == 0) {
            *index = position;
            return OS_EOK;
        }
        offset += (uint32_t)strlen(names + offset) + 1;
        position++;
    }
    return OS_ENOTSUPPORTED;
}

oserr_t
PmDescribe(
    _Out_ PmBlock_t*                  block,
    _In_  uuid_t                      deviceId,
    _In_  enum PmChip                 chip,
    _In_  const DeviceFirmwareNode_t* node)
{
    oserr_t oserr;

    memset(block, 0, sizeof(*block));
    block->DeviceId = deviceId;
    block->Chip = chip;
    block->GrafxOffset = chip == PmChipBcm2711 ? PM_GRAFX_BCM2711 : PM_GRAFX_BCM2712;
    block->Gpu = PmGpuOff;

    oserr = __FindRange(node, "pm", &block->PmRange);
    if (oserr != OS_EOK) {
        ERROR("BRCM-SOC %u: the pm node has no register range named pm", deviceId);
        return oserr;
    }

    // Without "rpivid_asb" the GPU's bridge sits elsewhere and the parent
    // domain needs work of its own. Only the trees that have it are served.
    if (chip == PmChipBcm2711) {
        oserr = __FindRange(node, "rpivid_asb", &block->BridgeRange);
        if (oserr != OS_EOK) {
            ERROR("BRCM-SOC %u: the pm node has no register range named rpivid_asb", deviceId);
            return oserr;
        }
    }
    return OS_EOK;
}

static oserr_t
__CheckWindow(
    _In_ PmBlock_t*  block,
    _In_ DeviceIo_t* window,
    _In_ const char* name,
    _In_ size_t      needed)
{
    if (window->Type != DeviceIoMemoryBased || window->Access.Memory.Length < needed) {
        ERROR("BRCM-SOC %u: the pm range %s needs a memory window of %zu bytes (type %u, length %zu)",
              block->DeviceId, name, needed, window->Type,
              window->Type == DeviceIoMemoryBased ? window->Access.Memory.Length : 0);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

oserr_t
PmAttach(
    _InOut_ PmBlock_t*  block,
    _In_    DeviceIo_t* pm,
    _In_    DeviceIo_t* bridge)
{
    oserr_t oserr;

    oserr = __CheckWindow(block, pm, "pm", block->GrafxOffset + 4U);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (block->Chip == PmChipBcm2711) {
        if (bridge == NULL) {
            ERROR("BRCM-SOC %u: the pm block of the BCM2711 has no bridge window", block->DeviceId);
            return OS_ENOTSUPPORTED;
        }

        oserr = __CheckWindow(block, bridge, "rpivid_asb", PM_BRIDGE_MINIMUM_LENGTH);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }

    block->Pm = pm;
    block->Bridge = block->Chip == PmChipBcm2711 ? bridge : NULL;
    return OS_EOK;
}

static uint32_t
__PmRead(
    _In_ DeviceIo_t* window,
    _In_ uint32_t    offset)
{
    return (uint32_t)DeviceIoRead(window, offset, sizeof(uint32_t));
}

// Writes value with the password in its top byte.
static oserr_t
__PmWrite(
    _In_ PmBlock_t*  block,
    _In_ DeviceIo_t* window,
    _In_ uint32_t    offset,
    _In_ uint32_t    value)
{
    oserr_t oserr;

    oserr = DeviceIoWrite(window, offset, (value & PM_PASSWORD_MASK) | PM_PASSWORD, sizeof(uint32_t));
    if (oserr != OS_EOK) {
        ERROR("BRCM-SOC %u: pm register 0x%x could not be written: %u", block->DeviceId, offset, oserr);
        return oserr;
    }
    return OS_EOK;
}

// Sets (on) or clears (off) bit 6 of the GRAFX register. The other bits
// are written back as they were read.
static oserr_t
__PmResetBit(
    _In_ PmBlock_t*         block,
    _In_ enum __PmDirection direction)
{
    uint32_t value;

    value = __PmRead(block->Pm, block->GrafxOffset);
    if (direction == __PmDirectionOn) {
        value |= PM_GRAFX_V3D_RUN;
    } else {
        value &= ~PM_GRAFX_V3D_RUN;
    }
    return __PmWrite(block, block->Pm, block->GrafxOffset, value);
}

// Starts (on) or stops (off) one side of the bus bridge, then waits until
// the side reports the new state: bit 1 reads 0 for a running side and 1 for
// a stopped side.
static oserr_t
__PmBridgeSide(
    _In_ PmBlock_t*         block,
    _In_ uint32_t           control,
    _In_ enum __PmDirection direction)
{
    uint32_t value;
    oserr_t  oserr;

    value = __PmRead(block->Bridge, control);
    if (direction == __PmDirectionOn) {
        value &= ~PM_BRIDGE_STOP_REQUEST;
    } else {
        value |= PM_BRIDGE_STOP_REQUEST;
    }

    oserr = __PmWrite(block, block->Bridge, control, value);
    if (oserr != OS_EOK) {
        return oserr;
    }

    for (uint32_t i = 0; i < PM_BRIDGE_ACKNOWLEDGE_READS; i++) {
        value = __PmRead(block->Bridge, control);
        if (direction == __PmDirectionOn && !(value & PM_BRIDGE_STOP_ACKNOWLEDGE)) {
            return OS_EOK;
        }
        if (direction == __PmDirectionOff && (value & PM_BRIDGE_STOP_ACKNOWLEDGE)) {
            return OS_EOK;
        }
    }
    return OS_ETIMEOUT;
}

// Runs one step in one direction. Logs a failure with the step's name.
static oserr_t
__PmStep(
    _In_ PmBlock_t*         block,
    _In_ enum __PmStep      step,
    _In_ enum __PmDirection direction)
{
    oserr_t oserr;

    switch (step) {
        case __PmStepResetBit:
            oserr = __PmResetBit(block, direction);
            break;
        case __PmStepMaster:
            if (block->Chip != PmChipBcm2711) {
                return OS_EOK;
            }
            oserr = __PmBridgeSide(block, PM_BRIDGE_MASTER_CONTROL, direction);
            break;
        case __PmStepSlave:
            if (block->Chip != PmChipBcm2711) {
                return OS_EOK;
            }
            oserr = __PmBridgeSide(block, PM_BRIDGE_SLAVE_CONTROL, direction);
            break;
        default:
            oserr = OS_EINVALPARAMS;
            break;
    }

    if (oserr != OS_EOK) {
        ERROR("BRCM-SOC %u: V3D %s could not be switched %s: %u", block->DeviceId, g_pmStepNames[step],
              direction == __PmDirectionOn ? "on" : "off", oserr);
        return oserr;
    }
    return OS_EOK;
}

// Undoes a power on that failed at step failed: steps failed down to the
// first, switched off. Every undo step runs even if an earlier one failed.
static void
__PmUndoPowerOn(
    _In_ PmBlock_t* block,
    _In_ int        failed)
{
    enum PmGpu result = PmGpuOff;

    for (int step = failed; step >= 0; step--) {
        if (__PmStep(block, (enum __PmStep)step, __PmDirectionOff) != OS_EOK) {
            result = PmGpuFaulted;
        }
    }

    if (result == PmGpuFaulted) {
        ERROR("BRCM-SOC %u: V3D could not be powered off again, it will not be powered on until a power off completes",
              block->DeviceId);
    }
    block->Gpu = result;
}

// Undoes a power off that failed at step failed: steps failed up to the
// last, switched on again. Every undo step runs even if an earlier one failed.
static void
__PmUndoPowerOff(
    _In_ PmBlock_t* block,
    _In_ int        failed)
{
    enum PmGpu result = PmGpuOn;

    for (int step = failed; step < __PmStepCount; step++) {
        if (__PmStep(block, (enum __PmStep)step, __PmDirectionOn) != OS_EOK) {
            result = PmGpuFaulted;
        }
    }

    if (result == PmGpuFaulted) {
        ERROR("BRCM-SOC %u: V3D could not be powered on again, it will not be powered on until a power off completes",
              block->DeviceId);
    }
    block->Gpu = result;
}

// Steps of a power on: the identity of the bridge, then reset bit, master
// side, slave side. The GPU's clock already runs, see the file description.
static oserr_t
__PmPowerOn(
    _In_ PmBlock_t* block)
{
    uint32_t identity;
    oserr_t  oserr;

    if (block->Gpu == PmGpuFaulted) {
        ERROR("BRCM-SOC %u: V3D faulted earlier and stays off", block->DeviceId);
        return OS_EDEVFAULT;
    }

    // The bridge must answer with its identity before anything is written.
    if (block->Chip == PmChipBcm2711) {
        identity = __PmRead(block->Bridge, PM_BRIDGE_IDENTITY);
        if (identity != PM_BRIDGE_IDENTITY_VALUE) {
            ERROR("BRCM-SOC %u: V3D bus bridge reads identity 0x%x, expected 0x%x, the GPU stays off",
                  block->DeviceId, identity, PM_BRIDGE_IDENTITY_VALUE);
            return OS_EDEVFAULT;
        }
    }

    for (int step = 0; step < __PmStepCount; step++) {
        oserr = __PmStep(block, (enum __PmStep)step, __PmDirectionOn);
        if (oserr != OS_EOK) {
            __PmUndoPowerOn(block, step);
            return oserr;
        }
    }
    block->Gpu = PmGpuOn;
    return OS_EOK;
}

// Steps of a power off: slave side, master side, reset bit. Each bridge side
// stops before the GPU goes into reset.
static oserr_t
__PmPowerOff(
    _In_ PmBlock_t* block)
{
    oserr_t oserr;

    for (int step = __PmStepCount - 1; step >= 0; step--) {
        oserr = __PmStep(block, (enum __PmStep)step, __PmDirectionOff);
        if (oserr != OS_EOK) {
            __PmUndoPowerOff(block, step);
            return oserr;
        }
    }
    block->Gpu = PmGpuOff;
    return OS_EOK;
}

oserr_t
PmDomainSetEnabled(
    _In_ PmBlock_t* block,
    _In_ uint32_t   domain,
    _In_ int        enabled)
{
    (void)enabled;

    if (domain != PM_DOMAIN_GRAFX_V3D) {
        ERROR("BRCM-SOC %u: the pm block serves power domain %u only, not %u",
              block->DeviceId, PM_DOMAIN_GRAFX_V3D, domain);
        return OS_EINVALPARAMS;
    }

    // Power domain 1 changes nothing, see the file description.
    return OS_EOK;
}

oserr_t
PmResetSet(
    _In_ PmBlock_t* block,
    _In_ uint32_t   reset,
    _In_ int        asserted)
{
    if (reset != PM_RESET_V3D) {
        ERROR("BRCM-SOC %u: the pm block serves reset %u only, not %u", block->DeviceId, PM_RESET_V3D, reset);
        return OS_EINVALPARAMS;
    }

    // Both log and undo their own failure.
    if (asserted) {
        return __PmPowerOff(block);
    }
    return __PmPowerOn(block);
}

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
 * The board hooks of a PCI SDHCI host. See pci.h.
 *
 * Logging: each failure is logged once here, with the device ID. The engine
 * propagates the error without logging it again.
 */

#define __TRACE
#include <ddk/devices/bus.h>
#include <ddk/utils.h>

#include "variants/standard.h"
#include "controller.h"
#include "pci.h"
#include "registers.h"

// A PCI function has six BARs, numbered 0 to 5.
#define __PCI_BAR_COUNT 6U

static oserr_t
__ReadSlotInformation(
    _In_  SDHCIController_t* controller,
    _Out_ uint8_t*           slotInformationOut)
{
    size_t  value = 0;
    oserr_t status;

    // The slot information byte is in PCI configuration space, not in the
    // register window, so it is read through deviced.
    status = DeviceIoctlEx(
        controller->Device->Id,
        DEVICEMANAGER_IOCTL_EXT_READ,
        SDHCI_PCI_SLOT_INFO,
        &value,
        sizeof(uint8_t)
    );
    if (status != OS_EOK) {
        ERROR("SDHCI %u: reading the PCI slot information failed: %u",
            controller->Device->Id, status);
        return status;
    }
    *slotInformationOut = (uint8_t)value;
    return OS_EOK;
}

static oserr_t
__FindResource(
    _In_  SDHCIController_t*            controller,
    _In_  const struct DeviceResources* resources,
    _In_  const DeviceIo_t*             barIo,
    _In_  uint32_t                      bar,
    _Out_ DeviceIo_t*                   registersOut)
{
    uint32_t i;

    // Use the BAR only when deviced also lists it as a resource of this
    // device, which means the driver may map it.
    for (i = 0; i < resources->Count && i < DEVICE_MAX_REGISTERS; i++) {
        if (resources->Registers[i].Id == barIo->Id) {
            *registersOut = resources->Registers[i];
            return OS_EOK;
        }
    }
    ERROR("SDHCI %u: BAR %u is not among the %u device resources",
        controller->Device->Id, bar, resources->Count);
    return OS_ENOENT;
}

static oserr_t
__SelectRegisters(
    _In_  SDHCIController_t*            controller,
    _In_  const struct DeviceResources* resources,
    _Out_ DeviceIo_t*                   registersOut)
{
    const BusDevice_t* busDevice;
    const DeviceIo_t*  barIo;
    uint8_t            slotInformation;
    uint32_t           firstBar;
    uint32_t           slotCount;
    oserr_t            status;

    busDevice = (const BusDevice_t*)controller->Device;
    if (controller->Device->Length != sizeof(BusDevice_t) || busDevice->Type != BusTypePci) {
        ERROR("SDHCI %u: the PCI slot needs a PCI device", controller->Device->Id);
        return OS_ENOTSUPPORTED;
    }

    status = __ReadSlotInformation(controller, &slotInformation);
    if (status != OS_EOK) {
        return status;
    }

    firstBar = slotInformation & SDHCI_PCI_SLOT_INFO_FIRST_BAR_MASK;
    slotCount = ((slotInformation & SDHCI_PCI_SLOT_INFO_SLOTS_MASK) >> SDHCI_PCI_SLOT_INFO_SLOTS_SHIFT) + 1U;
    TRACE("SDHCI %u: PCI slot information 0x%02x: %u slot(s), first slot in BAR %u",
        controller->Device->Id, slotInformation, slotCount, firstBar);
    if (slotCount > 1) {
        WARNING("SDHCI %u: host has %u slots, only the first one is used",
            controller->Device->Id, slotCount);
    }

    if (firstBar >= __PCI_BAR_COUNT) {
        ERROR("SDHCI %u: slot information names BAR %u, which does not exist",
            controller->Device->Id, firstBar);
        return OS_ENOTSUPPORTED;
    }

    barIo = &busDevice->IoSpaces[firstBar];
    if (barIo->Type != DeviceIoMemoryBased) {
        ERROR("SDHCI %u: BAR %u is not a memory BAR (type %u)",
            controller->Device->Id, firstBar, barIo->Type);
        return OS_ENOTSUPPORTED;
    }
    if (barIo->Access.Memory.Length < SDHCI_REGISTER_WINDOW_SIZE) {
        ERROR("SDHCI %u: BAR %u is %u bytes, the register map needs %u",
            controller->Device->Id, firstBar,
            (uint32_t)barIo->Access.Memory.Length, SDHCI_REGISTER_WINDOW_SIZE);
        return OS_ENOTSUPPORTED;
    }
    return __FindResource(controller, resources, barIo, firstBar, registersOut);
}


static oserr_t
__SetCardPower(
    _In_ SDHCIController_t* controller,
    _In_ enum SDBusPower    power)
{
    // On a PCI host the power control register switches the card supply, and
    // the engine writes it. There is no separate step.
    (void)controller;
    (void)power;
    return OS_EOK;
}

static oserr_t
__DescribeBoard(
    _In_  SDHCIController_t*         controller,
    _In_  const SDHCICapabilities_t* capabilities,
    _Out_ SDHCIBoardValues_t*        valuesOut)
{
    bool removable = (capabilities->HostFlags & SD_HOST_FLAG_REMOVABLE) != 0;

    // A PCI host does not say how its slot is wired, so the values come from
    // the capability register's slot type. A removable slot holds SD cards,
    // which use at most four lines, and has a write protect switch. An
    // embedded slot holds a soldered device, which may use all eight lines
    // the host supports. The present state register reports the card on
    // every PCI slot. The controller moves the lines from 3.3 V to 1.8 V
    // itself when the 1.8 V bit of host control 2 is set, so every PCI slot
    // can switch them (SDHCI_BOARD_SIGNAL_SWITCH in board.h).
    (void)controller;
    valuesOut->Removable = removable;
    if (!removable && (capabilities->BusWidths & SD_HOST_BUS_WIDTH_8) != 0) {
        valuesOut->WiredBusWidth = SDBusWidth8;
    } else {
        valuesOut->WiredBusWidth = SDBusWidth4;
    }
    valuesOut->MaximumClockHz = 0;
    valuesOut->Flags = SDHCI_BOARD_CARD_DETECT | SDHCI_BOARD_SIGNAL_SWITCH |
        (removable ? SDHCI_BOARD_WRITE_PROTECT : 0);
    return OS_EOK;
}

const SDHCIBoard_t g_sdhciPciBoard = {
    .Name = "pci",
    .SelectRegisters = __SelectRegisters,
    .SelectConfigRegisters = NULL,
    .SelectInterruptSource = NULL,
    .GetInputClock = NULL,
    .SelectSignalVoltage = NULL,
    .SwitchSignalTo180 = NULL,
    .SetCardPower = __SetCardPower,
    .DescribeBoard = __DescribeBoard
};

oserr_t
SDHCIPciSetup(
    _In_  Device_t*              device,
    _Out_ const SDHCIVariant_t** variantOut,
    _Out_ const SDHCIBoard_t**   boardOut)
{
    // The bus does not describe the controller, so every PCI host gets the
    // standard variant. This is the only place that names it for PCI.
    (void)device;
    if (variantOut == NULL || boardOut == NULL) {
        return OS_EINVALPARAMS;
    }
    *variantOut = &g_sdhciStandardVariant;
    *boardOut = &g_sdhciPciBoard;
    return OS_EOK;
}

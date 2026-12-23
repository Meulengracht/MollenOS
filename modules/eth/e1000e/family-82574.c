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
 * The 82574L and 82583V. QEMU's "e1000e" device is an 82574L. See family.h.
 *
 * Linux functions named in this file are in 82571.c of its e1000e driver
 * (6.12), unless another file is named.
 */

#include <ddk/utils.h>

#include "e1000e.h"

// The PHY of this family is built into the chip and answers at address 1.
#define E1000E_82574_PHY_ADDRESS 1U
// Identifier of that PHY (BME1000_E_PHY_ID_R2 in Linux).
#define E1000E_82574_PHY_ID      0x01410CB1U

// Registers of the multicast filter (mta_reg_count in Linux).
#define E1000E_82574_MULTICAST_COUNT 128U

// Tries to get the PHY access flag, and the time between two tries. Linux
// makes 10 tries with 2 to 4 ms between them (e1000_get_hw_semaphore_82573).
#define E1000E_82574_PHY_FLAG_TRIES   10U
#define E1000E_82574_PHY_FLAG_WAIT_US 4000U

// Longest wait for the card to load its settings after a reset, and the time
// between two checks. Linux checks 10 times, 1 to 2 ms apart
// (e1000e_get_auto_rd_done in mac.c).
#define E1000E_82574_AUTO_READ_TIMEOUT_US 20000U
#define E1000E_82574_AUTO_READ_STEP_US    1000U

// The card sets up its PHY after EECD.AUTO_RD is set, and has no bit that
// says when it is done. Linux waits this long (e1000_reset_hw_82571).
#define E1000E_82574_PHY_SETTINGS_WAIT_US 25000U

// Standard PCI configuration space. Bit 4 of the status register says that
// the function has a list of capabilities. The byte at 0x34 is the offset of
// the first one. Each capability starts with its ID and the offset of the
// next one, one byte each, and the list ends with offset 0.
#define PCI_CONFIG_STATUS              0x06U
#define PCI_CONFIG_STATUS_CAPABILITIES (1U << 4)
#define PCI_CONFIG_CAPABILITIES        0x34U
#define PCI_CAPABILITY_OFFSET_MASK     0xFCU
#define PCI_CAPABILITY_FIRST_OFFSET    0x40U
#define PCI_CAPABILITY_ID_MASK         0xFFU
#define PCI_CAPABILITY_NEXT_SHIFT      8U
#define PCI_CAPABILITY_ID_PCI_EXPRESS  0x10U
// Most capabilities that fit in the 192 bytes from 0x40 to 0xFF, at 4 bytes
// each. The limit ends the walk of a list that loops.
#define PCI_CAPABILITY_MAX_COUNT       48U

// Link Control register of the PCI Express capability. The low two bits allow
// the link to enter the power saving states L0s and L1 (ASPM).
#define PCI_EXPRESS_LINK_CONTROL      0x10U
#define PCI_EXPRESS_LINK_CONTROL_L0S  (1U << 0)
#define PCI_EXPRESS_LINK_CONTROL_L1   (1U << 1)
#define PCI_EXPRESS_LINK_CONTROL_ASPM (PCI_EXPRESS_LINK_CONTROL_L0S | PCI_EXPRESS_LINK_CONTROL_L1)

/**
 * Walk the capability list of the function to its PCI Express capability.
 * @param offsetOut Receives the offset of the capability on success.
 * @return OS_EOK, OS_ENOENT without such a capability, or the error of a
 *         failed read.
 */
static oserr_t
__FindPciExpress(
    _In_  E1000eController_t* controller,
    _Out_ uint32_t*           offsetOut)
{
    uint32_t value;
    uint32_t offset;
    oserr_t  status;

    status = E1000eConfigRead(controller, PCI_CONFIG_STATUS, sizeof(uint16_t), &value);
    if (status != OS_EOK) {
        return status;
    }
    if (!(value & PCI_CONFIG_STATUS_CAPABILITIES)) {
        WARNING("e1000e %u: the function has no PCI capabilities", controller->Device->Base.Id);
        return OS_ENOENT;
    }

    status = E1000eConfigRead(controller, PCI_CONFIG_CAPABILITIES, sizeof(uint8_t), &value);
    if (status != OS_EOK) {
        return status;
    }
    offset = value & PCI_CAPABILITY_OFFSET_MASK;

    for (uint32_t i = 0; i < PCI_CAPABILITY_MAX_COUNT && offset >= PCI_CAPABILITY_FIRST_OFFSET; i++) {
        status = E1000eConfigRead(controller, offset, sizeof(uint16_t), &value);
        if (status != OS_EOK) {
            return status;
        }

        if ((value & PCI_CAPABILITY_ID_MASK) == PCI_CAPABILITY_ID_PCI_EXPRESS) {
            *offsetOut = offset;
            return OS_EOK;
        }
        offset = (value >> PCI_CAPABILITY_NEXT_SHIFT) & PCI_CAPABILITY_OFFSET_MASK;
    }

    WARNING("e1000e %u: the function has no PCI Express capability", controller->Device->Base.Id);
    return OS_ENOENT;
}

/**
 * Turn ASPM off in the card's own configuration space. With ASPM on, the
 * 82574L and 82583V can get bad PCIe completions, which shows as transmits
 * that never finish. Linux turns it off as well (__e1000e_disable_aspm in
 * netdev.c). Linux also changes the port above the card, which a Vali driver
 * cannot reach. L1 starts from the card's side, so the card's own bit stops
 * it.
 */
static void
__DisableLinkPowerSaving(
    _In_ E1000eController_t* controller)
{
    uuid_t   deviceId = controller->Device->Base.Id;
    uint32_t offset;
    uint32_t before;
    uint32_t after;
    size_t   value;
    oserr_t  status;

    status = __FindPciExpress(controller, &offset);
    if (status != OS_EOK) {
        WARNING("e1000e %u: ASPM stays as the firmware set it (%u)", deviceId, status);
        return;
    }
    offset += PCI_EXPRESS_LINK_CONTROL;

    status = E1000eConfigRead(controller, offset, sizeof(uint16_t), &before);
    if (status != OS_EOK) {
        WARNING("e1000e %u: ASPM stays as the firmware set it (%u)", deviceId, status);
        return;
    }
    if (!(before & PCI_EXPRESS_LINK_CONTROL_ASPM)) {
        return;
    }

    value = before & ~PCI_EXPRESS_LINK_CONTROL_ASPM;
    status = DeviceIoctlEx(
        deviceId,
        DEVICEMANAGER_IOCTL_EXT_WRITE,
        offset,
        &value,
        sizeof(uint16_t)
    );
    if (status != OS_EOK) {
        WARNING("e1000e %u: turning ASPM off failed: %u", deviceId, status);
        return;
    }

    status = E1000eConfigRead(controller, offset, sizeof(uint16_t), &after);
    if (status != OS_EOK) {
        WARNING("e1000e %u: checking that ASPM is off failed: %u", deviceId, status);
        return;
    }
    if (after & PCI_EXPRESS_LINK_CONTROL_ASPM) {
        WARNING("e1000e %u: ASPM is still on, Link Control reads 0x%04x", deviceId, after);
        return;
    }
    NOTICE("e1000e %u: turned ASPM off (L0s was %s, L1 was %s)", deviceId,
        (before & PCI_EXPRESS_LINK_CONTROL_L0S) ? "on" : "off",
        (before & PCI_EXPRESS_LINK_CONTROL_L1) ? "on" : "off");
}

static oserr_t
__UnlockPhy(
    _In_ E1000eController_t* controller)
{
    return E1000eMacModify(controller, E1000E_EXTCNF_CTRL, E1000E_EXTCNF_CTRL_SWFLAG, 0);
}

// Sets the PHY access flag until it reads back as set. While the card's
// firmware uses the PHY, the write has no effect.
static oserr_t
__LockPhy(
    _In_ E1000eController_t* controller)
{
    uint32_t value;
    oserr_t  status;

    for (uint32_t i = 0; i < E1000E_82574_PHY_FLAG_TRIES; i++) {
        status = E1000eMacModify(controller, E1000E_EXTCNF_CTRL, 0, E1000E_EXTCNF_CTRL_SWFLAG);
        if (status != OS_EOK) {
            return status;
        }

        value = E1000eRegisterRead(&controller->Registers, E1000E_EXTCNF_CTRL);
        if (value & E1000E_EXTCNF_CTRL_SWFLAG) {
            return OS_EOK;
        }

        status = E1000eWaitUs(E1000E_82574_PHY_FLAG_WAIT_US);
        if (status != OS_EOK) {
            return status;
        }
    }

    // Take the request back, so the flag cannot turn up as set later with
    // nobody to clear it. Linux does the same.
    ERROR("e1000e %u: the PHY access flag was not granted after %u tries",
        controller->Device->Base.Id, E1000E_82574_PHY_FLAG_TRIES);
    status = __UnlockPhy(controller);
    if (status != OS_EOK) {
        return status;
    }
    return OS_ETIMEOUT;
}

// Waits until the card has loaded its settings from the NVM after a reset.
static oserr_t
__WaitForSettings(
    _In_ E1000eController_t* controller)
{
    uint32_t waited = 0;
    uint32_t value;
    oserr_t  status;

    while (1) {
        value = E1000eRegisterRead(&controller->Registers, E1000E_EECD);
        if (value & E1000E_EECD_AUTO_RD) {
            break;
        }

        if (waited >= E1000E_82574_AUTO_READ_TIMEOUT_US) {
            ERROR("e1000e %u: the card did not load its settings within %u us after the reset, EECD=0x%08x",
                controller->Device->Base.Id, waited, value);
            return OS_ETIMEOUT;
        }

        status = E1000eWaitUs(E1000E_82574_AUTO_READ_STEP_US);
        if (status != OS_EOK) {
            return status;
        }
        waited += E1000E_82574_AUTO_READ_STEP_US;
    }
    return E1000eWaitUs(E1000E_82574_PHY_SETTINGS_WAIT_US);
}

/**
 * Reset the MAC with the PHY access flag held, so the card's firmware is not
 * in the middle of a PHY access when the reset hits. The reset leaves the PHY
 * alone, so the link stays up.
 */
static oserr_t
__ResetChip(
    _In_ E1000eController_t* controller)
{
    oserr_t lockStatus;
    oserr_t unlockStatus;
    oserr_t status;

    // A reset without the flag is still better than no reset, since the reset
    // is what stops the card. Linux goes on as well.
    lockStatus = controller->Family->LockPhy(controller);
    if (lockStatus != OS_EOK) {
        WARNING("e1000e %u: resetting without the PHY access flag (%u)", controller->Device->Base.Id, lockStatus);
    }

    status = E1000eMacModify(controller, E1000E_CTRL, 0, E1000E_CTRL_RST);
    if (lockStatus == OS_EOK) {
        unlockStatus = controller->Family->UnlockPhy(controller);
        if (unlockStatus != OS_EOK && status == OS_EOK) {
            status = unlockStatus;
        }
    }
    if (status != OS_EOK) {
        return status;
    }
    return __WaitForSettings(controller);
}

// The fixes Linux applies to these two chips (e1000_initialize_hw_bits_82571,
// and TXDCTL and the GCR L1 bit from e1000_init_hw_82571). Intel does not
// document what most of the bits do. Linux names the GCR2 bit as the fix for
// bad PCIe completions with ASPM on. The driver does not use transmit queue 1,
// but Linux keeps TXDCTL the same for both queues because of a chip fault
// (e1000_configure_tx in netdev.c).
static const E1000eRegisterFix_t g_fixes[] = {
    { E1000E_TXDCTL,   E1000E_TXDCTL_WTHRESH_MASK, E1000E_TXDCTL_ONE_BY_ONE | E1000E_TXDCTL_COUNT_DESC },
    { E1000E_TXDCTL1,  E1000E_TXDCTL_WTHRESH_MASK, E1000E_TXDCTL_ONE_BY_ONE | E1000E_TXDCTL_COUNT_DESC },
    { E1000E_TARC0,    E1000E_TARC0_BITS_30_27,    E1000E_TARC0_BIT26 },
    { E1000E_CTRL,     E1000E_CTRL_BIT29,          0 },
    { E1000E_CTRL_EXT, E1000E_CTRL_EXT_BIT23,      E1000E_CTRL_EXT_BIT22 },
    { E1000E_GCR,      0,                          E1000E_GCR_BIT22 | E1000E_GCR_L1_WITHOUT_L0S },
    { E1000E_GCR2,     0,                          E1000E_GCR2_BIT0 }
};

static oserr_t
__ApplyFixes(
    _In_ E1000eController_t* controller)
{
    return E1000eMacApplyFixes(controller, g_fixes, sizeof(g_fixes) / sizeof(g_fixes[0]));
}

// The MAC takes speed and duplex from the PHY by itself.
static oserr_t
__LinkChanged(
    _In_ E1000eController_t*   controller,
    _In_ const struct PhyLink* link)
{
    (void)controller;
    (void)link;
    return OS_EOK;
}

// The PHY is inside the chip and answers from the start. A reset needs no
// preparation and keeps the settings of the PHY, so there is nothing to repeat
// after it.
static oserr_t
__NothingToDo(
    _In_ E1000eController_t* controller)
{
    (void)controller;
    return OS_EOK;
}

// These chips have no cause of their own.
static oserr_t
__CheckCauses(
    _In_ E1000eController_t* controller,
    _In_ uint32_t            causes)
{
    (void)controller;
    (void)causes;
    return OS_EOK;
}

const E1000eFamily_t g_e1000eFamily82574 = {
    .Name = "82574L/82583V",
    .Generation = E1000E_GENERATION_82574,
    .PhyAddress = E1000E_82574_PHY_ADDRESS,
    .PhyId = E1000E_82574_PHY_ID,
    .PhyIdMask = UINT32_MAX,
    .PhyOperations = &g_e1000eMdioOperations,
    .PhyResetMode = PhyResetModeSoftware,
    .MulticastCount = E1000E_82574_MULTICAST_COUNT,
    .ExtraCauses = 0,
    .DisableLinkPowerSaving = __DisableLinkPowerSaving,
    .PreparePhy = __NothingToDo,
    .PrepareReset = __NothingToDo,
    .ResetChip = __ResetChip,
    .ApplyFixes = __ApplyFixes,
    .TakeControl = E1000eMacTakeControl,
    .ReleaseControl = E1000eMacReleaseControl,
    .LockPhy = __LockPhy,
    .UnlockPhy = __UnlockPhy,
    .StartPhy = E1000eLinkStartPhy,
    .RestartPhy = __NothingToDo,
    .LinkChanged = __LinkChanged,
    .CheckCauses = __CheckCauses
};

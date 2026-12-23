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
 * The shared reset steps, the MAC address, and the link and frame settings. See
 * mac.h.
 */

#include <ddk/time.h>
#include <ddk/utils.h>
#include <errno.h>
#include <os/usched/job.h>
#include <string.h>

#include "e1000e.h"

// Waits shorter than this keep the CPU busy, as putting the job to sleep
// would take longer than the wait itself.
#define E1000E_SHORTEST_SLEEP_US 1000U

oserr_t
E1000eWaitUs(
    _In_ uint32_t microseconds)
{
    oserr_t status;

    // The sleep fails only when the monotonic clock cannot be read. The
    // hardware still has to get its time, so the wait goes on busy.
    if (microseconds >= E1000E_SHORTEST_SLEEP_US) {
        if (usched_job_sleep_us(microseconds) == 0) {
            return OS_EOK;
        }
        WARNING_ONCE(e1000e_wait_sleep, "e1000e: a wait of %u us could not sleep (errno %i), busy-waiting instead",
            microseconds, errno);
    }

    status = DDKStallUs(microseconds);
    if (status != OS_EOK) {
        ERROR("e1000e: waiting for %u us failed: %u", microseconds, status);
    }
    return status;
}

oserr_t
E1000eMacWrite(
    _In_ E1000eController_t* controller,
    _In_ size_t              offset,
    _In_ uint32_t            value)
{
    oserr_t status;

    status = E1000eRegisterWrite(&controller->Registers, offset, value);
    if (status != OS_EOK) {
        ERROR("e1000e %u: writing 0x%08x to register 0x%zx failed: %u",
            controller->Device->Base.Id, value, offset, status);
    }
    return status;
}

oserr_t
E1000eMacModify(
    _In_ E1000eController_t* controller,
    _In_ size_t              offset,
    _In_ uint32_t            clear,
    _In_ uint32_t            set)
{
    uint32_t value;

    value = E1000eRegisterRead(&controller->Registers, offset);
    return E1000eMacWrite(controller, offset, (value & ~clear) | set);
}

oserr_t
E1000eMacApplyFixes(
    _In_ E1000eController_t*        controller,
    _In_ const E1000eRegisterFix_t* fixes,
    _In_ size_t                     count)
{
    oserr_t status;

    for (size_t i = 0; i < count; i++) {
        status = E1000eMacModify(controller, fixes[i].Offset, fixes[i].Clear, fixes[i].Set);
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

oserr_t
E1000eConfigRead(
    _In_  E1000eController_t* controller,
    _In_  uint32_t            offset,
    _In_  size_t              width,
    _Out_ uint32_t*           valueOut)
{
    size_t  value = 0;
    oserr_t status;

    status = DeviceIoctlEx(
        controller->Device->Base.Id,
        DEVICEMANAGER_IOCTL_EXT_READ,
        offset,
        &value,
        width
    );
    if (status != OS_EOK) {
        WARNING("e1000e %u: reading PCI configuration offset 0x%x failed: %u",
            controller->Device->Base.Id, offset, status);
        return status;
    }
    *valueOut = (uint32_t)value;
    return OS_EOK;
}

oserr_t
E1000eMacIdentify(
    _InOut_ E1000eController_t* controller)
{
    uint32_t value;

    value = E1000eRegisterRead(&controller->Registers, E1000E_STATUS);
    NOTICE("e1000e %u: device 0x%04x is an %s, STATUS=0x%08x", controller->Device->Base.Id,
        controller->Device->Base.ProductId, controller->Family->Name, value);
    if (value == E1000E_ALL_BITS) {
        ERROR("e1000e %u: the card does not answer register reads", controller->Device->Base.Id);
        return OS_EDEVFAULT;
    }
    controller->Hardware = E1000E_HARDWARE_IDENTIFIED;
    return OS_EOK;
}

/**
 * Tell the card to start no new DMA, and wait until it has finished the
 * requests it already sent. A card that does not finish is reset anyway, as
 * in Linux, so a timeout is only logged.
 */
static oserr_t
__StopDma(
    _In_ E1000eController_t* controller)
{
    uint32_t waited = 0;
    uint32_t value;
    oserr_t  status;

    status = E1000eMacModify(controller, E1000E_CTRL, 0, E1000E_CTRL_MASTER_DISABLE);
    if (status != OS_EOK) {
        return status;
    }

    while (1) {
        value = E1000eRegisterRead(&controller->Registers, E1000E_STATUS);
        if (!(value & E1000E_STATUS_MASTER_ENABLE)) {
            return OS_EOK;
        }

        if (waited >= E1000E_MASTER_STOP_TIMEOUT_US) {
            WARNING("e1000e %u: DMA requests are still open after %u us, STATUS=0x%08x, resetting anyway",
                controller->Device->Base.Id, waited, value);
            return OS_EOK;
        }

        status = E1000eWaitUs(E1000E_MASTER_STOP_STEP_US);
        if (status != OS_EOK) {
            return status;
        }
        waited += E1000E_MASTER_STOP_STEP_US;
    }
}

/**
 * Check that the reset has finished and left the receiver and the
 * transmitter off. A card that is gone reads as all ones, which is remembered
 * in Hardware. The steps before this check pass on such a card, or time out
 * without an error.
 */
static oserr_t
__CheckReset(
    _InOut_ E1000eController_t* controller)
{
    uint32_t control = E1000eRegisterRead(&controller->Registers, E1000E_CTRL);
    uint32_t receive = E1000eRegisterRead(&controller->Registers, E1000E_RCTL);
    uint32_t transmit = E1000eRegisterRead(&controller->Registers, E1000E_TCTL);

    // Three registers at once never hold all ones by themselves.
    if (control == E1000E_ALL_BITS && receive == E1000E_ALL_BITS && transmit == E1000E_ALL_BITS) {
        ERROR("e1000e %u: the card no longer answers register reads", controller->Device->Base.Id);
        controller->Hardware = E1000E_HARDWARE_LOST;
        return OS_EDEVFAULT;
    }

    if ((control & E1000E_CTRL_RST) || (receive & E1000E_RCTL_EN) || (transmit & E1000E_TCTL_EN)) {
        ERROR("e1000e %u: the card is not stopped after the reset, CTRL=0x%08x RCTL=0x%08x TCTL=0x%08x",
            controller->Device->Base.Id, control, receive, transmit);
        return OS_EDEVFAULT;
    }
    return OS_EOK;
}

oserr_t
E1000eMacReset(
    _InOut_ E1000eController_t* controller)
{
    oserr_t status;

    // A lost card can come back, so each reset finds out again.
    if (controller->Hardware == E1000E_HARDWARE_LOST) {
        controller->Hardware = E1000E_HARDWARE_IDENTIFIED;
    }

    // The order matters. Interrupts go off first, so no cause fires while the
    // card stops. The receiver and the transmitter go off before DMA does, so
    // a frame they work on can still finish. The family's step comes between
    // them, as it can need DMA. DMA has to be quiet at the reset, as a reset in
    // the middle of a PCIe request can block the bus.
    status = E1000eMacWrite(controller, E1000E_IMC, E1000E_ALL_BITS);
    if (status != OS_EOK) {
        return status;
    }

    status = E1000eMacModify(controller, E1000E_RCTL, E1000E_RCTL_EN, 0);
    if (status != OS_EOK) {
        return status;
    }

    status = E1000eMacModify(controller, E1000E_TCTL, E1000E_TCTL_EN, 0);
    if (status != OS_EOK) {
        return status;
    }

    // The read makes sure the posted writes have reached the card before the
    // wait starts.
    (void)E1000eRegisterRead(&controller->Registers, E1000E_STATUS);
    status = E1000eWaitUs(E1000E_ENGINE_STOP_WAIT_US);
    if (status != OS_EOK) {
        return status;
    }

    status = controller->Family->PrepareReset(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __StopDma(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = controller->Family->ResetChip(controller);
    if (status != OS_EOK) {
        return status;
    }

    // The reset can leave causes behind. Reading ICR clears them.
    status = E1000eMacWrite(controller, E1000E_IMC, E1000E_ALL_BITS);
    if (status != OS_EOK) {
        return status;
    }
    (void)E1000eRegisterRead(&controller->Registers, E1000E_ICR);
    return __CheckReset(controller);
}

oserr_t
E1000eMacReadAddress(
    _InOut_ E1000eController_t* controller)
{
    uint32_t low = E1000eRegisterRead(&controller->Registers, E1000E_RAL0);
    uint32_t high = E1000eRegisterRead(&controller->Registers, E1000E_RAH0);
    uint8_t  mac[E1000E_MAC_ADDRESS_SIZE] = {
        (uint8_t)low, (uint8_t)(low >> 8), (uint8_t)(low >> 16), (uint8_t)(low >> 24),
        (uint8_t)high, (uint8_t)(high >> 8)
    };

    // The lowest bit of the first byte marks a group (multicast) address. An
    // address of all ones has it set as well.
    if ((mac[0] & 1) || !(mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5])) {
        ERROR("e1000e %u: the card has no usable MAC address: %02x:%02x:%02x:%02x:%02x:%02x (RAL0=0x%08x RAH0=0x%08x)",
            controller->Device->Base.Id, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], low, high);
        return OS_ENOENT;
    }

    memcpy(controller->Mac, mac, sizeof(controller->Mac));
    NOTICE("e1000e %u: MAC address %02x:%02x:%02x:%02x:%02x:%02x",
        controller->Device->Base.Id, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return OS_EOK;
}

oserr_t
E1000eMacSetup(
    _In_ E1000eController_t* controller)
{
    oserr_t status;

    status = controller->Family->ApplyFixes(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = controller->Family->TakeControl(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = E1000eMacWrite(controller, E1000E_ITR, E1000E_ITR_50_US);
    if (status != OS_EOK) {
        return status;
    }
    return E1000eMacModify(controller, E1000E_CTRL,
        E1000E_CTRL_FRCSPD | E1000E_CTRL_FRCDPX | E1000E_CTRL_RFCE | E1000E_CTRL_TFCE,
        E1000E_CTRL_SLU);
}

// Every supported chip uses CTRL_EXT for this (e1000e_get_hw_control and
// e1000e_release_hw_control in netdev.c, FLAG_HAS_CTRLEXT_ON_LOAD).
oserr_t
E1000eMacTakeControl(
    _In_ E1000eController_t* controller)
{
    return E1000eMacModify(controller, E1000E_CTRL_EXT, 0, E1000E_CTRL_EXT_DRV_LOAD);
}

oserr_t
E1000eMacReleaseControl(
    _In_ E1000eController_t* controller)
{
    return E1000eMacModify(controller, E1000E_CTRL_EXT, E1000E_CTRL_EXT_DRV_LOAD, 0);
}

/**
 * Accept frames for the station address, and no multicast frames.
 */
static oserr_t
__WriteAddressFilter(
    _In_ E1000eController_t* controller)
{
    const uint8_t* mac = controller->Mac;
    oserr_t        status;

    status = E1000eMacWrite(controller, E1000E_RAL0,
        (uint32_t)mac[0] | (uint32_t)mac[1] << 8 | (uint32_t)mac[2] << 16 | (uint32_t)mac[3] << 24);
    if (status != OS_EOK) {
        return status;
    }

    // The read keeps a PCIe bridge from joining the two writes into one, which
    // some of these cards do not take (e1000e_rar_set_generic in Linux).
    (void)E1000eRegisterRead(&controller->Registers, E1000E_STATUS);
    status = E1000eMacWrite(controller, E1000E_RAH0,
        (uint32_t)mac[4] | (uint32_t)mac[5] << 8 | E1000E_RAH0_VALID);
    if (status != OS_EOK) {
        return status;
    }

    for (uint32_t i = 0; i < controller->Family->MulticastCount; i++) {
        status = E1000eMacWrite(controller, E1000E_MTA + i * E1000E_REGISTER_SIZE, 0);
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

oserr_t
E1000eMacSetupFrames(
    _In_ E1000eController_t* controller)
{
    oserr_t status;

    status = __WriteAddressFilter(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = E1000eMacWrite(controller, E1000E_RCTL, E1000E_RCTL_BAM | E1000E_RCTL_SECRC);
    if (status != OS_EOK) {
        return status;
    }

    // The card checks the checksums of every frame. The common code drops the
    // results when the client did not ask for them.
    status = E1000eMacWrite(controller, E1000E_RXCSUM, E1000E_RXCSUM_IPOFL | E1000E_RXCSUM_TUOFL);
    if (status != OS_EOK) {
        return status;
    }

    // The other bits of TCTL keep what the card loaded from its NVM, as in
    // Linux (e1000_configure_tx).
    return E1000eMacModify(controller, E1000E_TCTL,
        E1000E_TCTL_CT_MASK | E1000E_TCTL_COLD_MASK,
        E1000E_TCTL_PSP | E1000E_TCTL_RTLC | E1000E_TCTL_CT_15 | E1000E_TCTL_COLD_63);
}

oserr_t
E1000eMacStart(
    _In_ E1000eController_t* controller)
{
    uint32_t receive;
    uint32_t transmit;
    oserr_t  status;

    status = E1000eMacModify(controller, E1000E_TCTL, 0, E1000E_TCTL_EN);
    if (status != OS_EOK) {
        return status;
    }

    status = E1000eMacModify(controller, E1000E_RCTL, 0, E1000E_RCTL_EN);
    if (status != OS_EOK) {
        return status;
    }

    // A card that is gone reads as all ones, which has both bits set.
    transmit = E1000eRegisterRead(&controller->Registers, E1000E_TCTL);
    receive = E1000eRegisterRead(&controller->Registers, E1000E_RCTL);
    if (!(transmit & E1000E_TCTL_EN) || !(receive & E1000E_RCTL_EN) || receive == E1000E_ALL_BITS) {
        ERROR("e1000e %u: the receiver and the transmitter did not start, RCTL=0x%08x TCTL=0x%08x",
            controller->Device->Base.Id, receive, transmit);
        return OS_EDEVFAULT;
    }
    return OS_EOK;
}

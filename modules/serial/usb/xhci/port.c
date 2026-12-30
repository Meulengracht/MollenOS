/**
 * Copyright, Philip Meulengracht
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
 */

#define __TRACE

#include <ddk/io.h>
#include <os/syslog.h>
#include <threads.h>

#include "xhci.h"

static enum USBSpeed
__XhciSpeedToUsbSpeed(
        _In_ reg32_t portStatus)
{
    switch (XHCI_PORT_STATUS_SPEED(portStatus)) {
        case 1:
            return USBSPEED_FULL;
        case 2:
            return USBSPEED_LOW;
        case 3:
            return USBSPEED_HIGH;
        case 4:
            return USBSPEED_SUPER;
        default:
            return USBSPEED_SUPER_PLUS;
    }
}

void
XhciPortClearChanges(
        _In_ XhciController_t* controller,
        _In_ size_t            index,
        _In_ reg32_t           changes)
{
    reg32_t status = READ_VOLATILE(controller->Ports[index].StatusControl);

    // PORTSC has read/write state bits and write-one-to-clear change bits.
    // Preserve the state bits and clear only the changes passed by the caller.
    WRITE_VOLATILE(controller->Ports[index].StatusControl,
            (status & XHCI_PORT_STATUS_RW_MASK) | (changes & XHCI_PORT_STATUS_CHANGE_BITS));
}

// Whether only a warm reset brings the port back: its link is in the
// Inactive state or in Compliance Mode. A USB 2 port never shows either.
// The hub driver has the same rule for the ports of a SuperSpeed hub.
static bool
__NeedsWarmReset(
        _In_ reg32_t portStatus)
{
    unsigned int linkState = XHCI_PORT_STATUS_LINK_STATE(portStatus);

    return linkState == XHCI_PORT_LINK_INACTIVE || linkState == XHCI_PORT_LINK_COMPLIANCE;
}

// Runs one reset of a powered port and waits for its end. A warm reset sets
// the link of a USB 3 port up from the start, the other kind is the reset
// over the link that every port has. The port register after the reset is
// stored in statusOut, and the changes the reset caused are cleared.
//
// The end of both kinds is taken from Port Reset, which reads 1 while a
// reset runs. The warm reset change is not used for it: the port scan of
// the interrupt path clears every change as it arrives, so the bit can be
// gone before this function reads it.
static oserr_t
__RunReset(
        _In_  XhciController_t* controller,
        _In_  int               index,
        _In_  bool              warm,
        _Out_ reg32_t*          statusOut)
{
    reg32_t status = READ_VOLATILE(controller->Ports[index].StatusControl);
    int     fault;

    WRITE_VOLATILE(controller->Ports[index].StatusControl,
            (status & XHCI_PORT_STATUS_RW_MASK) | XHCI_PORT_STATUS_POWER |
            (warm ? XHCI_PORT_STATUS_WARM_RESET : XHCI_PORT_STATUS_RESET) |
            XHCI_PORT_STATUS_CHANGE_BITS);

    // A warm reset is started by the controller after the write. Give it
    // time before the first look, so a port that does not show the reset
    // yet is not taken for one that is done.
    if (warm) {
        thrd_sleep(&(struct timespec) { .tv_nsec = XHCI_PORT_WARM_RESET_FIRST_WAIT_MS * NSEC_PER_MSEC }, NULL);
    }

    fault = 1;
    for (unsigned int attempt = 0; attempt < 250; attempt++) {
        if ((READ_VOLATILE(controller->Ports[index].StatusControl) & XHCI_PORT_STATUS_RESET) == 0) {
            fault = 0;
            break;
        }
        thrd_sleep(&(struct timespec) { .tv_nsec = 10 * NSEC_PER_MSEC }, NULL);
    }
    if (fault) {
        ERROR("XHCI::Host controller failed to %sreset port %i in time.", warm ? "warm " : "", index);
        return OS_ETIMEOUT;
    }

    status = READ_VOLATILE(controller->Ports[index].StatusControl);
    TRACE("XHCI port reset: port=%u warm=%u complete PORTSC=0x%08x", (unsigned int)index, (unsigned int)warm, status);
    XhciPortClearChanges(controller, (size_t)index, status);
    *statusOut = status;
    return OS_EOK;
}

oserr_t
HCIPortReset(
        _In_ UsbManagerController_t* baseController,
        _In_ int                     index)
{
    XhciController_t* controller = (XhciController_t*)baseController;
    reg32_t           status;
    oserr_t           oserr;
    bool              warm;

    if (!controller || index < 0 || (size_t)index >= baseController->PortCount) {
        return OS_EINVALPARAMS;
    }

    status = READ_VOLATILE(controller->Ports[index].StatusControl);
    TRACE("XHCI port reset: port=%u begin PORTSC=0x%08x", (unsigned int)index, status);
    if (!(status & XHCI_PORT_STATUS_CONNECTED)) {
        return OS_ENOENT;
    }

    if (!(status & XHCI_PORT_STATUS_POWER)) {
        WRITE_VOLATILE(controller->Ports[index].StatusControl,
                (status & XHCI_PORT_STATUS_RW_MASK) | XHCI_PORT_STATUS_POWER | XHCI_PORT_STATUS_CHANGE_BITS);
        thrd_sleep(&(struct timespec) { .tv_nsec = 20 * NSEC_PER_MSEC }, NULL);
        status = READ_VOLATILE(controller->Ports[index].StatusControl);
    }

    // A link that has failed does not take a reset over the link, so the
    // port gets a warm reset from the start.
    warm = __NeedsWarmReset(status);
    if (warm) {
        WARNING("XHCI %u: the link of port %i has failed (state %u), the port gets a warm reset",
                baseController->Device->Id, index, XHCI_PORT_STATUS_LINK_STATE(status));
    }

    oserr = __RunReset(controller, index, warm, &status);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // A reset over the link can leave the link failed. Then one warm reset
    // follows, and no more than one.
    if (!warm && __NeedsWarmReset(status)) {
        WARNING("XHCI %u: the reset of port %i left its link failed (state %u), the port gets a warm reset",
                baseController->Device->Id, index, XHCI_PORT_STATUS_LINK_STATE(status));
        oserr = __RunReset(controller, index, true, &status);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }

    if (__NeedsWarmReset(status)) {
        ERROR("XHCI %u: the warm reset of port %i did not bring its link back (state %u)",
              baseController->Device->Id, index, XHCI_PORT_STATUS_LINK_STATE(status));
        return OS_EUNKNOWN;
    }
    return (status & XHCI_PORT_STATUS_ENABLED) ? OS_EOK : OS_EUNKNOWN;
}

void
HCIPortStatus(
        _In_  UsbManagerController_t* baseController,
        _In_  int                     index,
        _Out_ USBPortDescriptor_t*    port)
{
    XhciController_t* controller = (XhciController_t*)baseController;
    reg32_t           status;

    if (!controller || !port || index < 0 || (size_t)index >= baseController->PortCount) {
        return;
    }

    status = READ_VOLATILE(controller->Ports[index].StatusControl);
    port->Connected = (status & XHCI_PORT_STATUS_CONNECTED) == 0 ? 0 : 1;
    port->Enabled = (status & XHCI_PORT_STATUS_ENABLED) == 0 ? 0 : 1;
    port->Speed = __XhciSpeedToUsbSpeed(status);
}

void
XhciPortScan(
    _In_ XhciController_t* controller,
    _In_ bool              initial)
{
    for (size_t i = 0; i < controller->Base.PortCount; i++) {
        reg32_t status = READ_VOLATILE(controller->Ports[i].StatusControl);
        reg32_t changes = status & XHCI_PORT_STATUS_CHANGE_BITS;
        if (changes == 0 && !initial) {
            continue;
        }

        XhciPortClearChanges(controller, i, changes);
        // On the initial scan, report connected ports even if powering the port
        // cleared connect-change. Later scans report only connection changes,
        // including disconnects.
        if ((changes & XHCI_PORT_STATUS_CONNECT_CHANGE) ||
            (initial && (status & XHCI_PORT_STATUS_CONNECTED))) {
            TRACE("XhciPortScan(port=%u, status=0x%x)", (unsigned int)i, status);
            (void)UsbEventPort(controller->Base.Device->Id, (uint8_t)(i & 0xFF));
        }
    }
}

oserr_t
HCIPortDisable(
    _In_ UsbManagerController_t* controller,
    _In_ int                     index)
{
    XhciController_t* xhci = (XhciController_t*)controller;
    reg32_t           status = READ_VOLATILE(xhci->Ports[index].StatusControl);
    int               fault;

    // Writing one to PORTSC.PED disables the port. Leave change-status bits
    // clear in this write so pending changes remain set.
    WRITE_VOLATILE(xhci->Ports[index].StatusControl,
        (status & XHCI_PORT_STATUS_RW_MASK) | XHCI_PORT_STATUS_ENABLED);
    fault = 1;
    for (unsigned int attempt = 0; attempt < 10; attempt++) {
        if (!(READ_VOLATILE(xhci->Ports[index].StatusControl) & XHCI_PORT_STATUS_ENABLED)) {
            fault = 0;
            break;
        }
        thrd_sleep(&(struct timespec) { .tv_nsec = 1 * NSEC_PER_MSEC }, NULL);
    }
    return fault ? OS_ETIMEOUT : OS_EOK;
}

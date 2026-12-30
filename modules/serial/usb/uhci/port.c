/**
 * MollenOS
 *
 * Copyright 2017, Philip Meulengracht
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
 *
 * Universal Host Controller Interface Driver
 * Todo:
 * Power Management
 */

//#define __TRACE

#include <os/syslog.h>
#include "uhci.h"
#include <threads.h>
#include <string.h>

oserr_t
HCIPortReset(
    _In_ UsbManagerController_t* Controller, 
    _In_ int                     Index)
{
	uint16_t pOffset    = (UHCI_REGISTER_PORT_BASE + (Index * 2));
	uint16_t TempValue  = 0;

	// Send reset-signal to controller
	UhciWrite16((UhciController_t*)Controller, pOffset, UHCI_PORT_RESET);

	// Wait atlest 50 ms (per USB specification)
    thrd_sleep(&(struct timespec) { .tv_nsec = 60 * NSEC_PER_MSEC }, NULL);

	// Now re-read port and deassert the signal
	// We preserve the state now
	TempValue           = UhciRead16((UhciController_t*)Controller, pOffset);
	UhciWrite16((UhciController_t*)Controller, pOffset, TempValue & ~UHCI_PORT_RESET);

	// Now wait for the connection-status bit
	TempValue           = 0;
	TempValue = 1;
	for (unsigned int attempt = 0; attempt < 10; attempt++) {
		if (UhciRead16((UhciController_t*)Controller, pOffset) & UHCI_PORT_CONNECT_STATUS) {
			TempValue = 0;
			break;
		}
		thrd_sleep(&(struct timespec) { .tv_nsec = 1 * NSEC_PER_MSEC }, NULL);
	}
	if (TempValue != 0) {
		WARNING("UHCI: Port %i failed to come online in a timely manner after reset...", Index);
	}

	// Enable port & clear event bits
	TempValue           = UhciRead16((UhciController_t*)Controller, pOffset);
	UhciWrite16((UhciController_t*)Controller, pOffset, TempValue | UHCI_PORT_CONNECT_EVENT 
		| UHCI_PORT_ENABLED_EVENT | UHCI_PORT_ENABLED);

	// Wait for enable, with timeout
	TempValue           = 0;
	TempValue = 1;
	for (unsigned int attempt = 0; attempt < 25; attempt++) {
		if (UhciRead16((UhciController_t*)Controller, pOffset) & UHCI_PORT_ENABLED) {
			TempValue = 0;
			break;
		}
		thrd_sleep(&(struct timespec) { .tv_nsec = 10 * NSEC_PER_MSEC }, NULL);
	}

	// Sanitize the result
	if (TempValue != 0) {
		WARNING("UHCI: Port %u enable time-out!", Index);
		return OS_EUNKNOWN;
	}
	return OS_EOK;
}

void
HCIPortStatus(
        _In_  UsbManagerController_t* Controller,
        _In_  int                     Index,
        _Out_ USBPortDescriptor_t*  Port)
{
    uint16_t pStatus = UhciRead16((UhciController_t*)Controller, 
    	(UHCI_REGISTER_PORT_BASE + (Index * 2)));

    // Debug
    TRACE("UhciPortGetStatus(Port %i, Status 0x%x)", Index, pStatus);
    
	// Update port metrics
    Port->Connected = (pStatus & UHCI_PORT_CONNECT_STATUS) == 0 ? 0 : 1;
    Port->Enabled   = (pStatus & UHCI_PORT_ENABLED) == 0 ? 0 : 1;
    Port->Speed     = (pStatus & UHCI_PORT_LOWSPEED) == 0 ? USBSPEED_FULL : USBSPEED_LOW;
}

oserr_t
UhciPortCheck(
	_In_ UhciController_t* Controller, 
	_In_ int               Index)
{
	uint16_t pStatus = UhciRead16(Controller, (UHCI_REGISTER_PORT_BASE + (Index * 2)));
	if (!(pStatus & UHCI_PORT_CONNECT_EVENT)) {
		return OS_EOK;
    }

    // Debug
    TRACE("Uhci-Port(%i): 0x%x", Index, pStatus);

	// Clear connection event so we don't redetect
	UhciWrite16(Controller, (UHCI_REGISTER_PORT_BASE + (Index * 2)), UHCI_PORT_CONNECT_EVENT);
	return UsbEventPort(Controller->Base.Device->Id, (uint8_t)(Index & 0xFF));
}

oserr_t
UhciPortsCheck(
	_In_ UhciController_t* Controller)
{
	for (int i = 0; i < (int)(Controller->Base.PortCount); i++) {
		UhciPortCheck(Controller, i);
	}
	return OS_EOK;
}

oserr_t
UhciPortPrepare(
	_In_ UhciController_t* Controller, 
	_In_ int               Index)
{
	TRACE("UhciPortPrepare(Port %i)", Index);
	return HCIPortReset(&Controller->Base, Index);
}

oserr_t
HCIPortDisable(
    _In_ UsbManagerController_t* controller,
    _In_ int                     index)
{
    UhciController_t* legacy = (UhciController_t*)controller;
    uint16_t          offset = UHCI_REGISTER_PORT_BASE + index * 2;
    uint16_t          value = UhciRead16(legacy, offset);
    int               fault;

    // Write zero to the event bits so disabling the port leaves pending events set.
    value &= ~(UHCI_PORT_ENABLED | UHCI_PORT_CONNECT_EVENT | UHCI_PORT_ENABLED_EVENT);
    UhciWrite16(legacy, offset, value);
    fault = 1;
    for (unsigned int attempt = 0; attempt < 10; attempt++) {
        if (!(UhciRead16(legacy, offset) & UHCI_PORT_ENABLED)) {
            fault = 0;
            break;
        }
        thrd_sleep(&(struct timespec) { .tv_nsec = 1 * NSEC_PER_MSEC }, NULL);
    }
    return fault ? OS_ETIMEOUT : OS_EOK;
}

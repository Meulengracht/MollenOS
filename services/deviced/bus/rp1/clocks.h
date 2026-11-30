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
 * The clock owner of the RP1 clock block ("raspberrypi,rp1-clocks").
 *
 * The UARTs and the Ethernet MAC inside RP1 name their clocks through the
 * clock block. deviced has no driver for that block yet, so this owner
 * switches the few clocks those devices need. See clocks.c. For the files in
 * bus/rp1 only.
 */

#ifndef __DEVICED_RP1_CLOCKS_H__
#define __DEVICED_RP1_CLOCKS_H__

#include <os/osdefs.h>

struct Rp1Bus;

/**
 * @brief Register the clock owner for the clock block of an RP1 bus.
 * Changes no hardware. A bus whose firmware description has no clock block
 * gets no owner, and its UARTs and Ethernet MAC then cannot be prepared.
 * A clock block that has an owner already keeps that owner.
 * Takes the dependency lock itself.
 *
 * @param bus Bus whose children are collected. Sets bus->Clocks when an
 *            owner was registered.
 * @return OS_EOK, OS_EOOM, or the error of the registration.
 */
oserr_t
Rp1ClocksRegister(
    _InOut_ struct Rp1Bus* bus);

/**
 * @brief Unregister the clock owner and release its register mapping. A clock
 * that a failed start left half set up is restored first.
 * Takes the dependency lock itself.
 *
 * @param bus Bus whose children have all stopped. Clears bus->Clocks.
 * @return OS_EOK, OS_EBUSY while a device still holds a clock, or a cleanup
 *         error. Keep the bus and retry on error.
 */
oserr_t
Rp1ClocksRemove(
    _InOut_ struct Rp1Bus* bus);

#endif //!__DEVICED_RP1_CLOCKS_H__

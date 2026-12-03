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
 * The pin state owner of the RP1 GPIO block ("raspberrypi,rp1-gpio").
 *
 * A UART inside RP1 names the pin function of its lines as pin states of the
 * GPIO block. deviced has no driver for that block yet, so this owner applies
 * the pin states it knows: the UART0 function on GPIO 14 to 17, and the GPIO
 * function on any line. See pins.c. The owner also keeps the only mappings of
 * the GPIO block's registers, which the Ethernet PHY reset uses too
 * (Rp1PinsMapBlock). For the files in bus/rp1 only.
 */

#ifndef __DEVICED_RP1_PINS_H__
#define __DEVICED_RP1_PINS_H__

#include <ddk/io.h>
#include <os/osdefs.h>

struct Rp1Bus;

/**
 * @brief Register the pin state owner for the GPIO block of an RP1 bus.
 * Changes no hardware. A bus whose firmware description has no GPIO block
 * gets no owner, and a device that names one of its pin states then cannot
 * be prepared. A GPIO block that has an owner already keeps that owner.
 * Takes the dependency lock itself.
 *
 * @param bus Bus whose children are collected. Sets bus->Pins when an owner
 *            was registered.
 * @return OS_EOK, OS_EOOM, or the error of the registration.
 */
oserr_t
Rp1PinsRegister(
    _InOut_ struct Rp1Bus* bus);

/**
 * @brief Unregister the pin state owner and release its register mappings. A
 * pin state that a failed setup left half applied is restored first.
 * Takes the dependency lock itself.
 *
 * @param bus Bus whose children have all stopped. Clears bus->Pins.
 * @return OS_EOK, OS_EBUSY while a device still holds a pin state, or a
 *         cleanup error. Keep the bus and retry on error.
 */
oserr_t
Rp1PinsRemove(
    _InOut_ struct Rp1Bus* bus);

/**
 * @brief Give out the owner's mappings of the GPIO block's control and pad
 * registers, mapped far enough for the caller's registers.
 *
 * The kernel refuses to register a register range twice, so every user of
 * the GPIO block goes through these mappings. The Ethernet PHY reset line
 * (GPIO 32) does. The mappings stay until Rp1PinsRemove, which runs after
 * every child of the bus is destroyed. Call with the dependency lock held.
 * The registers may be read and written without it afterwards.
 *
 * @param bus           The RP1 bus.
 * @param node          Firmware node of the GPIO block the caller needs.
 * @param controlLength Bytes of the control range that must be mapped.
 * @param padsLength    Bytes of the pad range that must be mapped.
 * @param controlOut    Receives the control register mapping.
 * @param padsOut       Receives the pad register mapping.
 * @return OS_EOK, OS_ENOENT when the bus has no pin owner for that block, or
 *         the error of mapping a range.
 */
oserr_t
Rp1PinsMapBlock(
    _In_  struct Rp1Bus* bus,
    _In_  uint32_t       node,
    _In_  uint64_t       controlLength,
    _In_  uint64_t       padsLength,
    _Out_ DeviceIo_t**   controlOut,
    _Out_ DeviceIo_t**   padsOut);

#endif //!__DEVICED_RP1_PINS_H__

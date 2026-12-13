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
 * PL011 serial port driver: the port record and the functions the module's
 * files call on each other. port.c sets ports up and tears them down and
 * runs the interrupt work. service.c answers clients of the serial contract
 * and sends them events. hardware.c does the register work.
 *
 * Locking: one module lock protects the port list and every port in it.
 * Pl011PortLock takes it, Pl011PortUnlock releases it. Everything that reads
 * or changes a port holds it.
 */

#ifndef __PL011_H__
#define __PL011_H__

#include <ctt_serial_service.h>
#include <ds/list.h>
#include <gracht/types.h>
#include <os/osdefs.h>

#include "buffer.h"
#include "hardware.h"
#include "interrupt.h"

/**
 * @brief Where a port is in its life. Setup moves forward one state per
 * step. Teardown starts from the state setup reached and moves on to
 * PL011_PORT_DESTROYED. A teardown step that fails keeps its state, so the
 * next attempt starts from it again.
 */
enum Pl011PortState {
    // Allocated. Nothing has been asked of deviced yet.
    PL011_PORT_NEW,
    // DevicePrepare failed. deviced may have kept part of its setup to undo
    // later, so teardown sends one DeviceStop to let it finish.
    PL011_PORT_PREPARE_FAILED,
    // DevicePrepare succeeded: clock and pins are set up.
    PL011_PORT_PREPARED,
    // The register window is mapped. The interrupt may be partly set up.
    PL011_PORT_MAPPED,
    // The port runs and serves clients.
    PL011_PORT_READY,
    // The port is turned off. The interrupt and DeviceStop are next.
    PL011_PORT_STOPPING,
    // The interrupt is gone and the device is stopped. Unmapping is next.
    PL011_PORT_UNMAPPING,
    // Nothing is left. The record can be freed.
    PL011_PORT_DESTROYED
};

/**
 * @brief Whether subscribers have been told about the bytes waiting in the
 * receive queue. A read that empties the queue makes the next arrival due.
 */
enum Pl011ReceiveNotice {
    PL011_RECEIVE_NOTICE_DUE,
    PL011_RECEIVE_NOTICE_SENT
};

/**
 * @brief Whether a client waits for the transmit_ready event, because a
 * write took fewer bytes than it was given.
 */
enum Pl011TransmitNotice {
    PL011_TRANSMIT_NOTICE_NONE,
    PL011_TRANSMIT_NOTICE_WANTED
};

/**
 * @brief One serial port. Header is keyed by the deviced device ID.
 * Registers is the mapped window that Hardware.Registers points to.
 * Subscribers lists the clients that get events, SubscriberCount of them.
 */
typedef struct Pl011Port {
    element_t                Header;
    uuid_t                   DeviceId;
    enum Pl011PortState      State;
    DeviceIo_t               Registers;
    Pl011Hardware_t          Hardware;
    Pl011Interrupt_t         Interrupt;
    Pl011Buffer_t            Receive;
    Pl011Buffer_t            Transmit;
    enum Pl011ReceiveNotice  ReceiveNotice;
    enum Pl011TransmitNotice TransmitNotice;
    gracht_conn_t            Subscribers[CTT_SERIAL_LIMIT_SUBSCRIBERS];
    uint32_t                 SubscriberCount;
} Pl011Port_t;

/**
 * @brief Set up the module lock. Call once, before anything else.
 */
__EXTERN void
Pl011PortsInitialize(void);

/**
 * @brief Set up a port for a device that deviced gave to the driver.
 * Failures are logged. A port whose setup failed is torn down at once. If
 * that teardown fails too, the port stays listed, not serving, until
 * Pl011PortUnregister or Pl011PortsReleaseAll tries again.
 * @param deviceId Platform or ACPI device of the port.
 * @param rate     PL011_RATE_FROM_CLOCK for a Device Tree port, which has a
 *                 reference clock. PL011_RATE_FIXED for an ACPI port.
 * @param name     What the log calls the port (its ACPI path). Not kept.
 */
__EXTERN void
Pl011PortRegister(
    _In_ uuid_t               deviceId,
    _In_ enum Pl011RateSource rate,
    _In_ const char*          name);

/**
 * @brief Tear a port down and free it.
 * @param deviceId Device of the port.
 * @return OS_EOK, OS_ENOENT for an unknown device, or the error of the
 *         teardown step that failed. The port then stays listed.
 */
__EXTERN oserr_t
Pl011PortUnregister(
    _In_ uuid_t deviceId);

/**
 * @brief Tear every port down, for module unload. A port whose teardown
 * fails is left in place with its resources, and logged.
 */
__EXTERN void
Pl011PortsReleaseAll(void);

/**
 * @brief Take the module lock and find a port that serves clients.
 * The lock is taken whether a port is found or not, so the caller always
 * calls Pl011PortUnlock once.
 * @param deviceId Device of the port.
 * @return The port in PL011_PORT_READY, or NULL.
 */
__EXTERN Pl011Port_t*
Pl011PortLock(
    _In_ uuid_t deviceId);

/**
 * @brief Release the module lock taken by Pl011PortLock.
 */
__EXTERN void
Pl011PortUnlock(void);

/**
 * @brief Handle an I/O set event if it belongs to a port's interrupt.
 * @param descriptor Descriptor of the event.
 * @return OS_EOK when a port handled it, OS_ENOENT when it is not ours.
 */
__EXTERN oserr_t
Pl011PortsHandleEvent(
    _In_ int descriptor);

/**
 * @brief Move bytes between the FIFOs and the queues, turn the wanted causes
 * back on and send the events that are due. Errors are logged.
 * @param port Ready port. The module lock must be held.
 */
__EXTERN void
Pl011PortService(
    _InOut_ Pl011Port_t* port);

/**
 * @brief Register the serial contract with the module's IPC server. Only
 * the first call does anything.
 * @return OS_EOK, or OS_EUNKNOWN when gracht refused the protocol.
 */
__EXTERN oserr_t
Pl011ServiceRegister(void);

/**
 * @brief Send the data_received and transmit_ready events that are due.
 * A subscriber that cannot be reached is removed.
 * @param port Ready port. The module lock must be held.
 */
__EXTERN void
Pl011ServiceNotify(
    _InOut_ Pl011Port_t* port);

#endif //!__PL011_H__

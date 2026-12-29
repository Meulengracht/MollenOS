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
 * Internal interface exposed by kernel/interrupts/core to sibling modules
 * under kernel/interrupts (group/ and init.c).
 */

#ifndef __VALI_INTERRUPTS_CORE_H__
#define __VALI_INTERRUPTS_CORE_H__

#include <interrupts/types.h>
#include <os/types/interrupt.h>
#include <stdatomic.h>

struct InterruptBusHandler;
struct SystemInterruptController;

/**
 * @brief Sets up the function table passed to fast interrupt handlers. It also
 * constructs the interrupt table (InterruptTableConstruct). Runs once during boot,
 * before any interrupt is reserved.
 *
 * @return OS_EOK on success, or the error from InterruptTableConstruct.
 */
KERNELAPI oserr_t KERNELABI
InitializeFastInterruptTable(void);

/**
 * @brief Get the system function table passed to fast interrupt handlers.
 *
 * @return A pointer to the system interrupt function table.
 */
KERNELAPI InterruptFunctionTable_t* KERNELABI
GetFastInterruptTable(void);

/**
 * @brief Constructs the sparse interrupt table.
 *
 * Call once during boot, before any interrupt is reserved or any penalty is
 * changed. Never allocates.
 *
 * @return OS_EOK on success, or OS_EINVALPARAMS if the table could not be set up.
 */
oserr_t
InterruptTableConstruct(void);

/**
 * @brief Reserve a disabled message interrupt on an already-resolved controller.
 *
 * Avoids repeating the controller lookup when reserving multiple vectors in a
 * group.
 *
 * @param controller Resolved message controller.
 * @param ordinal    Zero-based message slot, below the controller's capacity.
 * @param flags      Handler options. The core adds the message and exclusive-use flags.
 * @param idOut      Receives the reservation ID, or UUID_INVALID on failure.
 * @param messageOut Receives the hardware message. It stays the same afterward.
 * @return OS_EOK, OS_EBUSY if the slot is in use, or another reservation error.
 */
oserr_t
InterruptReserveMessageController(
    _In_  struct SystemInterruptController* controller,
    _In_  uint32_t                          ordinal,
    _In_  unsigned int                      flags,
    _Out_ uuid_t*                           idOut,
    _Out_ InterruptMessage_t*               messageOut);

/**
 * @brief Remove the handler and release or retire its reservation.
 * Stop the device from sending messages before calling this function.
 *
 * @param id     Reservation ID.
 * @param retire Nonzero keeps the disabled message slot reserved until reboot.
 * @return OS_EOK or an error. On failure, the reservation stays with the caller
 *         so cleanup can be retried.
 */
KERNELAPI oserr_t KERNELABI
InterruptRelease(
    _In_ uuid_t id,
    _In_ int    retire);

/**
 * @brief Release the reservation of a process that ended, without changing its owner.
 * Only InterruptReleaseProcess calls this, before the process's page frames
 * are freed. Disables the interrupt, waits for running handlers and removes
 * the kernel mappings of the handler, then releases or retires the slot.
 *
 * @param id     Reservation in a group whose mutex the caller has locked.
 * @param retire Nonzero keeps the message slot reserved so delayed device writes
 *               cannot reach another handler.
 * @return OS_EOK, or the cleanup error. On failure the interrupt stays disabled
 *         and reserved, and the error is logged.
 */
KERNELAPI oserr_t KERNELABI
InterruptReap(
    _In_ uuid_t id,
    _In_ int    retire);

/**
 * @brief Remove the bus handler from a reservation whose bus process ended.
 * Only InterruptReleaseProcess calls this, for a group of another process that
 * is attached to the bus. The caller first clears the group's shared enable
 * flag. This function then stops hardware delivery, waits for running handlers
 * and clears the bus handler pointer that dispatch uses. The device handler stays
 * bound, as its process is still running.
 *
 * @param id          Reservation in a group whose mutex the caller has locked.
 * @param detachedOut Set to 1 once dispatch can no longer reach the bus handler
 *                    through this reservation, also when the controller refused to stop.
 *                    Left at 0 when nothing was changed. The caller drops its bus handler
 *                    reference only when it is 1.
 * @return OS_EOK, OS_ENOENT or OS_EBUSY if the reservation was not found or is
 *         being changed, or the controller's error. On a controller error
 *         hardware delivery may stay on until the owner disables the group.
 */
KERNELAPI oserr_t KERNELABI
InterruptDetachBusHandler(
    _In_  uuid_t id,
    _Out_ int*   detachedOut);

/**
 * @brief Ends the hold of a one-shot line (docs/interrupt-oneshot-design.md,
 * O4). The driver calls ArchIrqStateEnable (row 19) for its enabled one-shot
 * group, and InterruptGroupSetEnabled passes the reservation of the group's
 * vector here. If that reservation holds its line, the line goes back to idle
 * and is unmasked. If the dispatch of the line still runs on another CPU, this
 * waits for it to finish first.
 *
 * The EOI is a different step. ArchInterruptAcknowledge tells the controller, in
 * interrupt context, that a CPU has finished the interrupt it took. This runs
 * later, in a system call, and unmasks a line that the kernel kept masked
 * after its fast handler answered handled.
 *
 * @param id Reservation of the caller. Must be called outside interrupt
 *           context.
 * @return OS_EOK, also when nothing was held or the reservation is gone (O13).
 *         OS_ENOENT if the reservation belongs to another process.
 *         OS_EINVALPARAMS in interrupt context or for an invalid ID.
 */
KERNELAPI oserr_t KERNELABI
InterruptEndHold(
    _In_ uuid_t id);

/**
 * @brief Remove a handler's resource mappings but keep its interrupt reserved.
 * A driver can then change its setup without giving up the interrupt. If
 * cleanup fails, retry InterruptUnbind before enabling the interrupt or binding
 * another handler.
 *
 * @param id Reservation ID.
 * @return OS_EOK on success, OS_EBUSY if enabled, or a cleanup error.
 */
KERNELAPI oserr_t KERNELABI
InterruptUnbind(
    _In_ uuid_t id);

/**
 * @brief Attaches a group's shared enable flag to a reserved interrupt, or
 *        removes it.
 *
 * Without a group flag, only the interrupt's own enable flag decides whether its
 * handler runs. Remove the flag only while the interrupt is disabled.
 *
 * Does not take the reservation's own Updating mark. The caller must have locked
 * the mutex of the group, or the group must not be in the group list yet.
 *
 * @param id           Interrupt reservation ID.
 * @param groupEnabled Pointer to the group's atomic enable flag, or NULL to
 *                     remove it.
 * @return OS_EOK, or OS_ENOENT if the reservation does not exist.
 */
oserr_t
InterruptAttachGroupFlag(
    _In_     uuid_t        id,
    _In_Opt_ _Atomic(int)* groupEnabled);

/**
 * @brief Checks that a reservation is bound and has no pending unbind cleanup.
 *
 * Does not take the reservation's own Updating mark. The caller must have locked
 * the mutex of the group, or the group must not be in the group list yet.
 * Otherwise the answer may be out of date when the call returns.
 *
 * @param id Interrupt reservation ID.
 * @return OS_EOK if ready to enable, OS_ENOENT if not found, or
 *         OS_EINVALPARAMS if unbound or awaiting cleanup.
 */
oserr_t
InterruptCheckBound(
    _In_ uuid_t id);

/**
 * @brief Checks that a reservation is not currently bound.
 *
 * Does not take the reservation's own Updating mark. The caller must have locked
 * the mutex of the group, or the group must not be in the group list yet.
 * Otherwise the answer may be out of date when the call returns.
 *
 * @param id Interrupt reservation ID.
 * @return OS_EOK if unbound, OS_ENOENT if not found, or OS_EBUSY if bound.
 */
oserr_t
InterruptCheckUnbound(
    _In_ uuid_t id);

#endif //!__VALI_INTERRUPTS_CORE_H__

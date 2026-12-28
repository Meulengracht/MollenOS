/**
 * MollenOS
 *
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
 *
 * Public kernel interrupt registration and dispatch API.
 */

#ifndef _MCORE_INTERRUPTS_H_
#define _MCORE_INTERRUPTS_H_

#include <interrupts/types.h>
#include <os/osdefs.h>
#include <os/context.h>

struct InterruptBusHandler;

/**
 * @brief Initialize the system's interrupt infrastructure, including
 * platform-specific setup. Call once during kernel boot before any interrupt
 * is reserved or handled.
 *
 * @return OS_EOK on success, or an error code if initialization fails.
 */
KERNELAPI oserr_t KERNELABI
SystemInterruptsInitialize(void);

/**
 * @brief Reserve an interrupt without binding a handler or enabling delivery.
 *
 * The flags say what the descriptor names:
 *   none              the line in Line.
 *   INTERRUPT_VECTOR  a list of lines in Vectors. The one whose table slot has the
 *                     fewest reservations is taken and written to Line.
 *   INTERRUPT_SOFT    a software interrupt. Line is its table index, or
 *                     INTERRUPT_NONE to get the one with the fewest reservations.
 *                     Can't be combined with INTERRUPT_VECTOR.
 *   INTERRUPT_MSI     a message, which its controller allocates.
 *
 * @param descriptor Source description. Platform routing may update Line and
 *                   AcpiConform, and message allocation writes MsiAddress and
 *                   MsiValue.
 * @param flags      INTERRUPT_* reservation flags.
 * @param idOut      Receives the reservation ID on success, or UUID_INVALID on
 *                   failure.
 * @return OS_EOK on success, or a validation, routing, or busy error.
 */
KERNELAPI oserr_t KERNELABI
InterruptReserve(
    _InOut_ InterruptDescriptor_t* descriptor,
    _In_    unsigned int           flags,
    _Out_   uuid_t*                idOut);

/**
 * @brief Map a handler's resources to an interrupt that is already reserved.
 * Kernel reservations must leave HandleResource as UUID_INVALID because kernel
 * handlers receive their Context instead of the resource table.
 *
 * The bus handler runs after the handler, for a device behind a bus that must
 * acknowledge the interrupt as well. It is stored together with the handler, and
 * InterruptUnbind clears both. A failed bind stores no bus handler.
 *
 * @param id         Interrupt reservation identity.
 * @param resources  Handler resource table to bind.
 * @param busHandler Bus handler, or NULL if the interrupt has none. The caller
 *                   must hold a reference to it while the interrupt is bound.
 * @return OS_EOK, OS_EINVALPARAMS if a kernel handler specifies an event or
 *         the table is invalid, OS_EBUSY if already bound, or a mapping error.
 */
KERNELAPI oserr_t KERNELABI
InterruptBind(
    _In_     uuid_t                      id,
    _In_     InterruptResourceTable_t*   resources,
    _In_Opt_ struct InterruptBusHandler* busHandler);

/**
 * @brief Enable or disable a reserved interrupt.
 * Must be called outside an interrupt handler. Disabling waits for any running
 * handlers to finish. A shared interrupt stays enabled while at least one
 * handler still needs it.
 *
 * @param id     Reservation ID.
 * @param enable 1 to enable delivery, or 0 to disable it.
 * @return OS_EOK on success, OS_EINVALPARAMS for an invalid enable value or
 *         interrupt context, OS_ENOENT if unknown, or a controller error.
 */
KERNELAPI oserr_t KERNELABI
InterruptSetEnabled(
    _In_ uuid_t id,
    _In_ int    enable);

/**
 * @brief Reserve, bind, and enable an interrupt from one descriptor.
 *
 * @param descriptor Interrupt source, context, and handler table.
 * @param flags      INTERRUPT_* flags.
 * @return Reservation ID on success, or UUID_INVALID on failure.
 */
KERNELAPI uuid_t KERNELABI
InterruptRegister(
    _In_ InterruptDescriptor_t* descriptor,
    _In_ unsigned int           flags);

/**
 * @brief Disable, unbind, and release a reserved interrupt.
 * Masks the hardware line if no other handlers share it.
 *
 * @param id Reservation ID returned by InterruptRegister or InterruptReserve.
 * @return OS_EOK on success, or a lookup or cleanup error.
 */
KERNELAPI oserr_t KERNELABI
InterruptUnregister(
    _In_ uuid_t id);

/**
 * @brief Set the interrupt-active state for the calling CPU.
 *
 * @param active Nonzero while executing inside an interrupt handler, zero otherwise.
 */
KERNELAPI void KERNELABI
InterruptSetActiveStatus(
    _In_ int active);

/**
 * @brief Get the interrupt-active state for the calling CPU.
 *
 * @return 1 if the calling CPU is inside an interrupt handler, 0 otherwise.
 */
KERNELAPI int KERNELABI
InterruptGetActiveStatus(void);

/**
 * @brief Run the interrupt handlers registered at the given table index.
 * Enters CPU interrupt accounting, dispatches handlers, sends EOI through
 * ArchInterruptAcknowledge, and returns the context to resume. The
 * architecture's interrupt entry calls this with interrupts disabled, and gets
 * them back disabled. An architecture with interrupt priorities changes them
 * around this call.
 *
 * @param context    Saved register frame of the interrupted thread.
 * @param tableIndex Interrupt table index to dispatch.
 * @return Context to restore on return from the interrupt.
 */
KERNELAPI Context_t* KERNELABI
InterruptHandle(
    _In_ Context_t* context,
    _In_ uint32_t   tableIndex);

/**
 * @brief Run interrupt handlers directly without entering CPU interrupt context.
 * Used by cascade and aggregate MSI parent handlers that already run inside
 * interrupt context and acknowledge their own parent controller.
 *
 * @param tableIndex Interrupt table index to dispatch.
 */
KERNELAPI void KERNELABI
InterruptHandleDirect(
    _In_ uint32_t tableIndex);

/**
 * @brief Adds a penalty to a slot of the interrupt table.
 *
 * A penalty counts as one reservation of the slot, but has no handler. Every real
 * reservation adds one too. If the slot had no reservation, it is not sharable:
 * every reservation is then refused with OS_EBUSY, and the kernel never picks the
 * slot from a list. On a slot that shared reservations already use, the penalty only
 * makes the slot look busier. It can't be taken back. The penalty stays for the life
 * of the system.
 *
 * @param tableIndex Interrupt table index of the slot. This is not a line. The
 *                   architecture gives the table index of a line.
 * @return OS_EOK on success, OS_EINVALPARAMS if out of range, or OS_EOOM if a
 *         sparse table leaf could not be allocated.
 */
KERNELAPI oserr_t KERNELABI
InterruptIncreasePenalty(
    _In_ int tableIndex);

#endif //!_MCORE_INTERRUPTS_H_

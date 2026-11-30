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
 * GEM interrupt. RP1 delivers the GEM's interrupt line as RP1 source 6, a
 * level-high source. A small fast handler switches the pending causes off
 * (masks them), clears them and wakes the module loop. This file sets the
 * interrupt up, takes it down and hands the recorded causes to the service
 * code in process.h, which empties the rings and switches the causes back on.
 */

#ifndef __RP1_GEM_INTERRUPT_H__
#define __RP1_GEM_INTERRUPT_H__

#include <ddk/interrupts/interrupt.h>
#include <os/osdefs.h>
#include <stdatomic.h>
#include <stdbool.h>

#include "mac.h"
#include "registers.h"

DECL_STRUCT(Rp1GemController);

// Index of the GEM interrupt in its firmware "interrupts" list. It is the only one.
#define RP1_GEM_INTERRUPT_INDEX 0U

// Causes the driver enables while the queues run, the same set as the Linux
// driver for RP1: received frames and overruns, sent frames, the end of the
// waiting frames (TXUBR, which also starts the TX restart check), transmit
// errors and DMA bus errors.
#define RP1_GEM_INTERRUPT_CAUSES \
    (RP1_GEM_INT_RCOMP | RP1_GEM_INT_ROVR | RP1_GEM_INT_TCOMP | RP1_GEM_INT_TXUBR | \
     RP1_GEM_INT_TUND | RP1_GEM_INT_RLE | RP1_GEM_INT_TXERR | RP1_GEM_INT_HRESP)

// Causes the service switches back on after it has handled them. HRESP stays
// off: it faults the session, and only the next start switches it on again.
#define RP1_GEM_INTERRUPT_SERVICE_CAUSES (RP1_GEM_INTERRUPT_CAUSES & ~RP1_GEM_INT_HRESP)

// Interrupt moderation for both directions, in microseconds. Linux uses 50 us
// (gem_init_intmod).
#define RP1_GEM_INTERRUPT_MODERATION_US 50U

/**
 * Memory the fast handler shares with the module. The kernel makes this range
 * available to the handler, so it must stay valid until the interrupt is
 * destroyed. Causes holds the RP1_GEM_INT_* bits the handler has masked but
 * the module has not yet picked up. Failures counts register writes and event
 * signals that failed inside the handler. The handler cannot log, so the
 * module reports the count for it. IsrClear tells the handler how this GEM
 * clears ISR. It is set before the handler is installed and never changes.
 */
typedef struct Rp1GemInterruptShared {
    atomic_uint         Causes;
    atomic_uint         Failures;
    enum Rp1GemIsrClear IsrClear;
} Rp1GemInterruptShared_t;

/**
 * RP1_GEM_INTERRUPT_EVENT_READY means the descriptor is open and in the
 * module's I/O set. The DDK Source tracks any partial handler setup.
 * RP1_GEM_INTERRUPT_ENABLED follows successful delivery setup. A failed
 * destroy keeps the state and descriptor for another attempt.
 */
enum Rp1GemInterruptState {
    RP1_GEM_INTERRUPT_NONE,
    RP1_GEM_INTERRUPT_EVENT_READY,
    RP1_GEM_INTERRUPT_ENABLED
};

/** Interrupt resources and setup state, protected by the adapter lock. */
typedef struct Rp1GemInterrupt {
    DeviceInterrupt_t         Source;
    Rp1GemInterruptShared_t   Shared;
    int                       EventDescriptor;
    enum Rp1GemInterruptState State;
} Rp1GemInterrupt_t;

/**
 * @brief Fast handler. Runs inside the kernel's interrupt handling, so it must
 * stay short.
 * Reads ISR, disables every pending cause in IDR and clears ISR, which makes
 * the interrupt line go quiet. RP1 acknowledges a level source after this
 * handler returns, so a register read makes sure the writes have reached the
 * GEM first. The handler then passes the causes on through the shared memory
 * and the event. Resource 0 supplies the register window and the shared memory.
 * @param interruptTable Kernel functions for register access and event signaling.
 * @param context Resource table prepared for this handler.
 * @return IRQSTATUS_HANDLED if a cause was pending, otherwise IRQSTATUS_NOT_HANDLED.
 */
__EXTERN irqstatus_t
Rp1GemFastInterrupt(
    _In_ InterruptFunctionTable_t* interruptTable,
    _In_ void*                     context);

/**
 * @brief Set up the interrupt and start delivering it to the module loop.
 * Creates the event descriptor, adds it to the loop's I/O set, installs the
 * fast handler and turns on delivery. The GEM's causes stay disabled until the
 * queues run. If a step fails, whatever was set up is left for
 * Rp1GemInterruptUnregister to clean up.
 * @param controller Identified GEM with mapped registers, protected by the adapter lock.
 * @return OS_EOK, or the first setup error.
 */
__EXTERN oserr_t
Rp1GemInterruptRegister(
    _InOut_ Rp1GemController_t* controller);

/**
 * @brief Disable the GEM's causes, stop delivery and give the interrupt back.
 * Safe to call when nothing was registered. If a step fails, the remaining
 * state is kept so the call can be repeated. Call it before the register
 * window is unmapped and before the platform device is stopped.
 * @param controller State protected by the adapter lock.
 * @return OS_EOK, or the error that needs another attempt.
 */
__EXTERN oserr_t
Rp1GemInterruptUnregister(
    _InOut_ Rp1GemController_t* controller);

/**
 * @brief Check if an I/O set event belongs to the interrupt.
 * @param controller State protected by the adapter lock.
 * @param descriptor Descriptor reported by the I/O set.
 * @return true if the descriptor is the registered event descriptor.
 */
__EXTERN bool
Rp1GemInterruptIsEvent(
    _In_ const Rp1GemController_t* controller,
    _In_ int                       descriptor);

/**
 * @brief Take the causes the fast handler has recorded and set the record back
 * to zero. A cause the handler records after this call is kept for the next
 * one. Also reports the register writes and event signals that failed inside
 * the handler, which cannot log for itself.
 * @param controller State protected by the adapter lock.
 * @return RP1_GEM_INT_* bits the handler disabled since the last call. Zero if
 *         there are none, or if the interrupt is not in use.
 */
__EXTERN uint32_t
Rp1GemInterruptTakeCauses(
    _InOut_ Rp1GemController_t* controller);

/**
 * @brief Set the event descriptor back to "not signaled" after a wake-up.
 * Call it before Rp1GemInterruptTakeCauses. If the handler runs after this
 * point it signals again, so its causes always get a wake-up. A failure is
 * logged and not returned, because the causes are picked up either way.
 * @param controller State with a registered interrupt, protected by the adapter lock.
 */
__EXTERN void
Rp1GemInterruptResetEvent(
    _InOut_ Rp1GemController_t* controller);

/**
 * @brief Enable causes in IER. Does nothing while the interrupt is not in use
 * or the queues are not running, since causes stay disabled then. Bits
 * outside RP1_GEM_INTERRUPT_CAUSES are ignored.
 * @param controller State protected by the adapter lock.
 * @param causes RP1_GEM_INT_* bits to enable.
 * @return Register write status.
 */
__EXTERN oserr_t
Rp1GemInterruptUnmask(
    _In_ Rp1GemController_t* controller,
    _In_ uint32_t            causes);

#endif //!__RP1_GEM_INTERRUPT_H__

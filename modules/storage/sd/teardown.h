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
 * SD slot teardown: stop a slot from the module's teardown, wait for it
 * once, and remember where the stop stands for the next attempt.
 *
 * A host module keeps one SDSlotTeardown_t per slot. Its teardown calls
 * SDSlotTeardownStop, and its Stopped callback (slot.h) passes the status on
 * to SDSlotTeardownOnStopped. A teardown that does not finish is tried again
 * later by the module, with SDSlotTeardownStop again. Its retry pass skips a
 * slot that SDSlotTeardownIsKept reports.
 *
 * The rules, with the states of enum SDSlotTeardownState:
 * - Only the first SDSlotTeardownStop calls SDSlotStop and waits for the
 *   Stopped callback, at most 45 seconds. A stop that could not be scheduled
 *   is tried again by the next call.
 * - When that wait ends without the callback, it is logged once. Later calls
 *   only check whether the callback has arrived since, and never wait
 *   again. So a slot that is slow to stop does not hold the module's lock
 *   for 45 seconds on every retry.
 * - A slot that keeps DMA memory the controller may still use (Stopped with
 *   OS_EBUSY) is never destroyed. It is logged once and then kept for good.
 *   The module must then also keep the controller, its worker and its DMA
 *   memory.
 *
 * Threading: SDSlotTeardownOnStopped runs on the controller worker, from the
 * slot's Stopped callback. The other functions run in the module's own jobs,
 * never on that worker, and the module calls them for one slot from one job
 * at a time (sdhci holds its g_lock).
 *
 * Locking: Lock guards State and SlotStatus. SDSlotTeardownOnStopped writes
 * them and signals Changed. SDSlotTeardownStop reads them and waits on
 * Changed. Nothing else is done under Lock. slot.c itself takes no lock.
 */

#ifndef __SD_TEARDOWN_H__
#define __SD_TEARDOWN_H__

#include <os/usched/cond.h>
#include <os/usched/mutex.h>
#include "slot.h"

/**
 * @brief Where the stop of a slot stands. Guarded by SDSlotTeardown_t.Lock.
 */
enum SDSlotTeardownState {
    // No teardown has asked the slot to stop yet. Also the value while no
    // slot has been created.
    SDSlotTeardownNotStarted,
    // SDSlotStop has been called, and the first teardown waits for the
    // Stopped callback.
    SDSlotTeardownStopping,
    // The first teardown waited without getting the Stopped callback and
    // logged it. Later calls only check whether the callback has arrived
    // since, and never wait again.
    SDSlotTeardownLate,
    // The Stopped callback has run, with SlotStatus. With OS_EOK the slot can
    // be destroyed.
    SDSlotTeardownStopped,
    // The Stopped callback reported that the slot keeps DMA memory the
    // controller may still use (SlotStatus is not OS_EOK). Logged once. The
    // slot is kept for good and never destroyed.
    SDSlotTeardownKept
};

/**
 * @brief The stop of one slot. Set up with SDSlotTeardownInitialize, before
 * the slot is created.
 */
typedef struct SDSlotTeardown {
    // Number of the slot in the log, normally the deviced device ID.
    uuid_t                   LogId;
    struct usched_mtx        Lock;
    struct usched_cnd        Changed;
    enum SDSlotTeardownState State;
    // Status of the Stopped callback. Valid from SDSlotTeardownStopped on.
    oserr_t                  SlotStatus;
} SDSlotTeardown_t;

/**
 * @brief Prepare the lock and the condition, in the state
 * SDSlotTeardownNotStarted.
 *
 * @param teardown The teardown to prepare. It must not be in use.
 * @param logId Number of the slot in the log.
 */
__EXTERN void
SDSlotTeardownInitialize(
    _In_ SDSlotTeardown_t* teardown,
    _In_ uuid_t            logId);

/**
 * @brief Record that the slot has stopped. Called from the slot's Stopped
 * callback, on the worker, and wakes a teardown that waits for it.
 *
 * @param teardown The teardown of the slot.
 * @param status The status of the Stopped callback (see slot.h).
 */
__EXTERN void
SDSlotTeardownOnStopped(
    _In_ SDSlotTeardown_t* teardown,
    _In_ oserr_t           status);

/**
 * @brief Stop the slot and destroy it. The slot takes its disk away first,
 * see SDSlotStop.
 *
 * Only the first call waits for the Stopped callback. A slot that is late
 * and a slot that keeps DMA memory are each logged once, when first seen.
 * Later calls return the same error without a new log line. The caller
 * keeps the worker running for as long as this does not return OS_EOK.
 *
 * @param teardown The teardown of the slot.
 * @param slot The slot. Set to NULL once the slot is destroyed. A NULL slot
 *             returns OS_EOK at once.
 * @return OS_EOK once the slot is destroyed. OS_ETIMEOUT while the Stopped
 *         callback has not arrived (OS_EUNKNOWN on the first call when the
 *         clock for the wait could not be read). The status of the Stopped
 *         callback for a slot that is kept. The SDSlotStop or SDSlotDestroy
 *         error when that call failed. OS_EUNKNOWN for a state that the
 *         rules do not allow.
 */
__EXTERN oserr_t
SDSlotTeardownStop(
    _In_    SDSlotTeardown_t* teardown,
    _InOut_ SDSlot_t**        slot);

/**
 * @brief Whether the slot is kept for good, because it keeps DMA memory the
 * controller may still use. The module's retry pass skips such a slot.
 *
 * @param teardown The teardown of the slot.
 * @return True from the call of SDSlotTeardownStop that found the slot kept.
 */
__EXTERN bool
SDSlotTeardownIsKept(
    _In_ SDSlotTeardown_t* teardown);

#endif //!__SD_TEARDOWN_H__

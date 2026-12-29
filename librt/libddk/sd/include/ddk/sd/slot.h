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
 * SD slot: the whole life of the card in one slot.
 *
 * One slot belongs to one host. It finds out when a card is put in or taken
 * out, sets the card up, publishes it as a disk through the storage adapter
 * (storage.h), sets the card up again when it stops working, and takes the
 * disk away again on removal, on a host failure or when the module stops the
 * slot. The states and what moves the slot between them are described at
 * the top of slot.c.
 *
 * The slot puts its disk on the module's disk list (disks.h) and takes it
 * off again, and it takes each new storage device ID from there. It tells
 * the module when the host has failed and when a stop has finished.
 *
 * Threading: SDSlotCreate, SDSlotStart, SDSlotStop and SDSlotDestroy may be
 * called from any job. Start and Stop only schedule work on the controller
 * worker. Everything else, every callback included, runs on that worker.
 */

#ifndef __SD_SLOT_H__
#define __SD_SLOT_H__

#include "sectors.h"
#include "storage.h"

// One slot. Its fields are private to the slot files (slot_private.h).
typedef struct SDSlot SDSlot_t;

// An unregister that could not be sent, or whose answer was an error or
// unknown, is sent again after SD_SLOT_UNREGISTER_RETRY_US, at most
// SD_SLOT_UNREGISTER_ATTEMPTS times in all. After that the slot goes on, and
// the error is logged.
#define SD_SLOT_UNREGISTER_ATTEMPTS 3U
#define SD_SLOT_UNREGISTER_RETRY_US 1000000U

// Longest wait for the adapter to hand back its memory when the disk goes
// away. A chunk that runs then is stopped through the host, which takes
// milliseconds. Should the stop not work, the chunk ends at its data timeout:
// at most SD_SECTOR_ACCESS_TOTAL_LIMIT_US plus its time on the bus. The
// margin covers the bus time of a 1 MiB chunk at the default data clock
// (under 1 s on one data line) and the adapter's cleanup retries. A card that
// the recovery ladder slowed far below that clock can take longer. After the
// wait the adapter is kept for good.
#define SD_SLOT_DESTROY_WAIT_MARGIN_US 5000000U
#define SD_SLOT_DESTROY_WAIT_US        (SD_SECTOR_ACCESS_TOTAL_LIMIT_US + SD_SLOT_DESTROY_WAIT_MARGIN_US)

// Longest time from SDSlotStop to the Stopped callback, apart from the
// worker waking late: filed's answer to a register that is still on its way,
// every unregister attempt with its answer and the delay before the next,
// and the wait for the adapter's memory. A module that waits for the stop
// (teardown.h) builds its own wait from this.
#define SD_SLOT_STOP_BUDGET_US                                                              \
    (SD_STORAGE_REGISTRATION_WAIT_US +                                                       \
     SD_SLOT_UNREGISTER_ATTEMPTS * (SD_STORAGE_REGISTRATION_WAIT_US + SD_SLOT_UNREGISTER_RETRY_US) + \
     SD_SLOT_DESTROY_WAIT_US)

/**
 * @brief Calls the slot makes to the module, all on the controller worker.
 * Every member is required. None may wait for the worker.
 */
typedef struct SDSlotCallbacks {
    /**
     * The host has failed (SDHostEventFailed, a request that ended without
     * proof that the controller stopped, or card setup that failed in a host
     * operation such as SetBus before a command reached the card). The slot
     * takes the disk away and tries one host reset later. Called once per
     * failure.
     *
     * When the host fails again after a reset that worked, before any card
     * has become ready, the slot is called once more and then stays failed
     * without another reset. The same holds when the slot cannot set its
     * host event handler at start. Only SDSlotStop ends that state. The
     * module may then create a new slot.
     */
    void (*HostFailed)(
        _In_ SDSlot_t* slot,
        _In_ void*     context);

    /**
     * SDSlotStop has finished. Called exactly once.
     *
     * @param status OS_EOK when the slot holds nothing any more and may be
     *               destroyed. OS_EBUSY when it keeps DMA memory that the
     *               controller may still use. The module must then keep the
     *               controller, its worker and the slot as they are.
     *               A module that stops its slots with teardown.h passes
     *               the status on to SDSlotTeardownOnStopped.
     */
    void (*Stopped)(
        _In_ SDSlot_t* slot,
        _In_ oserr_t   status,
        _In_ void*     context);
} SDSlotCallbacks_t;

/**
 * @brief What the module gives a new slot.
 */
typedef struct SDSlotParameters {
    // Number of the slot in the log, normally the deviced device ID.
    uuid_t                   LogId;
    // filed's driver ID for this module (SDStorageParameters_t.DriverId).
    uuid_t                   DriverId;
    // Must stay valid until the slot is destroyed.
    const SDSlotCallbacks_t* Callbacks;
    // Passed to every call in Callbacks.
    void*                    Context;
} SDSlotParameters_t;

/**
 * @brief Create a slot for a host. Nothing runs until SDSlotStart.
 *
 * @param host Host of the slot. Must stay valid until the slot is destroyed,
 *             and its worker must run until the Stopped callback.
 * @param parameters Read during the call only.
 * @param slotOut Receives the slot.
 * @return OS_EOK, OS_EINVALPARAMS for a NULL argument, a missing callback
 *         or a host without one of the operations the slot uses, or
 *         OS_EOOM.
 */
__EXTERN oserr_t
SDSlotCreate(
    _In_  SDHost_t*                 host,
    _In_  const SDSlotParameters_t* parameters,
    _Out_ SDSlot_t**                slotOut);

/**
 * @brief Start the slot. Any job may call it.
 *
 * Schedules the start on the worker, which sets the host's event handler,
 * reads the card state once and looks for a card.
 *
 * @param slot The slot.
 * @return OS_EOK, or the Schedule error.
 */
__EXTERN oserr_t
SDSlotStart(
    _In_ SDSlot_t* slot);

/**
 * @brief Stop the slot. Any job may call it, as often as it likes.
 *
 * Schedules the stop on the worker. The slot stops card setup and its own
 * commands, takes the disk away (requests fail with OS_ECANCELLED), waits
 * for filed's answers and destroys the adapter. Then the Stopped callback
 * runs, exactly once however often this was called.
 *
 * @param slot The slot.
 * @return OS_EOK when the stop is scheduled or already on its way, or the
 *         Schedule error.
 */
__EXTERN oserr_t
SDSlotStop(
    _In_ SDSlot_t* slot);

/**
 * @brief Free a slot that has stopped, or that was never started.
 *
 * Any job may call it, but only after the Stopped callback has run, or
 * before SDSlotStart was called. The worker does not touch the slot after
 * the Stopped callback, so this function reads the slot without a lock.
 *
 * @param slot Slot to free. NULL does nothing.
 * @return OS_EOK when the slot was freed. OS_EBUSY while it runs, or when it
 *         keeps DMA memory (see SDSlotCallbacks_t.Stopped). Nothing changes
 *         then.
 */
__EXTERN oserr_t
SDSlotDestroy(
    _In_ SDSlot_t* slot);

#endif //!__SD_SLOT_H__

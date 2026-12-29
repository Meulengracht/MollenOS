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
 * SD storage adapter, private header. Internal to the three adapter files:
 * - storage.c: the request path (admission, queue, chunk mapping and
 *   transfer, release, recovery wait), stop, abort, pause and resume, and
 *   create and destroy.
 * - storage_identity.c: the disk serial and model, and the descriptor that
 *   answers a stat query.
 * - storage_registration.c: sys_storage register and unregister with filed,
 *   and the wait for filed's answer.
 * storage.h is the public interface. Nothing outside these three files may
 * include this header.
 */

#ifndef __SD_STORAGE_PRIVATE_H__
#define __SD_STORAGE_PRIVATE_H__

#include <gracht/link/vali.h>
#include <stdatomic.h>

#include <ddk/sd/sectors.h>
#include <ddk/sd/storage.h>

// One transfer request. Defined and used in storage.c only.
struct __Request;

// Whether __StartNext is running its loop. A request that ends inside the
// loop calls __StartNext again, which then returns at once.
enum SDStorageStartLoop {
    SDStorageStartLoopIdle,
    SDStorageStartLoopRunning
};

/**
 * @brief Where the disk stands with filed, and the sys_storage request that
 * waits for filed's answer. Used on the worker only, by
 * storage_registration.c. SDStorageDestroy reads State.
 */
typedef struct SDStorageRegistration {
    enum SDStorageRegistrationState State;
    struct vali_link_message        Message;
    // Microseconds spent waiting for the answer, counted from the polls.
    uint32_t                        WaitedUs;
    // Work item that looks for the answer.
    SDWork_t                        Check;
    SDStorageRegistrationDoneFn     Done;
    void*                           DoneContext;
} SDStorageRegistration_t;

/**
 * @brief State of one adapter. Fields marked "fixed" are set by
 * SDStorageCreate and never change, so any job may read them.
 */
struct SDStorage {
    // Fixed.
    SDCard_t*                   Card;
    SDHost_t*                   Host;
    StorageDescriptor_t         Descriptor;
    bool                        WriteProtected;
    // Largest chunk in bytes: 1 MiB or the host's block count limit.
    size_t                      ChunkLimit;
    // Media generation of the card this adapter was created for.
    uint32_t                    MediaGeneration;
    // The owner's calls. NULL when it set none.
    const SDStorageCallbacks_t* Callbacks;
    void*                       CallbackContext;

    // Queue state, shared with the queued jobs. StopCause is OS_EOK while
    // the adapter takes requests, and the error for new and queued requests
    // after it stopped (see SDStorageStop). The first cause stays.
    atomic_int                  StopCause;
    atomic_uint                 QueueCount;

    // Worker only.
    struct __Request*           QueueHead;
    struct __Request*           QueueTail;
    struct __Request*           Active;
    // Answered requests whose memory the controller may still use.
    struct __Request*           Held;
    // Delays of the running request: pool and conflict waits, cleanup retries.
    SDWork_t                    Retry;
    SDSectorIo_t                Io;
    SDStorageRegistration_t     Registration;
    // SDStoragePause was called: queued requests do not start.
    bool                        Paused;
    enum SDStorageStartLoop     StartLoop;
    // A request ran since the last Idle call, see __NotifyBusy.
    bool                        Busy;
};

/**
 * @brief Fill in adapter->Descriptor from the card and the parameters: the
 * IDs, the read-only flag, the geometry, the model and the serial.
 * Defined in storage_identity.c. Called once, by SDStorageCreate.
 *
 * @param adapter Adapter whose Card is set.
 * @param parameters The parameters given to SDStorageCreate.
 * @return OS_EOK, or the SDStorageFormatCardSerial error (logged).
 */
__EXTERN oserr_t
SDStorageFillDescriptor(
    _In_ SDStorage_t*                 adapter,
    _In_ const SDStorageParameters_t* parameters);

/**
 * @brief Prepare the registration state of a new adapter: no request, and
 * the work item that looks for filed's answer. Defined in
 * storage_registration.c. Called once, by SDStorageCreate.
 *
 * @param adapter The new adapter.
 */
__EXTERN void
SDStorageRegistrationInitialize(
    _In_ SDStorage_t* adapter);

#endif //!__SD_STORAGE_PRIVATE_H__

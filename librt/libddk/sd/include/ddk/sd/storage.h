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
 * SD storage adapter: the part between the storage IPC contract
 * (ctt_storage stat, transfer and flush, sys_storage register and
 * unregister) and one ready SD card.
 *
 * One adapter publishes one card as a disk. It answers stat queries from the
 * card's identity and geometry, queues transfer requests, splits each into
 * DMA chunks and runs them as sector I/O (sectors.h), one request at a time
 * in arrival order. It uses only the host contract, the card layer, the DDK
 * DMA calls and the storage IPC helpers, so it works with any host engine.
 * The life of one request is described at the top of storage.c.
 *
 * Threading: SDStorageDescribe, SDStorageTransfer and SDStorageFlush may be
 * called from any job, for example the IPC handlers. Every other function
 * runs on the controller worker, like the host operations. The caller must
 * make sure that no other job is inside one of those three when it destroys
 * the adapter.
 */

#ifndef __SD_STORAGE_H__
#define __SD_STORAGE_H__

#include <ddk/storage/storage.h>
#include <ctt_storage_service.h>
#include <sys_storage_service.h>

#include "card.h"

struct gracht_message;

// One adapter. Its fields are private to the adapter (storage_private.h).
typedef struct SDStorage SDStorage_t;

// Most requests an adapter holds at once, counted from admission until the
// answer, the running request included. One more is answered OS_EBUSY before
// its buffer is attached, and the client sends it again.
#define SD_STORAGE_QUEUE_LIMIT 64U

// Size of one sector in bytes, the only sector size the adapter reports.
#define SD_STORAGE_SECTOR_SIZE 512U

// Longest wait for filed's answer to one register or unregister request.
// After it the request is abandoned, and done gets OS_ETIMEOUT. The slot's
// stop budget (SD_SLOT_STOP_BUDGET_US) is built from it.
#define SD_STORAGE_REGISTRATION_WAIT_US 5000000U

typedef struct SDStorageCallbacks {
    // A request starts while the adapter was idle.
    void (*Busy)(
        _In_ SDStorage_t* adapter,
        _In_ void*        context);
    // The last request was answered and no other request waits.
    void (*Idle)(
        _In_ SDStorage_t* adapter,
        _In_ void*        context);
    // A chunk failed on the card: a timeout, a CRC or DMA fault, a card
    // error, a card in the wrong state, or a removed card (status
    // OS_ETIMEOUT, OS_EDEVFAULT, OS_EPROTOCOL or OS_ENOENT). The chunk's
    // memory has been handed back. The request keeps its attachment and
    // waits, and the requests behind it wait too, until the owner calls
    // SDStorageRecoveryDone or SDStorageStop. Without this member the
    // request fails at once with the chunk's error.
    void (*ChunkFailed)(
        _In_ SDStorage_t*         adapter,
        _In_ enum SDDataDirection direction,
        _In_ oserr_t              status,
        _In_ void*                context);
} SDStorageCallbacks_t;

/**
 * @brief Identity the caller gives a new adapter.
 */
typedef struct SDStorageParameters {
    uuid_t                      DriverId;
    uuid_t                      DeviceId;
    // Media generation of the card (SDCard_t.MediaGeneration).
    uint32_t                    MediaGeneration;
    const SDStorageCallbacks_t* Callbacks;
    // Passed to every call in Callbacks.
    void*                       CallbackContext;
} SDStorageParameters_t;

// Where the disk stands with filed, as far as the adapter knows. The adapter
// is the one place that tracks it. Its owner asks with
// SDStorageGetRegistration.
enum SDStorageRegistrationState {
    // filed does not list the disk: it was never registered, filed refused
    // it, or filed answered an unregister with OS_EOK or OS_ENOENT.
    SDStorageNotRegistered,
    // The register request waits for filed's answer.
    SDStorageRegistering,
    // filed may list the disk. It accepted the register request, or its
    // answer is unknown (OS_ETIMEOUT, OS_EPROTOCOL). An unknown answer counts
    // as registered, so the owner sends the unregister in any case, and
    // filed answers OS_ENOENT if it never took the disk. An unregister that
    // ended with another error leaves the disk here too.
    SDStorageRegistered,
    // The unregister request waits for filed's answer.
    SDStorageUnregistering
};

/**
 * Called once when filed has answered a registration or unregistration.
 * SDStorageGetRegistration already gives the state the answer led to.
 *
 * @param adapter The adapter.
 * @param result filed's result (see protocols/storage.gr): OS_EOK, OS_EEXISTS,
 *               OS_EOOM or OS_EINVALPARAMS for register, OS_EOK or OS_ENOENT
 *               for unregister. OS_ETIMEOUT when filed sent no answer within
 *               the wait, and OS_EPROTOCOL when the answer could not be read.
 *               In both of those cases the outcome is unknown.
 * @param context The context given with the request.
 */
typedef void (*SDStorageRegistrationDoneFn)(
    _In_ SDStorage_t* adapter,
    _In_ oserr_t      result,
    _In_ void*        context);

// What follows the CID part of a disk serial. Two cards with the same CID
// would otherwise get the same serial, and filed mounts each disk at
// /storage/<Serial>. The disk list (disks.h) picks the suffix.
enum SDStorageSerialSuffix {
    // No suffix, for example "SD03-SU08G-1A2B3C4D". The serial of a card
    // whose CID no listed disk shares.
    SDStorageSerialSuffixNone,
    // "-G<media generation>", for example "SD03-SU08G-1A2B3C4D-G2". The
    // usual serial of a second card with the same CID.
    SDStorageSerialSuffixGeneration,
    // "-D<storage device ID>", for example "SD03-SU08G-1A2B3C4D-D7", when
    // the generation form is in use too. The disk list never hands out a
    // storage device ID twice, so no listed disk has this serial.
    SDStorageSerialSuffixDeviceId
};

/**
 * @brief Build the disk serial from the card's CID.
 *
 * filed mounts each disk at /storage/<Serial>, so the serial is never empty
 * and holds only letters, digits, '-' and '_'. Format for an SD card:
 * "SD<MID>-<PNM>-<PSN>", with the manufacturer ID as two hex digits, the
 * product name with every character other than a letter or digit replaced by
 * '_' (trailing spaces and zero bytes removed, "NONAME" when nothing is left),
 * and the serial number as eight hex digits. The suffix follows (see
 * SDStorageSerialSuffix). Example: "SD03-SU08G-1A2B3C4D-G2".
 *
 * An MMC device (SDCard_t.Kind is SDCardKindMmc) follows the same rules with
 * the prefix "M" and its six-character product name: "M<MID>-<PNM>-<PSN>",
 * for example "M15-8GTF4R-1A2B3C4D-G2". The prefix has one letter so the
 * longest serial, with a ten-digit suffix number, still fits in 32 bytes.
 *
 * @param card Card whose Kind and decoded CID (SDRegisters.Cid for an SD
 *             card, MMCRegisters.Cid for an MMC device) are set. Only read.
 * @param suffix Suffix to append.
 * @param suffixNumber The media generation for SDStorageSerialSuffixGeneration,
 *                     the storage device ID for SDStorageSerialSuffixDeviceId.
 *                     Not used without a suffix.
 * @param serial Receives the serial with a terminating zero.
 * @param size Size of serial in bytes. 32 bytes (StorageDescriptor_t.Serial)
 *             always fit.
 * @return OS_EOK, OS_EINVALPARAMS for a NULL pointer or an unknown suffix,
 *         or OS_EBUFFER when the serial does not fit in size bytes.
 */
__EXTERN oserr_t
SDStorageFormatCardSerial(
    _In_  const SDCard_t*            card,
    _In_  enum SDStorageSerialSuffix suffix,
    _In_  uint32_t                   suffixNumber,
    _Out_ char*                      serial,
    _In_  size_t                     size);

/**
 * @brief Change the suffix of the disk serial. A new adapter has none.
 *
 * Only the disk list calls it, under its lock and before it lists the
 * adapter (SDDisksAdd). No other job can reach the adapter's descriptor
 * then, so the serial may change although SDStorageDescribe runs in any job.
 *
 * @param adapter Adapter that is not on the disk list.
 * @param suffix Suffix to use. The number is the adapter's media generation
 *               or its storage device ID (see SDStorageSerialSuffix).
 * @return OS_EOK, OS_EINVALPARAMS for a NULL adapter, or the
 *         SDStorageFormatCardSerial error (logged). The serial is unchanged
 *         on failure.
 */
__EXTERN oserr_t
SDStorageSetSerialSuffix(
    _In_ SDStorage_t*               adapter,
    _In_ enum SDStorageSerialSuffix suffix);

/**
 * @brief Create an adapter for a ready card.
 *
 * Reads the card's identity, geometry and write protection once. The card
 * and its host must stay valid until the adapter is destroyed. The adapter
 * accepts requests at once, before it is registered with filed. Before each
 * chunk it checks that the card is still ready and still has the media
 * generation from parameters. A chunk for another card fails with OS_ENOENT
 * and never reaches it.
 *
 * @param card Card in SDCardStateReady with 512-byte sectors.
 * @param parameters Identity of the disk. Read during the call only.
 * @param adapterOut Receives the adapter.
 * @return OS_EOK, OS_EINVALPARAMS for a NULL argument, a card that is not
 *         ready, a host without a DMA context or a host whose limits do not
 *         allow one 512-byte sector, or OS_EOOM.
 */
__EXTERN oserr_t
SDStorageCreate(
    _In_  SDCard_t*                    card,
    _In_  const SDStorageParameters_t* parameters,
    _Out_ SDStorage_t**                adapterOut);

/**
 * @brief Destroy a stopped adapter that holds nothing any more.
 *
 * @param adapter Adapter to destroy. NULL does nothing.
 * @return OS_EOK when the adapter was freed.
 *         OS_EBUSY while it still accepts requests (call SDStorageStop
 *         first), while requests are not answered yet, while a registration
 *         waits for filed, or while it keeps memory that the controller may
 *         still use (see SDStorageStop). Nothing changes then.
 */
__EXTERN oserr_t
SDStorageDestroy(
    _In_ SDStorage_t* adapter);

/**
 * @brief Fill in the answer to a ctt_storage stat query. Any job may call it.
 *
 * @param adapter The adapter.
 * @param descriptorOut Receives the disk description: device and driver ID,
 *                      STORAGE_READONLY in Flags for a write protected card,
 *                      model and serial from the CID, 512-byte sectors, the
 *                      64-bit sector count and one LUN.
 * @return OS_EOK, or OS_EINVALPARAMS for a NULL argument.
 */
__EXTERN oserr_t
SDStorageDescribe(
    _In_  SDStorage_t*         adapter,
    _Out_ StorageDescriptor_t* descriptorOut);

/**
 * @brief Take one ctt_storage transfer request and answer it exactly once.
 *
 * Any job may call it, normally the transfer IPC handler. The answer may be
 * sent before the function returns: at once for a request that fails the
 * checks, otherwise from the controller worker once the request has finished
 * and its memory has been handed back.
 *
 * Checks, in order, each answered at once without touching the buffer:
 * OS_EINVALPARAMS for a direction other than read or write, a zero sector
 * count, a byte length above 32 bits, or a range outside the card,
 * OS_EPERMISSIONS for a write to a write protected card, the stop cause after
 * SDStorageStop, and OS_EBUSY while SD_STORAGE_QUEUE_LIMIT requests are held.
 * Errors from StorageAttachTransfer are answered as they are.
 *
 * @param adapter The adapter.
 * @param message The IPC message of the request. Copied when the request is
 *                queued, so it is only read during the call.
 * @param direction Read or write.
 * @param firstSector First sector of the request.
 * @param sectorCount Number of sectors.
 * @param buffer The transfer buffer description from the request.
 */
__EXTERN void
SDStorageTransfer(
    _In_ SDStorage_t*                   adapter,
    _In_ struct gracht_message*         message,
    _In_ enum sys_transfer_direction    direction,
    _In_ uint64_t                       firstSector,
    _In_ size_t                         sectorCount,
    _In_ const struct sys_shm_transfer* buffer);

/**
 * @brief Answer a ctt_storage flush request. Any job may call it, and it
 * never waits.
 *
 * The card layer never turns on a volatile write cache, so a write that the
 * adapter has answered is already stored on the card. No command is sent,
 * and the flush does not wait for queued requests: the contract only covers
 * writes that were answered before the flush arrived.
 *
 * @param adapter The adapter.
 * @return OS_EOK while the adapter takes requests. The stop cause after
 *         SDStorageStop (for example OS_ENOENT after removal), the same
 *         answer a transfer would get. OS_EINVALPARAMS for a NULL adapter.
 */
__EXTERN oserr_t
SDStorageFlush(
    _In_ SDStorage_t* adapter);

/**
 * @brief Stop taking requests and fail every queued one.
 *
 * New requests are answered with cause. Queued requests are answered with
 * cause once their attachment is released. A request that waits for device
 * pool memory or for a buffer conflict to clear stops waiting and fails with
 * cause. A request that waits after a failed chunk (SDStorageCallbacks_t)
 * stops waiting and fails with the error of that chunk. A running chunk
 * finishes (SDStorageAbort stops it instead), and the request then fails
 * with cause unless that chunk was its last. A second call keeps the first
 * cause.
 *
 * The adapter also stops by itself, with OS_EDEVFAULT, when a chunk ends
 * without proof that the controller stopped. That request is answered with
 * OS_EDEVFAULT, and its mapping and attachment are kept for good: nothing
 * releases them, and SDStorageDestroy refuses with OS_EBUSY from then on.
 * SDStorageMemoryInUse reports this state, so the owner can keep the
 * adapter instead of destroying it.
 *
 * @param adapter Adapter to stop.
 * @param cause Error for the requests that are failed, for example
 *              OS_ENOENT after removal or OS_ECANCELLED at shutdown. OS_EOK
 *              is replaced by OS_ECANCELLED.
 */
__EXTERN void
SDStorageStop(
    _In_ SDStorage_t* adapter,
    _In_ oserr_t      cause);

/**
 * @brief SDStorageStop, and stop the running chunk as well.
 *
 * The chunk's command is stopped through the host (SDSectorIoCancel), and
 * its request is answered with cause once the host has proven that the
 * controller stopped and the memory has been handed back. A write stopped
 * this way confirms no sectors of that chunk. Without stop proof the adapter
 * keeps the memory, as SDStorageStop describes. Worker only.
 *
 * @param adapter Adapter to stop.
 * @param cause As SDStorageStop.
 */
__EXTERN void
SDStorageAbort(
    _In_ SDStorage_t* adapter,
    _In_ oserr_t      cause);

/**
 * @brief Keep queued requests from starting, for example while the owner
 * sends a command of its own to the card. Requests are still admitted and
 * queued. Worker only.
 *
 * @param adapter The adapter.
 * @return OS_EOK when no request runs and none starts until
 *         SDStorageResume. OS_EBUSY while a request runs. Nothing changes.
 */
__EXTERN oserr_t
SDStoragePause(
    _In_ SDStorage_t* adapter);

/**
 * @brief Undo SDStoragePause and start the next queued request. Worker only.
 *
 * @param adapter The adapter.
 */
__EXTERN void
SDStorageResume(
    _In_ SDStorage_t* adapter);

/**
 * @brief End the wait of a request whose chunk failed (see
 * SDStorageCallbacks_t.ChunkFailed). Worker only.
 *
 * A read goes on from its first unconfirmed sector when cardBack is set and
 * it has not been sent again after a recovery before. Every other request
 * fails with the error of its chunk: a write is never sent again, because
 * the card may have stored part of it. The queued requests run afterwards in
 * arrival order.
 *
 * @param adapter The adapter.
 * @param cardBack True when the same card works again, for example after it
 *                 was set up again and its identity matched.
 * @return OS_EOK, or OS_ENOENT when no request waits.
 */
__EXTERN oserr_t
SDStorageRecoveryDone(
    _In_ SDStorage_t* adapter,
    _In_ bool         cardBack);

/**
 * @brief Whether the adapter keeps memory that the controller may still use,
 * after a chunk ended without proof that the controller stopped (see
 * SDStorageStop). Such an adapter is never destroyed. Worker only.
 *
 * @param adapter The adapter.
 * @return True while that memory is kept.
 */
__EXTERN bool
SDStorageMemoryInUse(
    _In_ SDStorage_t* adapter);

/**
 * @brief Where the disk stands with filed. Worker only.
 *
 * @param adapter The adapter.
 * @return The registration state. SDStorageNotRegistered for a NULL adapter.
 */
__EXTERN enum SDStorageRegistrationState
SDStorageGetRegistration(
    _In_ SDStorage_t* adapter);

/**
 * @brief Register the disk with filed, with the removable flag.
 *
 * Sends sys_storage register and returns. filed's result arrives later
 * through done, see storage_registration.c for why the worker never waits
 * for it.
 *
 * @param adapter The adapter.
 * @param done Called once with filed's result.
 * @param context Passed to done.
 * @return OS_EOK when the request was sent. done follows exactly once.
 *         OS_EINVALPARAMS for a NULL argument, OS_EBUSY while an earlier
 *         registration or unregistration waits for filed, OS_EUNKNOWN when
 *         the request could not be sent, or the Schedule error when the
 *         worker cannot look for the answer (the request is then
 *         abandoned). done is not called on failure, and the registration
 *         state stays as it was.
 */
__EXTERN oserr_t
SDStorageRegister(
    _In_ SDStorage_t*                adapter,
    _In_ SDStorageRegistrationDoneFn done,
    _In_ void*                       context);

/**
 * @brief Unregister the disk from filed. Works like SDStorageRegister.
 *
 * @param adapter The adapter.
 * @param reason The reason of sys_storage unregister.
 *               SYS_STORAGE_UNREGISTER_REASON_DISK_GONE when the card is gone
 *               or failed, so filed does not flush it.
 *               SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING when the slot
 *               stops with the card still in it.
 * @param done Called once with filed's result. OS_ENOENT means filed did not
 *             know the disk, which leaves it unregistered too.
 * @param context Passed to done.
 * @return As SDStorageRegister.
 */
__EXTERN oserr_t
SDStorageUnregister(
    _In_ SDStorage_t*                       adapter,
    _In_ enum sys_storage_unregister_reason reason,
    _In_ SDStorageRegistrationDoneFn        done,
    _In_ void*                              context);

#endif //!__SD_STORAGE_H__

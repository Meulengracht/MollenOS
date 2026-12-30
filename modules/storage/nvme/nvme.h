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
 * The parts of the NVMe driver and the state they share. The driver follows
 * docs/nvme-driver-design.md. This is stage 6 of it: controller bring-up
 * with the admin queue, interrupts, Identify Controller, one I/O queue pair,
 * the namespace scan with one disk per namespace, reads, writes, flushes,
 * the recovery (command timeouts, Abort and controller reset), and the
 * asynchronous events, with the namespace changes they report.
 *
 * Threading: one module lock (NvmeController_t.Lock) guards every
 * controller, its queues, its command slots and its namespaces. All
 * functions below need it held, except where a function says otherwise. The
 * controller worker job runs the bring-up, which waits on the hardware. It
 * releases the lock while it sleeps or waits for an admin command
 * (worker.c), so the interrupt event can drain the completion queues
 * meanwhile. After the bring-up the worker stays and checks the deadlines
 * of the commands in flight once a second, and resets the controller when
 * it must. The IPC handlers never wait on the hardware: they submit a
 * command and return, and the interrupt event answers the request.
 */

#ifndef __NVME_H__
#define __NVME_H__

#include <ddk/devices/bus.h>
#include <ddk/dma/dma.h>
#include <ddk/interrupts/interrupt.h>
#include <ddk/storage/storage.h>
#include <ds/list.h>
#include <gracht/server.h>
#include <os/usched/cond.h>
#include <os/usched/mutex.h>

#include <sys_storage_service.h>

#include "prp.h"
#include "registers.h"

struct sys_shm_transfer;

// The driver uses 4 KiB memory pages (CC.MPS = 0). Queue memory is aligned
// to this size, as ASQ and ACQ require.
#define NVME_PAGE_SIZE 4096U

// Admin queue depth, the same for the submission and the completion queue.
#define NVME_ADMIN_QUEUE_DEPTH 32U

// How often a wait for a controller status change reads CSTS.
#define NVME_POLL_INTERVAL_US 1000U

// CAP.TO counts in 500 ms units.
#define NVME_TIMEOUT_UNIT_US 500000U

// A normal shutdown waits RTD3E microseconds when the drive reports it, and
// this long otherwise.
#define NVME_SHUTDOWN_DEFAULT_US 10000000U

// The longest wait for an admin command, as Linux uses.
#define NVME_ADMIN_TIMEOUT_US 60000000U

// The deadline of an I/O command. Stage 2 records it in the command slot.
// The timeout scan that acts on it comes in stage 4.
#define NVME_IO_TIMEOUT_US 30000000U

// How often the worker checks the deadlines while commands are in flight.
#define NVME_SCAN_INTERVAL_US 1000000U

// A controller whose reset fails this many times in a row is given up.
#define NVME_RESET_ATTEMPTS 2U

// The one I/O queue pair. Its depth is min(CAP.MQES + 1, 64), and the
// memory is always allocated for 64 entries.
#define NVME_IO_QUEUE_ID            1U
#define NVME_IO_QUEUE_DEPTH_MAXIMUM 64U

// The command ID (CID) of an I/O command: the slot index in bits 5:0 and the
// controller generation in bits 15:6. The generation changes with each
// reset, so a completion from before a reset never matches a command that
// uses the same slot afterwards.
#define NVME_CID_SLOT_BITS          6U
#define NVME_CID_GENERATION_MASK    0x3FFU
#define NVME_CID(slot, generation) \
    ((uint16_t)(((uint32_t)(slot)) | (((uint32_t)(generation) & NVME_CID_GENERATION_MASK) << NVME_CID_SLOT_BITS)))
#define NVME_CID_SLOT(cid)          ((uint32_t)(cid) & ((1U << NVME_CID_SLOT_BITS) - 1U))
#define NVME_CID_GENERATION(cid)    (((uint32_t)(cid) >> NVME_CID_SLOT_BITS) & NVME_CID_GENERATION_MASK)

// Every command slot has its own PRP list of 1 KiB, 128 entries. Four lists
// fit in a page, so no list crosses a page boundary. A piece of 512 KiB that
// starts inside a page touches 129 pages: PRP1 and 128 list entries.
#define NVME_PRP_LIST_SIZE    1024U
#define NVME_PRP_LIST_ENTRIES (NVME_PRP_LIST_SIZE / sizeof(uint64_t))

// The largest piece of a transfer, when MDTS allows it. A piece that the
// device reaches through the original pages (direct) can be 512 KiB. One that
// may go through a bounce buffer is kept at 128 KiB, as bounce memory comes
// from the device pool every driver shares.
#define NVME_DIRECT_LENGTH_MAXIMUM (512U * 1024U)
#define NVME_BOUNCE_LENGTH_MAXIMUM (128U * 1024U)

// Which ring of a queue pair a doorbell belongs to.
enum NvmeRing {
    NvmeRingSubmission,
    NvmeRingCompletion
};

/**
 * @brief One submission and completion queue pair in host memory, with its
 * ring indexes. The submission ring is full when one free slot is left, so
 * a tail equal to the head always means empty. SubmissionHead is the last
 * head the controller reported in a completion entry. ExpectedPhase is the
 * phase bit a new completion entry carries. It starts at 1 and flips each
 * time CompletionHead wraps. The doorbell offsets are bytes into BAR0.
 */
typedef struct NvmeQueue {
    uint16_t          Id;
    uint16_t          Depth;
    NvmeCommand_t*    Submissions;
    NvmeCompletion_t* Completions;
    uint16_t          SubmissionTail;
    uint16_t          SubmissionHead;
    uint16_t          CompletionHead;
    uint16_t          ExpectedPhase;
    size_t            SubmissionDoorbell;
    size_t            CompletionDoorbell;
} NvmeQueue_t;

// Where a controller is in its life. Only the worker, the removal and the
// teardown change it.
enum NvmeControllerState {
    // The worker is bringing the controller up.
    NvmeControllerStarting,
    // Bring-up finished. The controller is enabled and identified, and the
    // worker checks the deadlines of its commands.
    NvmeControllerReady,
    // The worker resets the controller. New requests are answered OS_EBUSY.
    NvmeControllerResetting,
    // Bring-up failed, or two resets in a row failed. The disks are
    // unregistered. The removal releases what is left.
    NvmeControllerFailed,
    // The device is being removed. The worker stops at its next check.
    NvmeControllerRemoving,
    // The controller never reported that it stopped (CSTS.RDY stayed set).
    // Bus mastering is off (DeviceStop), but a device may ignore that, so
    // its queue memory, PRP lists, mappings and client buffers are kept for
    // good. Its disks are unregistered.
    NvmeControllerUnresponsive
};

// How far setup got. Each step includes every step before it, so the
// teardown undoes them from the current step backwards (NvmeControllerDestroy).
enum NvmeSetupStep {
    NvmeSetupNone,
    // DevicePrepare succeeded.
    NvmeSetupPrepared,
    // BAR0 is mapped.
    NvmeSetupRegisters,
    // The DMA context is open.
    NvmeSetupDma,
    // The admin queues and the Identify buffer are allocated.
    NvmeSetupMemory,
    // DeviceStart succeeded, so the controller may use bus mastering.
    NvmeSetupStarted,
    // The interrupt vectors are allocated and enabled.
    NvmeSetupInterrupts,
    // CC.EN was set. The controller may read and write its queue memory
    // until CSTS.RDY = 0 is seen again.
    NvmeSetupEnabled,
    // The I/O completion and submission queues were created. The interrupt
    // event drains the I/O completion queue from here on. The disable
    // deletes both queues (see NvmeControllerDestroy).
    NvmeSetupIoQueues
};

// Where the one admin command of the worker is.
enum NvmeAdminCommandState {
    NvmeAdminCommandIdle,
    // Submitted, the completion has not arrived.
    NvmeAdminCommandWaiting,
    // The completion arrived and is in NvmeAdminCommand_t.Completion.
    NvmeAdminCommandCompleted
};

/**
 * @brief The admin command the worker waits for. The worker sends one admin
 * command at a time, so one record is enough. CommandId is the CID of the
 * command in the queue.
 */
typedef struct NvmeAdminCommand {
    enum NvmeAdminCommandState State;
    uint16_t                   CommandId;
    NvmeCompletion_t           Completion;
} NvmeAdminCommand_t;

/**
 * @brief The Identify Controller fields the driver uses, decoded. The
 * strings have their padding removed and are zero terminated.
 * ShutdownLatencyUs is RTD3E, 0 when the drive does not report it.
 */
typedef struct NvmeIdentity {
    uint16_t VendorId;
    char     Serial[21];
    char     Model[41];
    char     Firmware[9];
    uint8_t  MaximumTransferSize;
    uint8_t  VolatileWriteCache;
    uint8_t  SubmissionEntrySizes;
    uint8_t  CompletionEntrySizes;
    uint16_t OptionalCommands;
    uint32_t NamespaceCount;
    uint32_t ShutdownLatencyUs;
    uint32_t AsyncEventsSupported;
} NvmeIdentity_t;

// Whether a namespace is known to filed.
enum NvmeNamespaceRegistration {
    NvmeNamespaceNotRegistered,
    // sys_storage_register was sent. The unregister must follow before the
    // controller is torn down.
    NvmeNamespaceRegistered,
    // The namespace changed or is gone, and its disk was unregistered. A
    // request still in flight uses it, so it is freed when the last of them
    // is answered (NvmeNamespaceRelease). It is never found or registered
    // again.
    NvmeNamespaceRemoved
};

/**
 * @brief One namespace that the driver serves as a disk. Id is the NSID.
 * Descriptor is what the stat request answers: its DeviceID is unique in the
 * module, its SectorSize is 512 or 4096 and its SectorCount is NSZE.
 */
typedef struct NvmeNamespace {
    element_t                      Header;
    uint32_t                       Id;
    enum NvmeNamespaceRegistration Registration;
    StorageDescriptor_t            Descriptor;
} NvmeNamespace_t;

// What a storage request does. A read and a write move sectors in pieces.
// A flush sends one Flush command without data.
enum NvmeRequestKind {
    NvmeRequestKindRead,
    NvmeRequestKindWrite,
    NvmeRequestKindFlush
};

// Where a storage request is.
enum NvmeRequestState {
    // The request has a command slot and one piece of it is with the
    // controller.
    NvmeRequestActive,
    // The client has its answer. The request only remains because the
    // controller may still use its buffer (NvmeControllerUnresponsive).
    NvmeRequestAnswered
};

/**
 * @brief One ctt_storage request. A transfer (a read or a write) is split
 * into pieces that fit MDTS and the DMA chunk limits, and the pieces run
 * one at a time in the request's command slot. Buffer is the client's
 * attachment from StorageAttachTransfer and BufferOffset its first byte. A
 * flush has no buffer (Buffer.ID is UUID_INVALID) and no sectors. Status is
 * the first error, and SectorsDone counts the sectors of the pieces that
 * completed. Message holds the deferred IPC message, and the request
 * answers it once.
 */
typedef struct NvmeRequest {
    enum NvmeRequestKind  Kind;
    enum NvmeRequestState State;
    NvmeNamespace_t*      Namespace;
    OSHandle_t            Buffer;
    size_t                BufferOffset;
    uint64_t              FirstSector;
    uint32_t              SectorCount;
    uint32_t              SectorsDone;
    oserr_t               Status;
    struct gracht_message Message[];
} NvmeRequest_t;

// Where the DMA mapping of a command slot is. Each stage includes the one
// before it, so the release undoes them backwards (DMAEndTransfer, then
// DMAUnmap).
enum NvmePieceStage {
    NvmePieceNone,
    // DMAMapSHMChunk succeeded and Mapping is set.
    NvmePieceMapped,
    // DMABeginTransfer succeeded. The controller may use the memory.
    NvmePieceTransfer
};

// The command ID of the Asynchronous Event Request. The worker's admin
// command counter never gives it out (admin.c).
#define NVME_ASYNC_EVENT_COMMAND_ID 0xFFFFU

// Where the controller's one Asynchronous Event Request is.
enum NvmeAsyncEventState {
    // Not at the controller: before the first one is sent, after a reset or
    // the teardown dropped it with the queues, or while the worker handles
    // the event it reported.
    NvmeAsyncEventIdle,
    // At the controller. It has no deadline and never gets an Abort.
    NvmeAsyncEventQueued,
    // It completed with an event, and Result holds its DW0. The worker reads
    // the log page, handles the event and sends the request again.
    NvmeAsyncEventReported,
    // It completed with an error status. It is sent again only after a
    // reset, so a controller that keeps failing it does not cause a loop.
    NvmeAsyncEventStopped
};

/**
 * @brief The controller's one Asynchronous Event Request. It is kept next to
 * the worker's admin command (NvmeAdminCommand_t) and uses its own command
 * ID, NVME_ASYNC_EVENT_COMMAND_ID.
 */
typedef struct NvmeAsyncEvent {
    enum NvmeAsyncEventState State;
    uint32_t                 Result;
} NvmeAsyncEvent_t;

// Whether a command in a slot is late. A late command gets one Abort, and
// a new deadline. When that passes too, the controller is reset.
enum NvmeSlotTimeout {
    NvmeSlotInTime,
    NvmeSlotAbortSent
};

// Whether a command slot is in use.
enum NvmeSlotState {
    NvmeSlotFree,
    // The slot serves Request. A piece may be with the controller.
    NvmeSlotBusy,
    // The release of the slot's mapping failed. The slot is never used again,
    // and the teardown tries the release once more.
    NvmeSlotHeld
};

/**
 * @brief One I/O command slot. Its index is the index of its PRP list and
 * the low bits of the command ID of its command (CommandId, see NVME_CID).
 * A slot serves one request from start to end, and its CID is only used
 * again after the completion of the previous command was read.
 * PieceSectors is the size of the piece the controller has, DeadlineUs the
 * time on the monotonic clock (DDKGetTimeUs) when the command is late, and
 * Timeout whether it got an Abort for that.
 */
typedef struct NvmeCommandSlot {
    enum NvmeSlotState   State;
    NvmeRequest_t*       Request;
    enum NvmePieceStage  PieceStage;
    struct DMAMapping*   Mapping;
    uint32_t             PieceSectors;
    uint16_t             CommandId;
    uint64_t             DeadlineUs;
    enum NvmeSlotTimeout Timeout;
} NvmeCommandSlot_t;

/**
 * @brief State the fast interrupt handler reads. Mode is the PCI interrupt
 * mode (INTERRUPT_STRATEGY_MSI or INTERRUPT_STRATEGY_MSIX). With
 * single-message MSI the handler masks the message in INTMS, and the
 * interrupt event unmasks it once the queues are drained.
 */
typedef struct NvmeInterruptResource {
    uint32_t Mode;
} NvmeInterruptResource_t;

/**
 * @brief One NVMe controller. Device is the PCI device from deviced, and its
 * ID is the key in the module's list. ReadyTimeoutUs is CAP.TO and
 * DoorbellStride is (4 << CAP.DSTRD) bytes. IoVector is the interrupt
 * vector of the I/O completion queue. DirectLength and BounceLength are the
 * piece limits of a transfer (struct DMAChunkLimits), set once Identify
 * Controller has given MDTS. SlotCount is one less than the I/O queue depth,
 * so a free slot always has room in the submission queue. Namespaces holds
 * the NvmeNamespace_t of every disk. WorkerCondition wakes the worker: for
 * an admin completion, for the first command in flight, and for the
 * removal. Generation counts the resets and goes into every I/O CID.
 * AsyncEvent is the one Asynchronous Event Request.
 */
typedef struct NvmeController {
    element_t                Header;
    BusDevice_t*             Device;
    struct usched_mtx*       Lock;
    enum NvmeControllerState State;
    enum NvmeSetupStep       Setup;
    uuid_t                   WorkerJob;

    DeviceIo_t               Registers;
    struct DMAContext*       DmaContext;
    uint64_t                 Capabilities;
    uint32_t                 Version;
    uint64_t                 ReadyTimeoutUs;
    uint32_t                 DoorbellStride;

    struct DMABuffer*        AdminSubmissionMemory;
    struct DMABuffer*        AdminCompletionMemory;
    struct DMABuffer*        IdentifyMemory;
    NvmeQueue_t              AdminQueue;
    NvmeAdminCommand_t       AdminCommand;
    uint16_t                 NextCommandId;
    struct usched_cnd        WorkerCondition;
    uint16_t                 Generation;
    NvmeAsyncEvent_t         AsyncEvent;
    NvmeIdentity_t           Identity;

    DeviceInterrupt_t        Interrupt;
    uint32_t                 VectorCount;
    NvmeInterruptResource_t  InterruptResource;
    int                      EventDescriptor;

    struct DMABuffer*        IoSubmissionMemory;
    struct DMABuffer*        IoCompletionMemory;
    struct DMABuffer*        PrpListMemory;
    NvmeQueue_t              IoQueue;
    uint32_t                 IoVector;
    size_t                   DirectLength;
    size_t                   BounceLength;
    uint16_t                 SlotCount;
    NvmeCommandSlot_t        Slots[NVME_IO_QUEUE_DEPTH_MAXIMUM];
    list_t                   Namespaces;
} NvmeController_t;

/////////////////////////////////////////////////////////////////////////////
// queue.c: ring indexes, the phase bit and doorbell offsets. Knows nothing
// about commands or registers, and needs no lock.

/**
 * @brief The offset in BAR0 of a queue's doorbell.
 *
 * @param queueId Queue ID, 0 for the admin queue.
 * @param ring    The submission tail or the completion head doorbell.
 * @param stride  Doorbell stride in bytes, (4 << CAP.DSTRD).
 * @return 0x1000 + (2 * queueId + ring) * stride.
 */
__EXTERN size_t
NvmeQueueDoorbellOffset(
    _In_ uint16_t      queueId,
    _In_ enum NvmeRing ring,
    _In_ uint32_t      stride);

/**
 * @brief Set a queue pair up as empty, over memory the caller allocated.
 *
 * @param queue       Queue to set up.
 * @param queueId     Queue ID, 0 for the admin queue.
 * @param depth       Entries in each ring, at least 2.
 * @param stride      Doorbell stride in bytes.
 * @param submissions Zeroed memory for depth submission entries.
 * @param completions Zeroed memory for depth completion entries.
 */
__EXTERN void
NvmeQueueInitialize(
    _Out_ NvmeQueue_t*      queue,
    _In_  uint16_t          queueId,
    _In_  uint16_t          depth,
    _In_  uint32_t          stride,
    _In_  NvmeCommand_t*    submissions,
    _In_  NvmeCompletion_t* completions);

/**
 * @brief The number of commands that can still be submitted before the
 * submission ring is full.
 */
__EXTERN uint16_t
NvmeQueueFreeSlots(
    _In_ const NvmeQueue_t* queue);

/**
 * @brief Copy a command into the submission ring at the tail and advance
 * the tail. A write barrier follows the copy, so the caller can write the
 * new tail (queue->SubmissionTail) to the submission doorbell at once.
 *
 * @param queue   The queue.
 * @param command The command to copy.
 * @return OS_EOK, or OS_EBUSY when the ring is full. Nothing changes then.
 */
__EXTERN oserr_t
NvmeQueueSubmit(
    _InOut_ NvmeQueue_t*         queue,
    _In_    const NvmeCommand_t* command);

/**
 * @brief Take the next completion entry, when the controller has written
 * one. The phase bit tells a new entry from an old one. On success the
 * completion head advances (the expected phase flips when it wraps) and
 * SubmissionHead takes the value the entry reports. The caller writes the
 * new completion head (queue->CompletionHead) to the completion doorbell
 * after it has taken every entry.
 *
 * @param queue          The queue.
 * @param completionOut  Receives a copy of the entry.
 * @return OS_EOK when an entry was taken, OS_ENOENT when there is none. An
 *         entry that reports a submission head outside the ring is taken,
 *         but the head is not used, and OS_EPROTOCOL is returned.
 */
__EXTERN oserr_t
NvmeQueueTakeCompletion(
    _InOut_ NvmeQueue_t*      queue,
    _Out_   NvmeCompletion_t* completionOut);

/////////////////////////////////////////////////////////////////////////////
// controller.c: registers, enable, disable, shutdown and teardown.

/**
 * @brief DevicePrepare, then map BAR0. Step 1 of the bring-up.
 *
 * @return OS_EOK, OS_ENOTSUPPORTED for a BAR0 that is not a memory window
 *         with room for the registers and the admin doorbells at the
 *         smallest stride, or the error from deviced or the mapping.
 */
__EXTERN oserr_t
NvmeControllerMapRegisters(
    _In_ NvmeController_t* controller);

/**
 * @brief Read CAP and VS, log them, and check that the driver can run the
 * controller. Fills Capabilities, Version, ReadyTimeoutUs and
 * DoorbellStride.
 *
 * @return OS_EOK, or OS_ENOTSUPPORTED when MPSMIN is above 4 KiB, CAP.CSS
 *         does not list the NVM command set, or the admin doorbells at the
 *         controller's stride lie outside BAR0.
 */
__EXTERN oserr_t
NvmeControllerReadCapabilities(
    _In_ NvmeController_t* controller);

/**
 * @brief Stop the controller: clear CC.EN and wait for CSTS.RDY = 0, for at
 * most CAP.TO. A controller that firmware left enabled is stopped the same
 * way. Releases the module lock while it waits.
 *
 * @return OS_EOK once CSTS.RDY = 0 was seen, or OS_ETIMEOUT.
 */
__EXTERN oserr_t
NvmeControllerDisable(
    _In_ NvmeController_t* controller);

/**
 * @brief Open the DMA context, allocate the admin queues, the Identify
 * buffer, the I/O queues and the PRP lists, and program AQA, ASQ and ACQ.
 * The controller must be disabled. The I/O queues are only created on the
 * controller later (NvmeAdminCreateIoQueues).
 *
 * @return OS_EOK, or the error from the DMA calls.
 */
__EXTERN oserr_t
NvmeControllerSetupAdminQueue(
    _In_ NvmeController_t* controller);

/**
 * @brief DeviceStart, which turns bus mastering on.
 */
__EXTERN oserr_t
NvmeControllerStart(
    _In_ NvmeController_t* controller);

/**
 * @brief Program CC for the NVM command set, 4 KiB pages and 64 and 16-byte
 * entries, set CC.EN and wait for CSTS.RDY = 1, for at most CAP.TO.
 * Releases the module lock while it waits.
 *
 * @return OS_EOK, OS_EDEVFAULT when CSTS.CFS shows a fatal controller
 *         error, or OS_ETIMEOUT.
 */
__EXTERN oserr_t
NvmeControllerEnable(
    _In_ NvmeController_t* controller);

/**
 * @brief Zero the admin and I/O queues, set their ring indexes and phase
 * back to the start, and program AQA, ASQ and ACQ again. Used by the reset,
 * which keeps the memory. The controller must be disabled.
 *
 * @return OS_EOK, or the error of a register write.
 */
__EXTERN oserr_t
NvmeControllerResetQueues(
    _In_ NvmeController_t* controller);

/**
 * @brief Read CSTS.
 */
__EXTERN uint32_t
NvmeControllerReadStatus(
    _In_ NvmeController_t* controller);

/**
 * @brief Give up a controller that did not reach CSTS.RDY = 0 within
 * CAP.TO (Decision 5 in docs/nvme-driver-design.md): turn bus mastering off
 * with DeviceStop, answer each request still at the controller with
 * OS_EDEVFAULT, unregister the disks, and set NvmeControllerUnresponsive.
 * Every queue, PRP list, mapping and client buffer is kept for good.
 */
__EXTERN void
NvmeControllerStopUnresponsive(
    _In_ NvmeController_t* controller);

/**
 * @brief Normal shutdown: set CC.SHN to 01b and wait for CSTS.SHST = 10b,
 * for at most RTD3E or 10 seconds when the drive does not report RTD3E. The
 * drive writes its cache to the media during the shutdown. A controller
 * that is not ready, or reports a fatal error, is left as it is. Releases
 * the module lock while it waits.
 *
 * @return OS_EOK when the shutdown completed or was not needed, or
 *         OS_ETIMEOUT.
 */
__EXTERN oserr_t
NvmeControllerShutdown(
    _In_ NvmeController_t* controller);

/**
 * @brief Undo the bring-up from the step it reached. An enabled controller
 * gets a normal shutdown and is disabled, and its memory is only released
 * after CSTS.RDY = 0 was seen. When that never happens, the controller is
 * given up (NvmeControllerStopUnresponsive): bus mastering is turned off,
 * the requests still in flight are answered, and nothing more is released.
 * The call can be repeated after another failure, and continues where it
 * stopped.
 * Releases the module lock while it waits.
 *
 * @return OS_EOK when everything was released, OS_ETIMEOUT for an
 *         unresponsive controller, or the error of the step that failed.
 */
__EXTERN oserr_t
NvmeControllerDestroy(
    _In_ NvmeController_t* controller);

/////////////////////////////////////////////////////////////////////////////
// admin.c: admin commands.

/**
 * @brief Identify Controller into the Identify buffer, decode the fields
 * into controller->Identity and log them. Step 7 of the bring-up.
 *
 * @return OS_EOK, OS_ENOTSUPPORTED when SQES or CQES does not allow 64 and
 *         16-byte entries, OS_EDEVFAULT for a failed command, or the error
 *         of the wait (worker.c).
 */
__EXTERN oserr_t
NvmeAdminIdentifyController(
    _In_ NvmeController_t* controller);

/**
 * @brief Identify into the Identify buffer (controller->IdentifyMemory),
 * with the given CNS and NSID. The caller reads the data from the buffer.
 *
 * @return OS_EOK, OS_EDEVFAULT for a failed command, or the error of the
 *         wait (worker.c).
 */
__EXTERN oserr_t
NvmeAdminIdentify(
    _In_ NvmeController_t* controller,
    _In_ uint32_t          cns,
    _In_ uint32_t          namespaceId);

/**
 * @brief Set Features, Number of Queues: ask for one I/O submission and one
 * I/O completion queue and log the counts the controller grants. The driver
 * uses one pair, whatever more it is granted.
 *
 * @return OS_EOK, OS_EDEVFAULT for a failed command, or the error of the
 *         wait (worker.c).
 */
__EXTERN oserr_t
NvmeAdminSetQueueCount(
    _In_ NvmeController_t* controller);

/**
 * @brief Create the I/O completion queue on controller->IoVector, then the
 * I/O submission queue that posts to it, over the memory the admin queue
 * step allocated. Sets controller->Setup to NvmeSetupIoQueues.
 *
 * @return OS_EOK, OS_EDEVFAULT for a failed command, or the error of the
 *         wait (worker.c).
 */
__EXTERN oserr_t
NvmeAdminCreateIoQueues(
    _In_ NvmeController_t* controller);

// What an Abort did, from bit 0 of its completion DW0.
enum NvmeAbortOutcome {
    NvmeAbortDone,
    NvmeAbortNotDone
};

/**
 * @brief Abort the I/O command with the given CID (admin opcode 08h) and wait
 * for the Abort to complete, for at most 60 seconds. The command itself
 * still completes on its own, aborted or not.
 *
 * @param outcomeOut Receives whether the controller aborted the command.
 * @return OS_EOK, OS_EDEVFAULT for a failed Abort, or the error of the wait
 *         (OS_ETIMEOUT, or OS_ECANCELLED for a removal).
 */
__EXTERN oserr_t
NvmeAdminAbort(
    _In_  NvmeController_t*      controller,
    _In_  uint16_t               commandId,
    _Out_ enum NvmeAbortOutcome* outcomeOut);

/**
 * @brief Turn the asynchronous events on: Set Features, Asynchronous Event
 * Configuration (FID 0Bh) with the Namespace Attribute Notices when Identify
 * Controller OAES lists them, then send the Asynchronous Event Request. A
 * controller that refuses the configuration still gets the request, for
 * its error and health events. The last step of the bring-up and of the
 * reset.
 *
 * @return OS_EOK, or the error of the wait (worker.c) or of the doorbell.
 */
__EXTERN oserr_t
NvmeAdminStartEvents(
    _In_ NvmeController_t* controller);

/**
 * @brief Send the Asynchronous Event Request (admin 0Ch) with its own
 * command ID. It is not waited for: it completes when the controller has an
 * event to report.
 *
 * @return OS_EOK, or the error of the queue or the doorbell.
 */
__EXTERN oserr_t
NvmeAdminRequestEvent(
    _In_ NvmeController_t* controller);

/**
 * @brief Read a log page into the Identify buffer with Get Log Page (admin
 * 02h), with RAE clear, so the controller reports events of its type again.
 *
 * @param logId       The log page ID.
 * @param namespaceId The NSID field, FFFFFFFFh for a controller-wide page.
 * @param bytes       The number of bytes to read, a multiple of 4 and at
 *                    most 4096.
 * @return OS_EOK, OS_EDEVFAULT for a failed command, or the error of the
 *         wait (worker.c).
 */
__EXTERN oserr_t
NvmeAdminReadLog(
    _In_ NvmeController_t* controller,
    _In_ uint32_t          logId,
    _In_ uint32_t          namespaceId,
    _In_ uint32_t          bytes);

/**
 * @brief Take every new entry of the admin completion queue, hand the one
 * the worker waits for to it, and write the new head to the doorbell.
 * Called from the interrupt event.
 */
__EXTERN void
NvmeAdminHandleCompletions(
    _In_ NvmeController_t* controller);

/////////////////////////////////////////////////////////////////////////////
// namespace.c: the namespace scan and the disks.

/**
 * @brief Check whether the driver can serve a namespace as a disk, from its
 * Identify Namespace data: the size (NSZE) is not 0, the LBA format in use
 * exists and has no metadata (MS = 0), end-to-end protection is off
 * (DPS = 0), and the sector size is 512 or 4096 bytes. Needs no lock. A
 * write protected namespace (NSATTR bit 0) is supported, as a read-only
 * disk.
 *
 * @param data          Identify Namespace data.
 * @param sectorSizeOut Receives the sector size when the namespace is
 *                      supported.
 * @return NULL when the namespace is supported, or the reason it is not, as
 *         text for the log.
 */
__EXTERN const char*
NvmeNamespaceCheckFormat(
    _In_  const NvmeIdentifyNamespace_t* data,
    _Out_ uint32_t*                      sectorSizeOut);

/**
 * @brief Read the active namespace list and Identify Namespace for each
 * entry. A supported namespace gets a disk descriptor and a module-wide
 * device ID, and is added to controller->Namespaces. Every other one is
 * logged with the reason and skipped. The last step of the bring-up.
 *
 * After a reset the controller already has namespaces. One that is still
 * there with the same NSID, size, sector size and write protection keeps
 * its disk and device ID. Every other old one is unregistered and freed, and
 * a namespace that is new or changed gets a new disk.
 *
 * @return OS_EOK, also when no namespace is supported, OS_EOOM, or the
 *         error of a failed admin command. The old namespaces are kept
 *         as they were on a failure.
 */
__EXTERN oserr_t
NvmeNamespaceScan(
    _In_ NvmeController_t* controller);

/**
 * @brief Register every namespace of the controller that is not registered
 * yet with filed (sys_storage_register), without waiting for the answer. A
 * failed send is
 * logged and the namespace stays unregistered. A disk that could not be
 * registered is no reason to stop the controller.
 */
__EXTERN void
NvmeNamespaceRegisterAll(
    _In_ NvmeController_t* controller);

/**
 * @brief Unregister every registered namespace from filed. Called by the
 * removal before the controller is torn down, and when the controller is
 * given up.
 *
 * @param reason SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING for the removal
 *               of a working controller, whose disks filed may still flush.
 *               SYS_STORAGE_UNREGISTER_REASON_DISK_GONE for a controller that
 *               failed or stopped answering.
 */
__EXTERN void
NvmeNamespaceUnregisterAll(
    _In_ NvmeController_t*                  controller,
    _In_ enum sys_storage_unregister_reason reason);

/**
 * @brief Free every namespace of the controller. They must be unregistered.
 */
__EXTERN void
NvmeNamespaceFreeAll(
    _In_ NvmeController_t* controller);

/**
 * @brief Find a namespace of the controller by its device ID.
 *
 * @return The namespace, or NULL.
 */
__EXTERN NvmeNamespace_t*
NvmeNamespaceFind(
    _In_ NvmeController_t* controller,
    _In_ uuid_t            deviceId);

/////////////////////////////////////////////////////////////////////////////
// request.c: storage requests, command slots and I/O completions.

/**
 * @brief Free a namespace that is NvmeNamespaceRemoved once no request uses
 * it any more. A namespace in any other state is left alone.
 */
__EXTERN void
NvmeNamespaceRelease(
    _In_ NvmeController_t* controller,
    _In_ NvmeNamespace_t*  ns);

/**
 * @brief Whether a request in a command slot still uses the namespace.
 */
__EXTERN bool
NvmeRequestUsesNamespace(
    _In_ NvmeController_t* controller,
    _In_ NvmeNamespace_t*  ns);

/**
 * @brief The number of I/O command slots with a command at the controller.
 */
__EXTERN uint16_t
NvmeRequestCommandsInFlight(
    _In_ NvmeController_t* controller);

/**
 * @brief Map an NVMe completion status to an error. Needs no lock.
 *
 * @param status The status field of a completion entry (with the phase bit).
 * @return OS_EOK for success, or the error from the table in "Errors,
 *         timeouts and recovery" in docs/nvme-driver-design.md.
 */
__EXTERN oserr_t
NvmeRequestStatusToError(
    _In_ uint16_t status);

/**
 * @brief Set the piece limits of transfers (DirectLength and BounceLength)
 * from MDTS. Called once Identify Controller has run. The sector size of
 * the namespace is the block length of each request.
 */
__EXTERN void
NvmeRequestSetLimits(
    _In_ NvmeController_t* controller);

/**
 * @brief Start a ctt_storage transfer on a namespace. A read or a write is
 * split into pieces, and the first piece is submitted here. A write to a
 * write protected namespace is refused with OS_EPERMISSIONS.
 *
 * @param message   The IPC message. On OS_EOK it was deferred, and the
 *                  request answers it once it ends. Otherwise the caller
 *                  answers it with the returned error and 0 sectors.
 * @param write     True for a write.
 * @param buffer    The client's buffer description.
 * @return OS_EOK when the request runs, OS_EBUSY when no command slot or
 *         device pool memory is free right now or the controller is being
 *         reset, or the error of the checks
 *         and of the first piece.
 */
__EXTERN oserr_t
NvmeRequestTransfer(
    _In_ NvmeController_t*              controller,
    _In_ NvmeNamespace_t*               ns,
    _In_ struct gracht_message*         message,
    _In_ bool                           write,
    _In_ uint64_t                       firstSector,
    _In_ size_t                         sectorCount,
    _In_ const struct sys_shm_transfer* buffer);

/**
 * @brief Start a ctt_storage flush of a namespace. Without a volatile write
 * cache (Identify Controller VWC bit 0 clear) the message is answered
 * OS_EOK at once. Otherwise one Flush command is submitted in a command
 * slot, and the message is deferred and answered when the command
 * completes.
 *
 * @param message The IPC message.
 * @return OS_EOK: the request is answered (no volatile write cache) or
 *         deferred (answered when its Flush completes). Any other result:
 *         nothing was answered, and the caller answers the message with
 *         that result. OS_EBUSY when no command slot or submission queue
 *         entry is free or the controller is being reset, or OS_EOOM.
 */
__EXTERN oserr_t
NvmeRequestFlush(
    _In_ NvmeController_t*      controller,
    _In_ NvmeNamespace_t*       ns,
    _In_ struct gracht_message* message);

/**
 * @brief Take every new entry of the I/O completion queue, finish the piece
 * of each, start the next piece or answer the request, and write the new
 * head to the doorbell. Called from the interrupt event.
 */
__EXTERN void
NvmeRequestHandleCompletions(
    _In_ NvmeController_t* controller);

/**
 * @brief End every request that still has a command slot, once the
 * controller has stopped (CSTS.RDY = 0): each mapping is ended with no
 * bytes and released, and each request is answered with result and the
 * sectors it completed. A slot whose release fails is held.
 *
 * @return OS_EOK, or the error of the first release that failed. The
 *         queue memory must then be kept.
 */
__EXTERN oserr_t
NvmeRequestEndAll(
    _In_ NvmeController_t* controller,
    _In_ oserr_t           result);

/**
 * @brief Answer every active request (transfers and flushes) with
 * OS_EDEVFAULT while the controller may still use its buffers (NvmeControllerUnresponsive). The mappings and
 * attachments are kept, so the memory is never given back.
 */
__EXTERN void
NvmeRequestFailKept(
    _In_ NvmeController_t* controller);

/////////////////////////////////////////////////////////////////////////////
// interrupt.c: vectors, the fast handler and the interrupt event.

/**
 * @brief Create the interrupt event, allocate one or two vectors with MSI-X
 * (single-message MSI as the fallback) and enable them. Vector 0 serves the
 * admin queue. Step 5 of the bring-up.
 *
 * @return OS_EOK, or the error from the event or the interrupt calls. What
 *         was set up is released again on failure.
 */
__EXTERN oserr_t
NvmeInterruptSetup(
    _In_ NvmeController_t* controller);

/**
 * @brief Release the vectors and close the interrupt event. The controller
 * must be disabled first.
 *
 * @return OS_EOK, or the error from the interrupt calls. The event stays
 *         open then, as a running handler may still signal it.
 */
__EXTERN oserr_t
NvmeInterruptDestroy(
    _In_ NvmeController_t* controller);

/**
 * @brief With single-message MSI, unmask the message the fast handler
 * masked. Called from the interrupt event after the queues are drained.
 */
__EXTERN void
NvmeInterruptUnmask(
    _In_ NvmeController_t* controller);

/////////////////////////////////////////////////////////////////////////////
// worker.c: the controller worker job, and the waits that release the lock.

/**
 * @brief Queue the worker job that brings the controller up.
 *
 * @return OS_EOK, or OS_EOOM when the job could not be queued.
 */
__EXTERN oserr_t
NvmeWorkerStart(
    _In_ NvmeController_t* controller);

/**
 * @brief Bring the controller up: steps 1 to 7 of "Controller bring-up" in
 * docs/nvme-driver-design.md, the I/O queue pair and the namespace scan,
 * then register the disks. A failed step is logged with its name and
 * status, and the controller is torn down again. The worker job calls this,
 * with the module lock held.
 *
 * @return OS_EOK when the controller is ready, OS_ECANCELLED when the
 *         device is being removed, or the error of the failed step.
 */
__EXTERN oserr_t
NvmeWorkerBringUp(
    _In_ NvmeController_t* controller);

/**
 * @brief Run the worker after the bring-up, until the controller is being
 * removed, failed or unresponsive. With commands in flight it wakes once a
 * second, checks CSTS.CFS and the deadlines, sends Abort for a late
 * command, and resets the controller when an Abort or a reset is needed.
 * With nothing in flight it waits without a timer, until a command is
 * submitted or the removal wakes it. Called with the module lock held.
 */
__EXTERN void
NvmeWorkerRun(
    _In_ NvmeController_t* controller);

/**
 * @brief Reset the controller: disable it, end every command in flight with
 * OS_EDEVFAULT, bump the generation, and bring it up again from the admin
 * queues, keeping the memory, the vectors and the disks that did not
 * change. A failed reset is tried once more. After NVME_RESET_ATTEMPTS
 * failures the disks are unregistered and the controller is
 * NvmeControllerFailed. Releases the module lock while it waits.
 *
 * @return OS_EOK when the controller is ready again, OS_ECANCELLED for a
 *         removal, or the error of the last attempt.
 */
__EXTERN oserr_t
NvmeWorkerReset(
    _In_ NvmeController_t* controller);

/**
 * @brief Mark the controller as being removed, wake the worker and wait for
 * its job to end. Returns with the module lock held again.
 *
 * @return OS_EOK when no worker runs any more, or OS_EUNKNOWN when the wait
 *         for the job failed. The worker may then still use the controller,
 *         so it must not be torn down.
 */
__EXTERN oserr_t
NvmeWorkerStop(
    _In_ NvmeController_t* controller);

/**
 * @brief Wait for the admin command in controller->AdminCommand to
 * complete, with the module lock released while waiting.
 *
 * @param timeoutUs Longest wait.
 * @return OS_EOK when the completion arrived, OS_ETIMEOUT, or
 *         OS_ECANCELLED when the device is being removed.
 */
__EXTERN oserr_t
NvmeWorkerWaitAdmin(
    _In_ NvmeController_t* controller,
    _In_ uint64_t          timeoutUs);

#endif //!__NVME_H__

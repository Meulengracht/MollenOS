/**
 * MollenOS
 *
 * Copyright 2017, Philip Meulengracht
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
 *
 * Advanced Host Controller Interface Driver
 * TODO:
 *    - Port Multiplier Support
 *    - Power Management
 */

#ifndef _AHCI_MANAGER_H_
#define _AHCI_MANAGER_H_

#include "ahci.h"
#include <ds/list.h>
#include <commands.h>
#include <gracht/link/vali.h>
#include <os/osdefs.h>
#include <threads.h>

#include <sys_storage_service.h>

typedef enum {
    TransactionCreated,
    TransactionQueued,
    TransactionInProgress,
    TransactionCompleting,
    TransactionCleanup
} TransactionState_t;

typedef enum {
    TransactionRegisterFISH2D
} TransactionType_t;

// What a transaction was created for. This decides where its result goes
// when it finishes.
typedef enum {
    // A command the driver sends on its own, for example IDENTIFY DEVICE.
    // The result goes to AhciManagerHandleControlResponse.
    TransactionKindControl,
    // A ctt_storage transfer, answered with ctt_storage_transfer_response.
    TransactionKindTransfer,
    // A ctt_storage flush, answered with ctt_storage_flush_response.
    TransactionKindFlush
} TransactionKind_t;

typedef enum {
    DeviceATA,
    DeviceATAPI,
    DevicePM,  // Port Multiplier
    DeviceSEMB // Enclosure Management Bridge
} DeviceType_t;

// The volatile write cache of a device, and the command that writes it to
// the media. Read from IDENTIFY DEVICE (see HandleIdentifyCommand).
typedef enum {
    // No write cache is turned on, or IDENTIFY DEVICE does not say. A write
    // is on the media when the device completes it, so a flush needs no
    // command.
    AhciWriteCacheNone,
    // The cache is on. FLUSH CACHE (0xE7) writes it to the media.
    AhciWriteCacheFlush,
    // The cache is on, and the device uses 48-bit addressing and supports
    // FLUSH CACHE EXT (0xEA), which is used instead.
    AhciWriteCacheFlushExt
} AhciWriteCache_t;

typedef struct AhciDevice {
    element_t           header;
    StorageDescriptor_t Descriptor;

    AhciController_t* Controller;
    AhciPort_t*       Port;
    int               Index;

    DeviceType_t      Type;
    int               HasDMAEngine;
    size_t            SectorSize;
    uint64_t          SectorCount;
    
    int               AddressingMode;    // (0) CHS, (1) LBA28, (2) LBA48
    AhciWriteCache_t  WriteCache;
    struct {
        uint16_t CylinderCount;
        uint8_t  TracksPerCylinder;
        uint8_t  SectorsPerTrack;
    } CHS;
} AhciDevice_t;

#define AHCI_DEVICE_MODE_CHS    0
#define AHCI_DEVICE_MODE_LBA28  1
#define AHCI_DEVICE_MODE_LBA48  2

typedef struct AhciTransactionDma {
    struct DMAMapping*       Mapping;
    const struct DMASegment* Segments;
    uint32_t                 SegmentCount;
    size_t                   Length;
    size_t                   Completed;
    bool                     DeviceOwned;
} AhciTransactionDma_t;

typedef struct AhciTransation {
    element_t            Header;
    uuid_t               Id;
    TransactionKind_t    Kind;
    TransactionState_t   State;
    TransactionType_t    Type;
    AtaCommand_t         Command;
    int                  Direction;
    AHCIFis_t            Response;
    AhciTransactionDma_t Dma;
    element_t            CleanupHeader;
    bool                 CleanupQueued;
    bool                 Notified;
    oserr_t              Result;
    size_t               CommandBytes;

    struct {
        DeviceType_t Type;
        size_t       SectorSize;
        int          AddressingMode;
        unsigned int PortMultiplier;
    } Target;

    uint64_t              Sector;
    size_t                SectorsTransferred;
    int                   SectorAlignment;
    size_t                BytesLeft;
    
    int                   SgIndex;
    size_t                SgOffset;
    
    struct gracht_message DeferredMessage[];
} AhciTransaction_t;

#define AHCI_XACTION_IN     0
#define AHCI_XACTION_OUT    1

/**
 * Ahci Manager Interface
 * Initialization and destruction of the ahci manager. Tracks both devices and
 * transactions
 */
__EXTERN oserr_t AhciManagerInitialize(void);
__EXTERN void AhciManagerDestroy(void);
__EXTERN size_t     AhciManagerGetFrameSize(void);
__EXTERN oserr_t AhciManagerRegisterDevice(AhciController_t*, AhciPort_t*, uint32_t);
/**
 * @brief Unregisters the disk on the port from filed and forgets it. A port
 * without a disk is left alone.
 *
 * @param reason SYS_STORAGE_UNREGISTER_REASON_DISK_GONE when the device left
 *               the port, SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING when
 *               the controller is torn down with the device still attached.
 */
__EXTERN void       AhciManagerUnregisterDevice(AhciController_t*, AhciPort_t*,
                                                enum sys_storage_unregister_reason reason);
__EXTERN void       AhciManagerHandleControlResponse(AhciPort_t*, AhciTransaction_t*);

/**
 * AhciManagerGetDevice
 * * Convert a system device identifier to a AhciDevice_t structure.
 */
__EXTERN AhciDevice_t*
AhciManagerGetDevice(
        _In_ uuid_t deviceId);

/**
 * AhciTransactionControlCreate
 * @param ahciDevice  [In] The device that should handle the transaction.
 * @param ataCommand [In] The transaction that should get queued up.
 */
__EXTERN oserr_t
AhciTransactionControlCreate(
    _In_ AhciDevice_t* ahciDevice,
    _In_ AtaCommand_t  ataCommand,
    _In_ size_t        length,
    _In_ int           direction);

/**
 * @brief Queue a cache flush command for a ctt_storage flush request.
 *
 * Sends FLUSH CACHE EXT for AhciWriteCacheFlushExt and FLUSH CACHE otherwise.
 * The command has no data phase. On success the request is answered with
 * ctt_storage_flush_response when the command completes, or with
 * OS_ECANCELLED when the controller stops first.
 *
 * @param device Device whose write cache is on (not AhciWriteCacheNone).
 * @param message The IPC message of the request. Deferred on success.
 * @return OS_EOK when the command was queued. OS_EBUSY while the controller
 *         stops or no command slot is free, OS_EOOM, or a dispatch error.
 *         The caller answers the request on failure.
 */
__EXTERN oserr_t
AhciTransactionFlushCreate(
    _In_ AhciDevice_t*          device,
    _In_ struct gracht_message* message);

/**
 * @brief Cancel all requests after the port engines have stopped.
 *
 * @param controller Stopping controller.
 * @param port Port whose CR and FR bits are clear.
 * @return OS_EOK or DMA cleanup error. Failed requests stay in the port list.
 */
__EXTERN oserr_t
AhciTransactionsCancel(
    _In_ AhciController_t* controller,
    _In_ AhciPort_t*       port);

/**
 * @brief Retry each failed completion or cleanup once.
 *
 * @param controller Controller protected against teardown by Cleaning.
 * @param port Port with queued cleanup work.
 */
__EXTERN void
AhciTransactionsRetry(
    _In_ AhciController_t* controller,
    _In_ AhciPort_t*       port);

/**
 * Handles response of a transfer
 * @param controller
 * @param port
 * @param transaction
 * @param bytesTransferred
 */
__EXTERN void
AhciTransactionHandleResponse(
        _In_ AhciController_t*  controller,
        _In_ AhciPort_t*        port,
        _In_ AhciTransaction_t* transaction,
        _In_ size_t             bytesTransferred);

static inline void __SetTransferKey(
        _In_ AhciTransaction_t* transaction,
        _In_ int                key)
{
    transaction->Header.key = (void*)(uintptr_t)key;
}

static inline int __GetTransferKey(
        _In_ AhciTransaction_t* transaction)
{
    return (int)(uintptr_t)transaction->Header.key;
}

#endif //!_AHCI_MANAGER_H_

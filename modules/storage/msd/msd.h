/**
 * Copyright 2023, Philip Meulengracht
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
 * Mass Storage Device Driver (Generic)
 */

#ifndef _USB_MSD_H_
#define _USB_MSD_H_

#include <os/osdefs.h>
#include <os/types/device.h>
#include "../scsi/scsi.h"
#include <ds/list.h>

#include <ddk/devices/device.h>
#include <ddk/devices/usb.h>
#include <usb/usb.h>
#include <ddk/storage/storage.h>
#include <os/usched/mutex.h>

#include <sys_storage_service.h>
#include <stdbool.h>

/* USB mass storage subclass codes. */
#define MSD_SUBCLASS_RBC			    0x01    // Reduced Block Command Set
#define MSD_SUBCLASS_ATAPI			    0x02
#define MSD_SUBCLASS_FLOPPY			    0x04
#define MSD_SUBCLASS_SCSI			    0x06
#define MSD_SUBCLASS_LSD_FS			    0x07	// This means we have to negotiate access before using SCSI
#define MSD_SUBCLASS_IEEE_1667		    0x08

/* USB mass storage transport protocols. */
#define MSD_PROTOCOL_CBI			    0x00	// Control/Bulk/Interrupt Transport (With Command Completion Interrupt)
#define MSD_PROTOCOL_CB		            0x01	// Control/Bulk/Interrupt Transport (With NO Command Completion Interrupt)
#define MSD_PROTOCOL_BULK_ONLY		    0x50	// Bulk Only Transfers
#define MSD_PROTOCOL_UAS			    0x62	// UAS

/* USB mass storage bRequest values. */
#define MSD_REQUEST_ADSC			    0x00    // Accept Device-Specific Command
#define MSD_REQUEST_GET_REQUESTS	    0xFC
#define MSD_REQUEST_PUT_REQUESTS	    0xFD
#define MSD_REQUEST_GET_MAX_LUN		    0xFE
#define MSD_REQUEST_RESET			    0xFF    // Bulk Only MSD

#define MSD_TAG_SIGNATURE		        0xB00B1E00

PACKED_TYPESTRUCT(MsdCommandBlock, {
	uint32_t Signature; //Must Contain 0x43425355 (little-endian)
	uint32_t Tag;
	uint32_t DataLength;
	uint8_t  Flags;
	uint8_t  Lun; // Bits 0-3
	uint8_t  Length; // Length of this structure, bits 0-4
	uint8_t  CommandBytes[16];
});

/* Command block signature. */
#define MSD_CBW_SIGNATURE		        0x43425355

/* Logical unit number in the low four bits. */
#define MSD_CBW_LUN(Lun)		        (Lun & 0xF)

/* Command length in the low five bits. */
#define MSD_CBW_LEN(Length)		        (Length & 0x1F)

/* Command data direction. */
#define MSD_CBW_OUT				        0x0
#define MSD_CBW_IN				        0x80

PACKED_TYPESTRUCT(MsdCommandBlockUFI, {
	uint8_t CommandBytes[12];
});

PACKED_TYPESTRUCT(MsdCommandStatus, {
	uint32_t Signature; // Must Contain 0x53425355 (little-endian)
	uint32_t Tag;
	uint32_t DataResidue; // The difference in data transfered
	uint8_t  Status;
});

/* Command status signature. */
#define MSD_CSW_OK_SIGNATURE	        0x53425355

/* Command completion status. */
#define MSD_CSW_OK				        0x0
#define MSD_CSW_FAIL			        0x1
#define MSD_CSW_PHASE_ERROR		        0x2

typedef enum MsdDeviceType {
    TypeUnknown,
    TypeFloppy,
	TypeDiskDrive,
	TypeHardDrive,
    TypeCount
} MsdDeviceType_t;

typedef enum MsdProtocolType {
    ProtocolUnknown,
    ProtocolCB,
	ProtocolCBI,
	ProtocolBulk,
    ProtocolCount
} MsdProtocolType_t;

// Whether flushes reach the disk as SYNCHRONIZE CACHE. Only used with the
// bulk-only transport.
typedef enum MsdSyncCache {
    // Each flush sends SYNCHRONIZE CACHE (10).
    MsdSyncCacheSend,
    // The disk rejected SYNCHRONIZE CACHE with ILLEGAL REQUEST. It offers no
    // way to flush, so later flushes are answered OS_EOK without a command.
    MsdSyncCacheRejected
} MsdSyncCache_t;

/**
 * @brief The life of a disk in the driver. It is guarded by the lock in main.c,
 * which also guards MsdRegistration, RemoveReason and Users of the disk.
 */
enum MsdDeviceState {
    // The disk is being set up. The job that does it also tears the disk down when
    // a removal comes in meanwhile.
    MSD_DEVICE_STARTING,
    // The disk takes requests.
    MSD_DEVICE_READY,
    // The disk did not come back after a transfer without an answer (MsdDeviceGiveUp).
    // It gets no command any more and stays until it is removed.
    MSD_DEVICE_FAILED,
    // The disk is being removed. No request finds it any more.
    MSD_DEVICE_LEAVING
};

/**
 * @brief Whether filed may know the disk.
 */
enum MsdRegistration {
    MSD_NOT_REGISTERED,
    // The register request is on its way or not sent yet.
    MSD_REGISTERING,
    // filed lists the disk. This also stands for a request that got no answer in
    // time, as filed may still list the disk later.
    MSD_REGISTERED
};

/**
 * @brief What the transfers of the current command left behind. A transfer that ran into
 * its time limit leaves the disk in the middle of the command.
 */
enum MsdTransport {
    MSD_TRANSPORT_WORKS,
    // The transfer was cancelled, and the controller gave its buffer back. The disk needs
    // a recovery before its next command.
    MSD_TRANSPORT_TIMED_OUT,
    // The controller did not confirm the cancel and may still use the buffer.
    MSD_TRANSPORT_STUCK
};

// Time limit of each bulk transfer during the device start, in milliseconds.
// A transfer that the controller has not finished by then is cancelled, and
// the start fails with one error line.
#define MSD_START_TRANSFER_TIMEOUT_MS 5000

// Time limits of each bulk transfer of a read, a write and a flush after the start, in
// milliseconds. Linux gives a whole command 30 seconds, and a flush twice that
// (SD_TIMEOUT and SD_FLUSH_TIMEOUT_MULTIPLIER in drivers/scsi/sd.h).
#define MSD_TRANSFER_TIMEOUT_MS       30000
#define MSD_FLUSH_TRANSFER_TIMEOUT_MS 60000

// A transfer gets one second more for each of these units of its data. One command can
// move 32 MiB, which takes about 30 seconds by itself on a full-speed bus (1 MiB/s).
#define MSD_TRANSFER_BYTES_PER_SECOND (512U * 1024U)

typedef struct MSDDevice MSDDevice_t;
typedef struct MSDOperations {
    oserr_t (*Initialize)(MSDDevice_t*);
    oserr_t (*SendCommand)(MSDDevice_t*, uint8_t, uint64_t, size_t, enum USBTransferCode*);
    oserr_t (*ReadData)(MSDDevice_t*, uuid_t, size_t, size_t, enum USBTransferCode*, size_t*);
    oserr_t (*WriteData)(MSDDevice_t*, uuid_t, size_t, size_t, enum USBTransferCode*, size_t*);
    oserr_t (*GetStatus)(MSDDevice_t*, enum USBTransferCode*);
    // Brings the disk back after a transfer that was cancelled. NULL when the transport has
    // no way to do that. On failure it names the request that failed and logs nothing.
    // OS_ECANCELLED means that the device is gone.
    oserr_t (*Recover)(MSDDevice_t*, const char**);
} MSDOperations_t;

typedef struct MSDDevice {
    UsbDevice_t*            Device;
    element_t               Header;
    StorageDescriptor_t     Descriptor;
    MsdDeviceType_t         Type;
    MsdProtocolType_t       Protocol;
    const MSDOperations_t*  Operations;

    // The life of the disk. RemoveReason is only valid while the disk leaves.
    // Users counts the jobs that use the disk: the requests of filed that run, and
    // the job that registers the disk. The disk is not freed before it is 0.
    enum MsdDeviceState     State;
    enum DeviceRemoveReason RemoveReason;
    enum MsdRegistration    Registration;
    unsigned int            Users;

	int            IsReady;
	int            IsExtended;
    int            AlignedAccess;
    MsdSyncCache_t SyncCache;

    // Held for a whole command after the start, with its sense data and its recovery, as
    // the disk takes one command at a time and has one command and one status block. It is
    // held over the waits for the disk. A removal does not take it.
    struct usched_mtx CommandLock;
    enum MsdTransport Transport;
    uint32_t          TransferTimeoutMs; // For the transfers of the current command.
    uint32_t          LastTimeoutMs;     // The limit of the last transfer, for its log line.

    // Reusable buffers
    MsdCommandBlock_t*  CommandBlock;
    MsdCommandStatus_t* StatusBlock;
    
    uint8_t                    InterfaceId;
    usb_endpoint_descriptor_t* In;
	usb_endpoint_descriptor_t* Out;
	usb_endpoint_descriptor_t* Interrupt;
} MSDDevice_t;

/**
 * @brief Allocates a disk in the state MSD_DEVICE_STARTING. Nothing is sent to the
 * device and this never waits.
 *
 * @param usbDevice USB device from from_sys_device. The disk frees it. It is also
 *                  freed when this fails.
 * @return The disk, or NULL when there is no memory, which has been logged.
 */
extern MSDDevice_t*
MSDDeviceCreate(
    _In_ UsbDevice_t *usbDevice);

/**
 * @brief Reads the endpoints of the device, resets the transport and starts the
 * disk. A disk that starts to leave meanwhile gets no further command.
 *
 * @param msdDevice Disk returned by MSDDeviceCreate.
 * @return OS_EOK on success. OS_ECANCELLED when the device is gone or the disk
 *         leaves, and OS_ENOENT for a drive without a medium. Neither is logged as
 *         a problem. Any other error has been logged once.
 */
extern oserr_t
MSDDeviceSetup(
    _In_ MSDDevice_t* msdDevice);

/**
 * @brief Registers the disk with filed.
 *
 * filed sends a stat query for the disk right after it answers, so the disk must
 * be MSD_DEVICE_READY and in the device list before this is called. A failure is
 * only logged. The caller holds a use of the disk.
 *
 * @param msdDevice Disk that MSDDeviceSetup has set up.
 * @return MSD_REGISTERED when filed lists the disk or may still do so, otherwise
 *         MSD_NOT_REGISTERED.
 */
extern enum MsdRegistration
MSDDeviceRegisterStorage(
        _In_ MSDDevice_t* msdDevice);

/**
 * @brief Tells filed that the disk goes away, without waiting for the answer.
 * filed unmounts the filesystems of the disk after it has answered.
 *
 * @param msdDevice Disk that filed knows (MSD_REGISTERED).
 * @param reason Why the disk is removed. filed hears that the disk is gone, or for
 *               DeviceRemoveLeaving that the driver stops.
 */
extern void
MSDDeviceUnregisterStorage(
        _In_ MSDDevice_t*            msdDevice,
        _In_ enum DeviceRemoveReason reason);

/**
 * @brief Frees the disk with its buffers and its device description. No job may use
 * the disk any more, and filed must have been told before.
 *
 * @param msdDevice Disk to destroy.
 */
extern void
MSDDeviceDestroy(
        _In_ MSDDevice_t* msdDevice);

/**
 * @brief Selects the transport operations and checks the required endpoints.
 *
 * @param device Device with its USB interface configuration loaded.
 * @return OS_EOK on success, or an error if the protocol cannot be used.
 */
extern oserr_t
MSDDeviceInitialize(
        _In_ MSDDevice_t *device);

/**
 * @brief Waits for the disk to become ready and reads its capabilities.
 *
 * Sends INQUIRY, then TEST UNIT READY (bulk-only) or REQUEST SENSE (CB and
 * CBI) until the unit is ready, then READ CAPACITY. After a command fails,
 * the sense data decides: a unit attention is tried again at once, a unit
 * that is becoming ready is tried again after 100 ms (30 tries in all), and
 * a drive without a medium ends the start. A start prints at most one
 * warning or error line, and nothing for a try that is followed by another.
 * Each bulk transfer of the start has a time limit of
 * MSD_START_TRANSFER_TIMEOUT_MS. A started device prints one debug line with
 * its vendor and product from INQUIRY, its sector count and sector size.
 *
 * @param device Device with its transport operations and command buffers ready.
 * @return OS_EOK on success. OS_ENOENT when the drive has no medium, which is
 *         logged only at debug level. OS_ECANCELLED when the device is gone or the
 *         disk leaves, which is not logged. Any other error has been logged once.
 */
extern oserr_t
MSDDeviceStart(
        _In_ MSDDevice_t *device);

/**
 * @brief Finds the disk for a request and counts one use of it. The disk is not freed
 * before MsdDeviceEndUse.
 *
 * @param deviceId The device ID of the disk.
 * @param msdDeviceOut Receives the disk on success.
 * @return OS_EOK on success. OS_ENOENT when the disk is unknown, still starts or leaves
 *         already, or OS_EDEVFAULT when it was given up.
 */
extern oserr_t
MsdDeviceBeginUse(
        _In_  uuid_t        deviceId,
        _Out_ MSDDevice_t** msdDeviceOut);

/**
 * @brief Ends one use of a disk. The caller must not touch the disk afterwards, as a
 * removal may free it.
 *
 * @param msdDevice Disk returned by MsdDeviceBeginUse.
 */
extern void
MsdDeviceEndUse(
        _In_ MSDDevice_t* msdDevice);

/**
 * @brief Gives a disk up that did not come back after a transfer without an answer. Later
 * requests fail with OS_EDEVFAULT, and filed is told that the disk is gone, so that it
 * unmounts it. A disk that leaves already is left to its removal.
 *
 * @param msdDevice The disk. The caller holds a use of it and has logged the reason.
 */
extern void
MsdDeviceGiveUp(
        _In_ MSDDevice_t* msdDevice);

// Whether the disk is being removed, for any reason.
static inline bool
MsdDeviceIsLeaving(
        _In_ const MSDDevice_t* device)
{
    return device->State == MSD_DEVICE_LEAVING;
}

// Whether the disk is being removed because its hardware is gone. When only the
// driver stops, a command that runs is still finished, so that the disk is not left
// in the middle of it.
static inline bool
MsdDeviceIsGone(
        _In_ const MSDDevice_t* device)
{
    return device->State == MSD_DEVICE_LEAVING && device->RemoveReason != DeviceRemoveLeaving;
}

/**
 * @brief Gives the name of a SCSI command for log lines, for example
 * "REQUEST SENSE" for 0x03.
 *
 * @param scsiCommand The operation code of the command.
 * @return A constant string. Commands the driver does not send give "command".
 */
extern const char*
MSDCommandName(
        _In_ uint8_t scsiCommand);

/**
 * @brief Queues one bulk transfer of the device and waits for it. The wait is limited
 * by device->TransferTimeoutMs, and by one second more for each
 * MSD_TRANSFER_BYTES_PER_SECOND of its data. A transfer that runs out of time is
 * cancelled (see UsbTransferQueue) and leaves its mark in device->Transport.
 *
 * @param device The device the transfer belongs to.
 * @param transfer The transfer, prepared with UsbTransferInitialize.
 * @param transferCodeOut Receives the transfer code.
 * @param bytesTransferredOut Receives the number of bytes transferred.
 * @return The result of UsbTransferQueue, or OS_ECANCELLED when the device is gone:
 *         the controller has cancelled the transfer for a detach, does not know
 *         the device any more, or the disk leaves. A disk that is gone gets no
 *         transfer. The caller then sends nothing more and logs nothing. Nothing is
 *         logged here.
 */
extern oserr_t
MSDTransferQueue(
    _In_  MSDDevice_t*          device,
    _In_  USBTransfer_t*        transfer,
    _Out_ enum USBTransferCode* transferCodeOut,
    _Out_ size_t*               bytesTransferredOut);

/**
 * @brief Describes the result of a bulk transfer in a few words for a log
 * line, for example "stall" or "no answer from the controller within 5
 * seconds, the transfer was cancelled".
 *
 * @param device The device the transfer belongs to. Its LastTimeoutMs
 *        gives the time limit named in a timeout.
 * @param oserr The result of MSDTransferQueue.
 * @param transferCode The transfer code of MSDTransferQueue.
 * @param buffer Receives the text.
 * @param size The size of buffer in bytes.
 */
extern void
MSDTransferDescribe(
        _In_  MSDDevice_t*         device,
        _In_  oserr_t              oserr,
        _In_  enum USBTransferCode transferCode,
        _Out_ char*                buffer,
        _In_  size_t               size);

#endif // !_USB_MSD_H_

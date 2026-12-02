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
 * NVM Express controller registers, queue entries and Identify data, taken
 * from the NVM Express Base Specification. Only the parts this driver uses
 * are defined. See docs/nvme-driver-design.md.
 *
 * Register offsets are in bytes from the start of BAR0. Each register has a
 * fixed width, given in brackets after its name. A 64-bit register is read
 * and written as two 32-bit accesses, low word first, which every controller
 * must accept.
 *
 * Queue entries and Identify data are little-endian structures in host
 * memory. The sizes and the offsets of every field the driver reads are
 * checked at compile time against the specification.
 */

#ifndef __NVME_REGISTERS_H__
#define __NVME_REGISTERS_H__

#define __need_static_assert
#include <os/osdefs.h>
#include <stddef.h>

// osdefs.h only defines COMPILE_TIME_ASSERT when it is the first include
// that asks for it. A source that included it earlier gets the C11 form.
#ifndef COMPILE_TIME_ASSERT
#define COMPILE_TIME_ASSERT(condition) _Static_assert(condition, #condition)
#endif

/////////////////////////////////////////////////////////////////////////////
// Controller registers.

// CAP [64 bit]: what the controller supports. Read only.
#define NVME_REG_CAP 0x00U
// Maximum queue entries supported, counted from zero (bits 15:0).
#define NVME_CAP_MQES(cap)   ((uint32_t)((cap) & 0xFFFFU))
// Worst-case time for CSTS.RDY to follow CC.EN, in 500 ms units (bits 31:24).
#define NVME_CAP_TO(cap)     ((uint32_t)(((cap) >> 24) & 0xFFU))
// Doorbell stride: doorbells are (4 << DSTRD) bytes apart (bits 35:32).
#define NVME_CAP_DSTRD(cap)  ((uint32_t)(((cap) >> 32) & 0xFU))
// Command sets the controller supports (bits 44:37). Bit 0 is the NVM set.
#define NVME_CAP_CSS(cap)    ((uint32_t)(((cap) >> 37) & 0xFFU))
#define NVME_CAP_CSS_NVM     0x01U
// Smallest memory page size, 2 ^ (12 + MPSMIN) bytes (bits 51:48).
#define NVME_CAP_MPSMIN(cap) ((uint32_t)(((cap) >> 48) & 0xFU))

// VS [32 bit]: specification version. Major in bits 31:16, minor in 15:8,
// tertiary in 7:0.
#define NVME_REG_VS 0x08U
#define NVME_VS_MAJOR(vs)    (((vs) >> 16) & 0xFFFFU)
#define NVME_VS_MINOR(vs)    (((vs) >> 8) & 0xFFU)
#define NVME_VS_TERTIARY(vs) ((vs) & 0xFFU)

// INTMS and INTMC [32 bit]: set and clear the mask of single-message MSI.
// Writing a 1 to bit 0 masks (INTMS) or unmasks (INTMC) message 0. Not used
// with MSI-X.
#define NVME_REG_INTMS 0x0CU
#define NVME_REG_INTMC 0x10U
#define NVME_INTERRUPT_VECTOR0 0x1U

// CC [32 bit]: controller configuration.
#define NVME_REG_CC 0x14U
#define NVME_CC_EN               0x1U
// Command set (bits 6:4). 0 selects the NVM command set.
#define NVME_CC_CSS_NVM          (0x0U << 4)
// Memory page size, 2 ^ (12 + MPS) bytes (bits 10:7). 0 selects 4 KiB.
#define NVME_CC_MPS_4K           (0x0U << 7)
// Arbitration (bits 13:11). 0 selects round robin.
#define NVME_CC_AMS_ROUND_ROBIN  (0x0U << 11)
// Shutdown notification (bits 15:14). 01b asks for a normal shutdown.
#define NVME_CC_SHN_MASK         (0x3U << 14)
#define NVME_CC_SHN_NORMAL       (0x1U << 14)
// Submission and completion entry sizes as powers of two (bits 19:16 and
// 23:20). 6 gives 64-byte and 4 gives 16-byte entries.
#define NVME_CC_IOSQES(shift)    ((uint32_t)(shift) << 16)
#define NVME_CC_IOCQES(shift)    ((uint32_t)(shift) << 20)

// CSTS [32 bit]: controller status.
#define NVME_REG_CSTS 0x1CU
#define NVME_CSTS_RDY            0x1U
// Controller fatal status: the controller has hit an error it cannot
// recover from without a reset.
#define NVME_CSTS_CFS            0x2U
// Shutdown status (bits 3:2). 10b means the shutdown is complete.
#define NVME_CSTS_SHST_MASK      (0x3U << 2)
#define NVME_CSTS_SHST_COMPLETE  (0x2U << 2)

// AQA [32 bit]: admin queue sizes, both counted from zero. Submission queue
// size in bits 11:0, completion queue size in bits 27:16.
#define NVME_REG_AQA 0x24U
#define NVME_AQA(submissionEntries, completionEntries) \
    ((((uint32_t)(completionEntries) - 1U) << 16) | ((uint32_t)(submissionEntries) - 1U))

// ASQ and ACQ [64 bit]: device addresses of the admin submission and
// completion queues. Both must be aligned to the memory page size.
#define NVME_REG_ASQ 0x28U
#define NVME_REG_ACQ 0x30U

// Doorbells start at 0x1000. Queue y has its submission tail doorbell at
// 0x1000 + (2y) * stride and its completion head doorbell at
// 0x1000 + (2y + 1) * stride, where stride is (4 << CAP.DSTRD) bytes.
#define NVME_REG_DOORBELLS 0x1000U

/////////////////////////////////////////////////////////////////////////////
// Queue entries.

// Entry sizes as powers of two, for CC.IOSQES, CC.IOCQES and the check of
// Identify Controller SQES and CQES.
#define NVME_SUBMISSION_ENTRY_SHIFT 6U
#define NVME_COMPLETION_ENTRY_SHIFT 4U

/**
 * @brief A submission queue entry (64 bytes). The command ID ties the
 * completion back to the command. PRP1 and PRP2 hold the device addresses
 * of the data.
 */
PACKED_TYPESTRUCT(NvmeCommand, {
    uint8_t  Opcode;
    uint8_t  Flags;
    uint16_t CommandId;
    uint32_t NamespaceId;
    uint32_t Reserved[2];
    uint64_t MetadataPointer;
    uint64_t Prp1;
    uint64_t Prp2;
    uint32_t Cdw10;
    uint32_t Cdw11;
    uint32_t Cdw12;
    uint32_t Cdw13;
    uint32_t Cdw14;
    uint32_t Cdw15;
});

/**
 * @brief A completion queue entry (16 bytes). SubmissionHead is the
 * submission queue head at the time the controller wrote the entry: every
 * slot before it is free again. Status holds the phase bit in bit 0 and the
 * status field in bits 15:1.
 */
PACKED_TYPESTRUCT(NvmeCompletion, {
    uint32_t Result;
    uint32_t Reserved;
    uint16_t SubmissionHead;
    uint16_t SubmissionQueueId;
    uint16_t CommandId;
    uint16_t Status;
});

COMPILE_TIME_ASSERT(sizeof(NvmeCommand_t) == (1U << NVME_SUBMISSION_ENTRY_SHIFT));
COMPILE_TIME_ASSERT(offsetof(NvmeCommand_t, CommandId) == 2);
COMPILE_TIME_ASSERT(offsetof(NvmeCommand_t, NamespaceId) == 4);
COMPILE_TIME_ASSERT(offsetof(NvmeCommand_t, Prp1) == 24);
COMPILE_TIME_ASSERT(offsetof(NvmeCommand_t, Prp2) == 32);
COMPILE_TIME_ASSERT(offsetof(NvmeCommand_t, Cdw10) == 40);
COMPILE_TIME_ASSERT(sizeof(NvmeCompletion_t) == (1U << NVME_COMPLETION_ENTRY_SHIFT));
COMPILE_TIME_ASSERT(offsetof(NvmeCompletion_t, SubmissionHead) == 8);
COMPILE_TIME_ASSERT(offsetof(NvmeCompletion_t, CommandId) == 12);
COMPILE_TIME_ASSERT(offsetof(NvmeCompletion_t, Status) == 14);

// The parts of NvmeCompletion_t.Status.
#define NVME_STATUS_PHASE        0x1U
// Status code (bits 8:1) and status code type (bits 11:9).
#define NVME_STATUS_CODE(status) (((status) >> 1) & 0xFFU)
#define NVME_STATUS_TYPE(status) (((status) >> 9) & 0x7U)
// Do not retry (bit 15).
#define NVME_STATUS_DNR(status)  (((status) >> 15) & 0x1U)

// Status code types (SCT) and the status codes (SC) the driver tells apart.
#define NVME_STATUS_TYPE_GENERIC          0x0U
#define NVME_STATUS_TYPE_MEDIA            0x2U
#define NVME_STATUS_SUCCESS               0x00U
#define NVME_STATUS_INVALID_FIELD         0x02U
#define NVME_STATUS_ABORT_REQUESTED       0x07U
#define NVME_STATUS_INVALID_NAMESPACE     0x0BU
#define NVME_STATUS_LBA_OUT_OF_RANGE      0x80U
#define NVME_STATUS_NAMESPACE_NOT_READY   0x82U

/////////////////////////////////////////////////////////////////////////////
// Admin commands.

#define NVME_ADMIN_DELETE_IO_SUBMISSION_QUEUE 0x00U
#define NVME_ADMIN_CREATE_IO_SUBMISSION_QUEUE 0x01U
#define NVME_ADMIN_GET_LOG_PAGE               0x02U
#define NVME_ADMIN_DELETE_IO_COMPLETION_QUEUE 0x04U
#define NVME_ADMIN_CREATE_IO_COMPLETION_QUEUE 0x05U
#define NVME_ADMIN_IDENTIFY                   0x06U
#define NVME_ADMIN_ABORT                      0x08U
#define NVME_ADMIN_SET_FEATURES               0x09U
#define NVME_ADMIN_ASYNC_EVENT_REQUEST        0x0CU

// Abort: CDW10 holds the submission queue ID in bits 15:0 and the CID of the
// command in bits 31:16. Bit 0 of the completion DW0 is set when the command
// was not aborted.
#define NVME_ABORT_TARGET(queueId, commandId) ((((uint32_t)(commandId)) << 16) | (uint32_t)(queueId))
#define NVME_ABORT_NOT_DONE                    0x1U

// Identify CNS values (CDW10 bits 7:0). The namespace data names the
// namespace in the command's NSID. The active namespace list holds the
// active namespace IDs above the command's NSID in ascending order, up to
// 1024 of them, and ends at the first 0.
#define NVME_IDENTIFY_CNS_NAMESPACE         0x00U
#define NVME_IDENTIFY_CNS_CONTROLLER        0x01U
#define NVME_IDENTIFY_CNS_ACTIVE_NAMESPACES 0x02U
#define NVME_ACTIVE_NAMESPACE_LIST_LENGTH   1024U

// Set Features, Number of Queues (FID 07h). CDW11 asks for submission
// queues in bits 15:0 and completion queues in bits 31:16. The result
// (completion DW0) has the counts granted in the same places. All four
// counts are counted from zero and leave out the admin queue.
#define NVME_FEATURE_NUMBER_OF_QUEUES 0x07U
#define NVME_QUEUE_COUNTS(submissionQueues, completionQueues) \
    ((((uint32_t)(completionQueues) - 1U) << 16) | ((uint32_t)(submissionQueues) - 1U))
#define NVME_QUEUES_GRANTED_SUBMISSION(result) (((result) & 0xFFFFU) + 1U)
#define NVME_QUEUES_GRANTED_COMPLETION(result) ((((result) >> 16) & 0xFFFFU) + 1U)

// Create I/O Completion and Submission Queue. CDW10 holds the queue ID in
// bits 15:0 and the queue size, counted from zero, in bits 31:16. PRP1 is
// the queue memory, which must be contiguous (PC, CDW11 bit 0). A completion
// queue has interrupts enabled with IEN (bit 1) and its interrupt vector in
// bits 31:16. A submission queue names its completion queue in bits 31:16.
#define NVME_QUEUE_ID_AND_SIZE(queueId, entries) \
    ((((uint32_t)(entries) - 1U) << 16) | (uint32_t)(queueId))
#define NVME_QUEUE_CONTIGUOUS              0x1U
#define NVME_COMPLETION_QUEUE_INTERRUPTS   0x2U
#define NVME_COMPLETION_QUEUE_VECTOR(vector) ((uint32_t)(vector) << 16)
#define NVME_SUBMISSION_QUEUE_COMPLETION(queueId) ((uint32_t)(queueId) << 16)

// Set Features, Asynchronous Event Configuration (FID 0Bh). CDW11 bit 8
// enables the Namespace Attribute Notices. Identify Controller OAES bit 8
// says whether the controller can send them.
#define NVME_FEATURE_ASYNC_EVENT_CONFIGURATION 0x0BU
#define NVME_ASYNC_EVENT_NAMESPACE_NOTICES     (1U << 8)

// The completion DW0 of an Asynchronous Event Request: the event type in
// bits 2:0, the event information in bits 15:8 and the log page that holds
// the details in bits 23:16. The controller reports no more events of that
// type until the log page is read with RAE (retain asynchronous event)
// clear.
#define NVME_ASYNC_EVENT_TYPE(result) ((result) & 0x7U)
#define NVME_ASYNC_EVENT_INFO(result) (((result) >> 8) & 0xFFU)
#define NVME_ASYNC_EVENT_LOG(result)  (((result) >> 16) & 0xFFU)
#define NVME_ASYNC_EVENT_TYPE_ERROR   0x0U
#define NVME_ASYNC_EVENT_TYPE_HEALTH  0x1U
#define NVME_ASYNC_EVENT_TYPE_NOTICE  0x2U
// Notice information 00h: the attributes of a namespace changed, or a
// namespace was attached or removed.
#define NVME_ASYNC_EVENT_NAMESPACE_CHANGED 0x00U

// Get Log Page: CDW10 holds the log page ID in bits 7:0, RAE in bit 15 and
// the low 16 bits of the dword count, counted from zero, in bits 31:16.
// CDW11 bits 15:0 hold the high 16 bits of that count.
#define NVME_LOG_PAGE_CDW10(logId, bytes) \
    ((uint32_t)(logId) | (((((uint32_t)(bytes) / 4U) - 1U) & 0xFFFFU) << 16))
#define NVME_LOG_PAGE_CDW11(bytes)         ((((uint32_t)(bytes) / 4U) - 1U) >> 16)
#define NVME_LOG_PAGE_RAE                  (1U << 15)
#define NVME_LOG_ERROR_INFORMATION         0x01U
#define NVME_LOG_HEALTH_INFORMATION        0x02U
#define NVME_LOG_CHANGED_NAMESPACES        0x04U
// The Changed Namespace List holds up to 1024 NSIDs and ends at the first
// 0. FFFFFFFFh in the first entry means that more than 1024 changed.
#define NVME_CHANGED_NAMESPACE_LIST_LENGTH 1024U
#define NVME_CHANGED_NAMESPACE_OVERFLOW    0xFFFFFFFFU

/**
 * @brief One entry of the Error Information log page (64 bytes).
 */
PACKED_TYPESTRUCT(NvmeErrorLogEntry, {
    uint64_t ErrorCount;
    uint16_t SubmissionQueueId;
    uint16_t CommandId;
    uint16_t Status;
    uint16_t ParameterLocation;
    uint64_t Lba;
    uint32_t NamespaceId;
    uint8_t  Reserved[36];
});

/**
 * @brief The start of the SMART / Health Information log page (512 bytes).
 * Temperature is in kelvin. AvailableSpare, SpareThreshold and
 * PercentageUsed are percentages.
 */
PACKED_TYPESTRUCT(NvmeHealthLog, {
    uint8_t  CriticalWarning;
    uint16_t Temperature;
    uint8_t  AvailableSpare;
    uint8_t  SpareThreshold;
    uint8_t  PercentageUsed;
    uint8_t  Reserved[506];
});

COMPILE_TIME_ASSERT(sizeof(NvmeErrorLogEntry_t) == 64);
COMPILE_TIME_ASSERT(offsetof(NvmeErrorLogEntry_t, CommandId) == 10);
COMPILE_TIME_ASSERT(offsetof(NvmeErrorLogEntry_t, Lba) == 16);
COMPILE_TIME_ASSERT(offsetof(NvmeErrorLogEntry_t, NamespaceId) == 24);
COMPILE_TIME_ASSERT(sizeof(NvmeHealthLog_t) == 512);
COMPILE_TIME_ASSERT(offsetof(NvmeHealthLog_t, Temperature) == 1);
COMPILE_TIME_ASSERT(offsetof(NvmeHealthLog_t, PercentageUsed) == 5);

/////////////////////////////////////////////////////////////////////////////
// I/O commands of the NVM command set. The starting LBA goes in CDW10 (low
// word) and CDW11 (high word). CDW12 bits 15:0 hold the number of logical
// blocks, counted from zero.

#define NVME_IO_FLUSH 0x00U
#define NVME_IO_WRITE 0x01U
#define NVME_IO_READ  0x02U
#define NVME_IO_BLOCKS_MAXIMUM 65536U

/**
 * @brief Identify Controller data (4096 bytes). The strings are ASCII,
 * padded with spaces and not terminated. MDTS limits one transfer to
 * 2 ^ MDTS minimum memory pages (CAP.MPSMIN), where 0 means no limit.
 * RTD3E is the worst-case time of a normal shutdown in microseconds, 0 when
 * the drive does not report it. OAES (AsyncEventsSupported) lists the
 * optional asynchronous events. Bit 8 is the Namespace Attribute Notices. Bits 3:0 of SQES and CQES hold the required
 * entry size and bits 7:4 the largest, both as powers of two. Bit 0 of VWC
 * is set when the drive has a volatile write cache.
 */
PACKED_TYPESTRUCT(NvmeIdentifyController, {
    uint16_t VendorId;
    uint16_t SubsystemVendorId;
    uint8_t  SerialNumber[20];
    uint8_t  ModelNumber[40];
    uint8_t  FirmwareRevision[8];
    uint8_t  ArbitrationBurst;
    uint8_t  IeeeOui[3];
    uint8_t  MultiPathCapabilities;
    uint8_t  MaximumTransferSize;
    uint16_t ControllerId;
    uint32_t Version;
    uint32_t ResumeLatency;
    uint32_t EntryLatency;
    uint32_t AsyncEventsSupported;
    uint8_t  Reserved0[416];
    uint8_t  SubmissionEntrySizes;
    uint8_t  CompletionEntrySizes;
    uint16_t MaximumCommands;
    uint32_t NamespaceCount;
    uint16_t OptionalCommands;
    uint16_t FusedOperations;
    uint8_t  FormatAttributes;
    uint8_t  VolatileWriteCache;
    uint8_t  Reserved1[3570];
});

COMPILE_TIME_ASSERT(sizeof(NvmeIdentifyController_t) == 4096);
COMPILE_TIME_ASSERT(offsetof(NvmeIdentifyController_t, VendorId) == 0);
COMPILE_TIME_ASSERT(offsetof(NvmeIdentifyController_t, SerialNumber) == 4);
COMPILE_TIME_ASSERT(offsetof(NvmeIdentifyController_t, ModelNumber) == 24);
COMPILE_TIME_ASSERT(offsetof(NvmeIdentifyController_t, FirmwareRevision) == 64);
COMPILE_TIME_ASSERT(offsetof(NvmeIdentifyController_t, MaximumTransferSize) == 77);
COMPILE_TIME_ASSERT(offsetof(NvmeIdentifyController_t, EntryLatency) == 88);
COMPILE_TIME_ASSERT(offsetof(NvmeIdentifyController_t, AsyncEventsSupported) == 92);
COMPILE_TIME_ASSERT(offsetof(NvmeIdentifyController_t, SubmissionEntrySizes) == 512);
COMPILE_TIME_ASSERT(offsetof(NvmeIdentifyController_t, CompletionEntrySizes) == 513);
COMPILE_TIME_ASSERT(offsetof(NvmeIdentifyController_t, NamespaceCount) == 516);
COMPILE_TIME_ASSERT(offsetof(NvmeIdentifyController_t, OptionalCommands) == 520);
COMPILE_TIME_ASSERT(offsetof(NvmeIdentifyController_t, VolatileWriteCache) == 525);

/**
 * @brief One LBA format of a namespace (4 bytes). MetadataSize is MS, the
 * metadata bytes per block. DataShift is LBADS: a logical block holds
 * 2 ^ LBADS bytes.
 */
PACKED_TYPESTRUCT(NvmeLbaFormat, {
    uint16_t MetadataSize;
    uint8_t  DataShift;
    uint8_t  RelativePerformance;
});

/**
 * @brief Identify Namespace data (4096 bytes). Size (NSZE) is the namespace
 * size in logical blocks. FormatCount (NLBAF) is the number of LBA formats,
 * counted from zero. FormattedSize (FLBAS) names the format in use: bits
 * 3:0 are the low bits of the index, and bits 6:5 the high bits for more
 * than 16 formats. Protection (DPS) is the end-to-end data protection
 * setting, 0 when it is off. Attributes (NSATTR) has bit 0 set when the
 * namespace is write protected.
 */
PACKED_TYPESTRUCT(NvmeIdentifyNamespace, {
    uint64_t        Size;
    uint64_t        Capacity;
    uint64_t        Utilization;
    uint8_t         Features;
    uint8_t         FormatCount;
    uint8_t         FormattedSize;
    uint8_t         MetadataCapabilities;
    uint8_t         ProtectionCapabilities;
    uint8_t         Protection;
    uint8_t         Reserved0[69];
    uint8_t         Attributes;
    uint8_t         Reserved1[28];
    NvmeLbaFormat_t Formats[64];
    uint8_t         Reserved2[3712];
});

COMPILE_TIME_ASSERT(sizeof(NvmeLbaFormat_t) == 4);
COMPILE_TIME_ASSERT(sizeof(NvmeIdentifyNamespace_t) == 4096);
COMPILE_TIME_ASSERT(offsetof(NvmeIdentifyNamespace_t, FormatCount) == 25);
COMPILE_TIME_ASSERT(offsetof(NvmeIdentifyNamespace_t, FormattedSize) == 26);
COMPILE_TIME_ASSERT(offsetof(NvmeIdentifyNamespace_t, Protection) == 29);
COMPILE_TIME_ASSERT(offsetof(NvmeIdentifyNamespace_t, Attributes) == 99);
COMPILE_TIME_ASSERT(offsetof(NvmeIdentifyNamespace_t, Formats) == 128);

// NSATTR bit 0: the namespace is write protected.
#define NVME_NSATTR_WRITE_PROTECTED 0x1U

// The index of the LBA format in use, from FLBAS.
#define NVME_FLBAS_INDEX(flbas) (((flbas) & 0xFU) | ((((flbas) >> 5) & 0x3U) << 4))

// The parts of SQES and CQES.
#define NVME_ENTRY_SIZE_REQUIRED(sizes) ((sizes) & 0xFU)
#define NVME_ENTRY_SIZE_LARGEST(sizes)  (((sizes) >> 4) & 0xFU)
#define NVME_VWC_PRESENT                0x1U

#endif //!__NVME_REGISTERS_H__

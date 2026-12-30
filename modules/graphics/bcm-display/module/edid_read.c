/**
 * Copyright 2026, Philip Meulengracht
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
 * bcm-display EDID read: gets the raw EDID blocks of the monitor on HDMI0 over
 * the I2C controller of its DDC lines (docs/display-modes-hotplug-design.md,
 * 3.2 and 4.2).
 * - deviced names the controller and the endpoint of its driver
 *   (DeviceConnectionsQuery). The module calls that driver itself with
 *   transfer_list of protocols/contracts/i2c.gr.
 * - The tries are those of Linux (drm_edid.c). A failed transfer is run up to 5
 *   times. A block that arrived damaged is read up to 4 times. A block that
 *   cannot be read ends the whole read.
 * - Only answers that say that the bus or the monitor failed are tried again.
 *   When the I2C driver does not answer or refuses the call, the read ends at
 *   once.
 * - A read that fails logs all it knows. A read that succeeds logs nothing and
 *   leaves a report. The detection writes it (BcmDisplayEdidLog) when the EDID is
 *   not the one it has, as the bytes of a block take 8 lines.
 *
 * How long the read can take, and with it the start of the display. The Pi's
 * I2C driver gives a message of up to 128 bytes 0.3 s, and a transfer has 2 or 3
 * messages:
 * - No I2C connection, or an ended I2C driver: a request to deviced.
 * - A good block: about 15 ms.
 * - A monitor that does not answer its address: 5 short transfers, some
 *   milliseconds.
 * - A block that stays damaged: 4 reads, about 60 ms.
 * - A monitor that holds the bus: 5 transfers of at most 0.6 s, so 3 s. It is
 *   0.9 s and 4.5 s for a block after the second.
 * - Failures of all kinds in turn: no transfer starts later than
 *   __READ_LIMIT_MS (5 s) after the first one. With the last transfer that is
 *   5.9 s.
 * - An I2C driver that does not answer: __ANSWER_LIMIT_MS (12 s), once. When it
 *   stops answering in the middle of the read, at most 17 s in all.
 */

#include <ctt_i2c_service_client.h>
#include <ddk/devices/connections.h>
#include <ddk/service/request_wait.h>
#include <os/syslog.h>
#include <errno.h>
#include <gracht/link/vali.h>
#include <internal/_shm_transfer.h>
#include <internal/_utils.h>
#include <os/convert/grants.h>
#include <os/time.h>
#include <os/usched/job.h>
#include <stdio.h>
#include <string.h>

#include "device.h"

// The I2C addresses of a monitor (VESA E-DDC). An EDID is divided in segments
// of two blocks. Writing a segment number to the segment address selects the
// segment for the read that follows in the same transfer.
#define __EDID_ADDRESS       0x50U
#define __SEGMENT_ADDRESS    0x30U
#define __BLOCKS_PER_SEGMENT 2U

// The most messages of one transfer: the segment, the offset and the read.
#define __TRANSFER_MESSAGES 3U

// How often a transfer that failed on the bus is run, and how often a block
// is read until its content is good. Both are the numbers of Linux
// (drm_do_probe_ddc_edid and edid_block_read).
#define __TRANSFER_TRIES 5U
#define __BLOCK_READS    4U

// How long a client of transfer_list waits for the answer (i2c.gr). The driver
// answers within 11.1 s, so a wait that runs out means that it does not answer
// any more.
#define __ANSWER_LIMIT_MS 12000U

// No transfer starts later than this after the start of the read. Linux has no
// such limit. All tries of one block fit into it.
#define __READ_LIMIT_MS 5000U

// The byte of block 0 that counts the blocks after it.
#define __EXTENSION_COUNT_OFFSET 126U

#define __BYTES_PER_LINE 16U

/**
 * How one transfer ended.
 * Done: The bytes of the block are in the shared buffer.
 * BusFailed: The bus or the monitor failed. Another try may work.
 * DriverFailed: The I2C driver did not answer or refused the call. The whole
 *               read ends.
 */
enum __TransferEnd {
    __TransferDone = 0,
    __TransferBusFailed,
    __TransferDriverFailed
};

/**
 * One run of the read.
 * CancellationToken: Tells that the module unloads.
 * ControllerId, ControllerDriver: The I2C controller and the endpoint of its
 *                                 driver, from deviced.
 * Buffer, Transfer, Wire: The shared memory the driver writes the block into,
 *                         its grant, and the grant as the call carries it.
 * Deadline: No transfer starts at or after this monotonic time (ns).
 * EndReason: Why the read ended, for the log.
 * LastFailure: The last transfer that failed, for the log.
 */
struct __EdidReader {
    const void*             CancellationToken;
    uuid_t                  ControllerId;
    uuid_t                  ControllerDriver;
    OSHandle_t              Buffer;
    SHMTransfer_t           Transfer;
    struct sys_shm_transfer Wire;
    uint64_t                Deadline;
    const char*             EndReason;
    char                    LastFailure[BCM_DISPLAY_EDID_FAILURE_BYTES];
};

static oserr_t
__Now(
    _Out_ uint64_t* nowOut)
{
    OSTimestamp_t time;
    oserr_t       status;

    status = OSGetTime(OSTimeSource_MONOTONIC, &time);
    if (status != OS_EOK) {
        return status;
    }
    *nowOut = (uint64_t)time.Seconds * NSEC_PER_SEC + (uint64_t)time.Nanoseconds;
    return OS_EOK;
}

// Asks deviced for the I2C controller behind the DDC lines of HDMI0. Every
// failure is logged.
static oserr_t
__FindController(
    _In_    const struct BcmDisplayDevice* device,
    _InOut_ struct __EdidReader*           reader)
{
    struct DeviceConnectionsRequest answer;
    uuid_t                          hdmiId = device->Nodes[BcmDisplayNodeHdmi0]->Base.Id;
    uint32_t                        count;
    oserr_t                         status;

    status = DeviceConnectionsQuery(hdmiId, DEVICE_CONNECTIONS_DEVICE, &answer);
    if (status != OS_EOK) {
        WARNING("bcm-display %u: deviced names no I2C controller for HDMI0 (%u), the EDID is not read",
                hdmiId, status);
        return status;
    }

    count = answer.ConnectionCount;
    for (uint32_t i = 0; i < count; i++) {
        status = DeviceConnectionsQuery(hdmiId, i, &answer);
        if (status != OS_EOK) {
            WARNING("bcm-display %u: reading connection %u of HDMI0 failed (%u), the EDID is not read",
                    hdmiId, i, status);
            return status;
        }
        if (answer.Connection.Kind != DeviceConnectionI2c) {
            continue;
        }
        if (answer.Connection.ControllerId == UUID_INVALID || answer.Connection.ControllerDriver == UUID_INVALID) {
            WARNING("bcm-display %u: the driver of the I2C controller of HDMI0 has ended, the EDID is not read",
                    hdmiId);
            return OS_ENOENT;
        }

        reader->ControllerId = answer.Connection.ControllerId;
        reader->ControllerDriver = answer.Connection.ControllerDriver;
        return OS_EOK;
    }

    WARNING("bcm-display %u: HDMI0 has no I2C controller (%u connections), the EDID is not read", hdmiId, count);
    return OS_ENOENT;
}

// Revokes the grant and releases the buffer. An I2C driver that still has the
// buffer mapped after a lost answer keeps its own mapping, so the memory stays
// valid for it. The buffer is not used again, so a failure is only logged.
static void
__CloseBuffer(
    _InOut_ struct __EdidReader* reader)
{
    oserr_t status;

    status = OSGrantTokenRevoke(reader->Transfer.Token.ControlHandleID);
    if (status != OS_EOK) {
        WARNING("bcm-display: revoking the grant of the EDID buffer failed: %u", status);
    }
    status = OSHandleRelease(&reader->Buffer);
    if (status != OS_EOK) {
        WARNING("bcm-display: releasing the EDID buffer failed: %u", status);
    }
}

static oserr_t
__OpenBuffer(
    _InOut_ struct __EdidReader* reader)
{
    oserr_t status;

    // The I2C driver maps the buffer for reading and writing.
    status = __SHMTransferAllocate(
        EDID_BLOCK_BYTES,
        GrantTokenScopeRead | GrantTokenScopeWrite,
        &reader->Buffer,
        &reader->Transfer
    );
    if (status != OS_EOK) {
        WARNING("bcm-display: making the EDID buffer failed (%u), the EDID is not read", status);
        return status;
    }

    status = __ToSysSHMTransfer(&reader->Transfer, &reader->Wire);
    if (status != OS_EOK) {
        WARNING("bcm-display: describing the EDID buffer failed (%u), the EDID is not read", status);
        __CloseBuffer(reader);
        return status;
    }
    return OS_EOK;
}

static const char*
__StatusText(
    _In_ enum ctt_i2c_status status)
{
    switch (status) {
        case CTT_I2C_STATUS_SUCCESS: return "success";
        case CTT_I2C_STATUS_ADDRESS_NACK: return "no answer (NACK)";
        case CTT_I2C_STATUS_DATA_NACK: return "refused byte (NACK)";
        case CTT_I2C_STATUS_TIMEOUT: return "timeout on the bus";
        case CTT_I2C_STATUS_BUS_ERROR: return "bus error";
        case CTT_I2C_STATUS_ARBITRATION_LOST: return "arbitration lost";
    }
    return "unknown status";
}

// Reads the answer to a transfer and checks every number in it.
static enum __TransferEnd
__CheckAnswer(
    _InOut_ struct __EdidReader*           reader,
    _In_    struct gracht_message_context* context,
    _In_    const struct ctt_i2c_message*  messages,
    _In_    uint32_t                       messageCount,
    _In_    uint32_t                       writeLength)
{
    enum ctt_i2c_status status = CTT_I2C_STATUS_SUCCESS;
    uint32_t            completed = 0;
    uint32_t            written = 0;
    uint32_t            read = 0;
    oserr_t             answer = OS_EOK;
    int                 result;

    result = ctt_i2c_transfer_list_result(
        GetGrachtClient(),
        context,
        &answer,
        &status,
        &completed,
        &written,
        &read
    );
    if (result != 0) {
        snprintf(reader->LastFailure, sizeof(reader->LastFailure),
                 "the answer of the I2C driver could not be read (%i)", result);
        return __TransferDriverFailed;
    }
    if (answer != OS_EOK) {
        snprintf(reader->LastFailure, sizeof(reader->LastFailure), "the I2C driver refused it (%u)", answer);
        return __TransferDriverFailed;
    }

    if (status != CTT_I2C_STATUS_SUCCESS && completed < messageCount) {
        snprintf(reader->LastFailure, sizeof(reader->LastFailure), "%s, status %u, message %u of %u to 0x%02x",
                 __StatusText(status), (unsigned int)status, completed + 1U, messageCount,
                 messages[completed].address);
        return __TransferBusFailed;
    }

    // Linux also tries again when fewer messages than asked for were completed.
    if (status != CTT_I2C_STATUS_SUCCESS || completed != messageCount || written != writeLength ||
        read != EDID_BLOCK_BYTES) {
        snprintf(reader->LastFailure, sizeof(reader->LastFailure),
                 "incomplete, status %u, %u of %u messages, %u of %u bytes written, %u of %u read",
                 (unsigned int)status, completed, messageCount, written, writeLength, read, EDID_BLOCK_BYTES);
        return __TransferBusFailed;
    }
    return __TransferDone;
}

// Runs one transfer that reads a block into the shared buffer. The segment is
// written only for the blocks after the second, as in Linux. Some monitors that
// have one segment do not take the write.
static enum __TransferEnd
__TransferBlock(
    _InOut_ struct __EdidReader* reader,
    _In_    uint32_t             block)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(reader->ControllerDriver);
    struct ctt_i2c_message   messages[__TRANSFER_MESSAGES];
    uint8_t                  writeData[__TRANSFER_MESSAGES - 1U];
    uint32_t                 segment = block / __BLOCKS_PER_SEGMENT;
    uint32_t                 messageCount = 0;
    uint32_t                 writeLength = 0;
    int                      result;
    int                      error;

    if (segment != 0) {
        messages[messageCount++] = (struct ctt_i2c_message) {
            .address = __SEGMENT_ADDRESS,
            .direction = CTT_I2C_DIRECTION_WRITE,
            .length = 1U
        };
        writeData[writeLength++] = (uint8_t)segment;
    }
    messages[messageCount++] = (struct ctt_i2c_message) {
        .address = __EDID_ADDRESS,
        .direction = CTT_I2C_DIRECTION_WRITE,
        .length = 1U
    };
    writeData[writeLength++] = (uint8_t)((block % __BLOCKS_PER_SEGMENT) * EDID_BLOCK_BYTES);
    messages[messageCount++] = (struct ctt_i2c_message) {
        .address = __EDID_ADDRESS,
        .direction = CTT_I2C_DIRECTION_READ,
        .length = EDID_BLOCK_BYTES
    };

    result = ctt_i2c_transfer_list(
        GetGrachtClient(),
        &msg.base,
        reader->ControllerId,
        messages,
        messageCount,
        writeData,
        writeLength,
        &reader->Wire
    );
    if (result != 0) {
        snprintf(reader->LastFailure, sizeof(reader->LastFailure),
                 "the call could not be sent to the I2C driver (%i)", result);
        return __TransferDriverFailed;
    }

    result = gracht_client_await_timeout(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC, __ANSWER_LIMIT_MS);
    if (result != 0) {
        // The driver may still write into the buffer. The read ends here, so
        // the buffer is not used again.
        error = errno;
        RequestAbandon(&msg.base, "EDID transfer");
        snprintf(reader->LastFailure, sizeof(reader->LastFailure),
                 "no answer of the I2C driver, the wait of at most %u ms ended with errno %i",
                 __ANSWER_LIMIT_MS, error);
        return __TransferDriverFailed;
    }
    return __CheckAnswer(reader, &msg.base, messages, messageCount, writeLength);
}

// Checks before each transfer whether the read may go on.
static oserr_t
__CheckGoOn(
    _InOut_ struct __EdidReader* reader)
{
    uint64_t now;
    oserr_t  status;

    if (usched_is_cancelled(reader->CancellationToken)) {
        reader->EndReason = "the module unloads";
        return OS_ECANCELLED;
    }
    status = __Now(&now);
    if (status != OS_EOK) {
        reader->EndReason = "reading the clock failed";
        return status;
    }
    if (now >= reader->Deadline) {
        reader->EndReason = "the time limit of the read has passed";
        return OS_ETIMEOUT;
    }
    return OS_EOK;
}

// Runs the transfer of a block until one goes through, at most
// __TRANSFER_TRIES times.
static oserr_t
__TransferWithTries(
    _InOut_ struct __EdidReader*        reader,
    _In_    uint32_t                    block,
    _InOut_ struct BcmDisplayEdidBlock* tries)
{
    enum __TransferEnd end;
    oserr_t            status;

    for (uint32_t i = 0; i < __TRANSFER_TRIES; i++) {
        status = __CheckGoOn(reader);
        if (status != OS_EOK) {
            return status;
        }

        tries->Transfers++;
        end = __TransferBlock(reader, block);
        if (end == __TransferDone) {
            return OS_EOK;
        }
        if (end == __TransferDriverFailed) {
            reader->EndReason = "the I2C driver failed";
            return OS_EDEVFAULT;
        }
    }
    reader->EndReason = "every try failed";
    return OS_EPROTOCOL;
}

static bool
__AllZero(
    _In_ const uint8_t* bytes)
{
    for (uint32_t i = 0; i < EDID_BLOCK_BYTES; i++) {
        if (bytes[i] != 0) {
            return false;
        }
    }
    return true;
}

static void
__LogBytes(
    _In_ uint32_t       block,
    _In_ const uint8_t* bytes)
{
    char text[__BYTES_PER_LINE * 3U + 1U];

    for (uint32_t offset = 0; offset < EDID_BLOCK_BYTES; offset += __BYTES_PER_LINE) {
        for (uint32_t i = 0; i < __BYTES_PER_LINE; i++) {
            snprintf(&text[i * 3U], sizeof(text) - i * 3U, " %02x", bytes[offset + i]);
        }
        NOTICE("bcm-display: EDID block %u, 0x%02x:%s", block, offset, text);
    }
}

static void
__LogBlock(
    _In_ uint32_t                          block,
    _In_ const struct BcmDisplayEdidBlock* tries,
    _In_ const uint8_t*                    bytes)
{
    if (tries->Check == EdidBlockOk) {
        NOTICE("bcm-display: EDID block %u: good, %u reads, %u transfers", block, tries->Reads, tries->Transfers);
    } else {
        WARNING("bcm-display: EDID block %u: %s, %u reads, %u transfers",
                block, EdidBlockCheckText(tries->Check), tries->Reads, tries->Transfers);
    }
    if (tries->Transfers != tries->Reads) {
        WARNING("bcm-display: EDID block %u: the last failed transfer: %s", block, tries->LastFailure);
    }
    __LogBytes(block, bytes);
}

void
BcmDisplayEdidLog(
    _In_ const struct BcmDisplayEdidReport* report,
    _In_ const uint8_t                      blocks[EDID_MAX_BLOCKS * EDID_BLOCK_BYTES])
{
    NOTICE("bcm-display: EDID through I2C controller %u, driver %u: %u blocks arrived",
           report->ControllerId, report->ControllerDriver, report->BlockCount);
    for (uint32_t i = 0; i < report->BlockCount; i++) {
        __LogBlock(i, &report->Blocks[i], &blocks[i * EDID_BLOCK_BYTES]);
    }
    if (report->AnnouncedBlocks > EDID_MAX_BLOCKS) {
        WARNING("bcm-display: the monitor announces %u EDID blocks, only the first %u are read",
                report->AnnouncedBlocks, EDID_MAX_BLOCKS);
    }
}

// Reads a block until its content is good, at most __BLOCK_READS times.
// OS_EOK says that bytes holds the block as it was read last, and the report
// what the EDID library says about it. A failure ends the whole read.
// blockCountOut is only written for block 0, which must have it. The later
// blocks pass NULL.
static oserr_t
__ReadBlock(
    _InOut_   struct __EdidReader*         reader,
    _In_      uint32_t                     block,
    _Out_     uint8_t*                     bytes,
    _Out_Opt_ uint32_t*                    blockCountOut,
    _InOut_   struct BcmDisplayEdidReport* report)
{
    struct BcmDisplayEdidBlock* tries = &report->Blocks[block];
    enum EdidBlockCheck         check;
    oserr_t                     status;

    do {
        status = __TransferWithTries(reader, block, tries);
        if (status != OS_EOK) {
            WARNING("bcm-display: EDID block %u: not read (%u): %s, %u reads, %u transfers, last failure: %s",
                    block, status, reader->EndReason, tries->Reads, tries->Transfers,
                    reader->LastFailure[0] != '\0' ? reader->LastFailure : "none");
            return status;
        }

        tries->Reads++;
        memcpy(bytes, SHMBuffer(&reader->Buffer), EDID_BLOCK_BYTES);
        check = block == 0 ? EdidCheckBaseBlock(bytes, blockCountOut) : EdidCheckExtensionBlock(bytes);

        // Linux does not read a block 0 of zeros again.
        if (block == 0 && tries->Reads == 1U && __AllZero(bytes)) {
            break;
        }
    } while (check != EdidBlockOk && tries->Reads < __BLOCK_READS);

    tries->Check = check;
    memcpy(tries->LastFailure, reader->LastFailure, sizeof(tries->LastFailure));
    report->BlockCount++;
    return OS_EOK;
}

// Reads block 0 and the blocks it announces. The library limits their number to
// EDID_MAX_BLOCKS.
static oserr_t
__ReadBlocks(
    _InOut_ struct __EdidReader*         reader,
    _Out_   uint8_t*                     blocks,
    _Out_   uint32_t*                    blockCountOut,
    _InOut_ struct BcmDisplayEdidReport* report)
{
    uint32_t blockCount = 0;
    oserr_t  status;

    status = __ReadBlock(reader, 0U, blocks, &blockCount, report);
    if (status != OS_EOK) {
        return status;
    }
    if (report->Blocks[0].Check != EdidBlockOk) {
        return OS_EPROTOCOL;
    }
    report->AnnouncedBlocks = 1U + blocks[__EXTENSION_COUNT_OFFSET];

    // A block that stays damaged is kept. The parser knows which ones it may
    // use.
    for (uint32_t block = 1U; block < blockCount; block++) {
        status = __ReadBlock(reader, block, &blocks[block * EDID_BLOCK_BYTES], NULL, report);
        if (status != OS_EOK) {
            return status;
        }
    }
    *blockCountOut = blockCount;
    return OS_EOK;
}

oserr_t
BcmDisplayEdidRead(
    _In_  const struct BcmDisplayDevice* device,
    _In_  const void*                    cancellationToken,
    _Out_ uint8_t                        blocks[EDID_MAX_BLOCKS * EDID_BLOCK_BYTES],
    _Out_ uint32_t*                      blockCountOut,
    _Out_ struct BcmDisplayEdidReport*   reportOut)
{
    struct __EdidReader reader = { .CancellationToken = cancellationToken };
    uint64_t            now;
    oserr_t             status;

    memset(reportOut, 0, sizeof(*reportOut));
    status = __FindController(device, &reader);
    if (status != OS_EOK) {
        return status;
    }
    reportOut->ControllerId = reader.ControllerId;
    reportOut->ControllerDriver = reader.ControllerDriver;

    status = __Now(&now);
    if (status != OS_EOK) {
        WARNING("bcm-display: reading the clock failed (%u), the EDID is not read", status);
        return status;
    }
    reader.Deadline = now + (uint64_t)__READ_LIMIT_MS * NSEC_PER_MSEC;

    status = __OpenBuffer(&reader);
    if (status != OS_EOK) {
        return status;
    }
    status = __ReadBlocks(&reader, blocks, blockCountOut, reportOut);
    __CloseBuffer(&reader);
    if (status != OS_EOK) {
        // The blocks that arrived before the failure help to find its cause.
        BcmDisplayEdidLog(reportOut, blocks);
    }
    return status;
}

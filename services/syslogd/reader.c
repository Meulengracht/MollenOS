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
 * Log Reader
 * - Reads the kernel log and passes each message to the console.
 */

#include <os/memory.h>
#include <os/syslog.h>
#include <os/usched/job.h>
#include <stdlib.h>
#include <string.h>
#include "console/console.h"
#include "reader.h"
#include "screen.h"

// The kernel log has no way to wait for new messages, so the reader checks
// for them at this interval, in microseconds. 25 ms keeps the screen at most
// a frame or two behind the log, while an idle reader wakes 40 times a second.
#define __LOG_READER_POLL_US (25 * 1000)

/**
 * @brief Whether LogReaderStart has queued the job.
 */
enum __ReaderState {
    __READER_NOT_STARTED,
    __READER_STARTED
};

static enum __ReaderState g_readerState = __READER_NOT_STARTED;

/**
 * @brief Checks that a record fits inside the bytes that were read, and that
 * its Size and Length agree with each other.
 *
 * @param offset    Offset of the record in the buffer.
 * @param bytesRead Number of valid bytes in the buffer.
 * @param record    The record at offset. Only read when its header fits.
 */
int
LogReaderRecordIsValid(
    _In_ size_t                     offset,
    _In_ size_t                     bytesRead,
    _In_ const OSKernelLogRecord_t* record)
{
    size_t available = bytesRead - offset;

    if (available < sizeof(OSKernelLogRecord_t)) {
        return 0;
    }

    if (record->Length > OSKERNELLOG_MESSAGE_MAX ||
        record->Size < sizeof(OSKernelLogRecord_t) + record->Length ||
        record->Size > available) {
        return 0;
    }
    return 1;
}

oserr_t
LogReaderCreate(
    _In_ LogReader_t* reader)
{
    oserr_t status;

    if (reader == NULL) {
        return OS_EINVALPARAMS;
    }

    reader->NextSequence = 0;
    reader->Pass         = LOG_READER_GOES_ON;
    reader->Buffer       = NULL;

    // The buffer is a mapping of its own, so it starts at a page and shares no page with
    // other data. The kernel only writes to pages that are committed, which
    // MEMORY_COMMIT does here.
    status = MemoryAllocate(
        NULL,
        LOG_READER_BUFFER_SIZE,
        MEMORY_COMMIT | MEMORY_READ | MEMORY_WRITE,
        &reader->Buffer
    );
    if (status != OS_EOK) {
        ERROR("LogReaderCreate: failed to allocate the read buffer: %u", status);
        reader->Buffer = NULL;
        return status;
    }
    return OS_EOK;
}

void
LogReaderDestroy(
    _In_ LogReader_t* reader)
{
    oserr_t status;

    if (reader == NULL || reader->Buffer == NULL) {
        return;
    }

    status = MemoryFree(reader->Buffer, LOG_READER_BUFFER_SIZE);
    if (status != OS_EOK) {
        WARNING("LogReaderDestroy: failed to free the read buffer: %u", status);
    }
    reader->Buffer = NULL;
}

oserr_t
LogReaderStart(void)
{
    LogReader_t* reader;
    oserr_t      status;

    if (g_readerState == __READER_STARTED) {
        return OS_EOK;
    }

    reader = malloc(sizeof(LogReader_t));
    if (reader == NULL) {
        return OS_EOOM;
    }

    status = LogReaderCreate(reader);
    if (status != OS_EOK) {
        free(reader);
        return status;
    }

    // The job frees the reader when it ends.
    if (usched_job_queue(LogReaderJob, reader) == UUID_INVALID) {
        LogReaderDestroy(reader);
        free(reader);
        return OS_EOOM;
    }
    g_readerState = __READER_STARTED;
    return OS_EOK;
}

oserr_t
LogReaderShowNext(
    _In_  LogReader_t* reader,
    _Out_ uint32_t*    recordCount)
{
    OSKernelLogReadResult_t result;
    char                    text[OSKERNELLOG_MESSAGE_MAX + 1];
    size_t                  offset = 0;
    oserr_t                 status;

    *recordCount = 0;
    status = OSKernelLogRead(reader->NextSequence, reader->Buffer, LOG_READER_BUFFER_SIZE, &result);
    if (status != OS_EOK) {
        return status;
    }

    // Move on first, so a malformed record below is not read again.
    reader->NextSequence = result.NextSequence;
    if (result.Dropped != 0 && reader->Pass != LOG_READER_STARTS_AGAIN) {
        ConsoleShowDropped(result.Dropped);
    }
    reader->Pass = LOG_READER_GOES_ON;

    while (offset < result.BytesRead) {
        const OSKernelLogRecord_t* record = (const OSKernelLogRecord_t*)((const uint8_t*)reader->Buffer + offset);

        if (!LogReaderRecordIsValid(offset, result.BytesRead, record)) {
            return OS_EPROTOCOL;
        }

        // The text in a record is not zero terminated.
        memcpy(&text[0], (const uint8_t*)record + sizeof(OSKernelLogRecord_t), record->Length);
        text[record->Length] = '\0';
        ConsoleShowRecord(record, &text[0]);

        offset += record->Size;
        (*recordCount)++;
    }
    return OS_EOK;
}

// Goes back to the oldest message, for an empty text grid. A reader that has read
// nothing yet is there already, and what it misses was never shown.
static void
__StartAgain(
    _In_ LogReader_t* reader)
{
    if (reader->NextSequence != 0) {
        reader->NextSequence = 0;
        reader->Pass         = LOG_READER_STARTS_AGAIN;
    }
}

/**
 * Flow:
 * 1. Take a new target of the console into use. When its text grid is a new
 *    one, start again at the oldest message, so the screen holds the last lines
 *    as if it had always had that size.
 * 2. Read and show the next messages.
 * 3. Draw the rows that changed, and tell the screen output about them. It is
 *    called in every pass, also when nothing was drawn, as it can have rows left
 *    that it could not send to the display before.
 * 4. With no new messages, sleep for the poll interval. Otherwise yield, so
 *    protocol calls on this thread still run while a large backlog is shown,
 *    and read again right away.
 */
void
LogReaderJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    LogReader_t*    reader = argument;
    ConsoleChange_t change;
    uint32_t        recordCount;
    oserr_t         status;

    while (!usched_is_cancelled(cancellationToken)) {
        if (ConsoleUpdateTarget() == CONSOLE_TEXT_EMPTY) {
            __StartAgain(reader);
        }

        status = LogReaderShowNext(reader, &recordCount);
        if (status != OS_EOK) {
            ERROR("LogReaderJob failed to read the kernel log at message %llu: %u",
                  (unsigned long long)reader->NextSequence, status);
            break;
        }

        change = ConsoleDraw();
        ScreenOutputRowsDrawn(&change);

        if (recordCount != 0) {
            usched_job_yield();
            continue;
        }

        if (usched_job_sleep_us(__LOG_READER_POLL_US) != 0) {
            ERROR("LogReaderJob failed to sleep between reads, stopping");
            break;
        }
    }

    LogReaderDestroy(reader);
    free(reader);
}

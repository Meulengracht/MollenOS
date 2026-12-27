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
 * - Reads the kernel log with OSKernelLogRead, from the oldest message on,
 *   and passes each message to the console.
 */

#ifndef __SYSLOGD_READER_H__
#define __SYSLOGD_READER_H__

#include <os/osdefs.h>
#include <os/types/syslog.h>

// Bytes read from the kernel log per call. This is the most the kernel fills
// in one call.
#define LOG_READER_BUFFER_SIZE (16 * 1024)

/**
 * @brief Whether the next read is the first one after a return to the start of the
 * log.
 */
enum LogReaderPass {
    LOG_READER_GOES_ON,
    LOG_READER_STARTS_AGAIN
};

/**
 * @brief Where the reader is in the kernel log.
 * NextSequence is the sequence number of the next message to read. Buffer
 * holds LOG_READER_BUFFER_SIZE bytes and receives the records of one read. It is a
 * mapping of its own, see LogReaderCreate. Pass is set when the log is read again, see
 * LogReaderShowNext.
 */
typedef struct LogReader {
    uint64_t           NextSequence;
    void*              Buffer;
    enum LogReaderPass Pass;
} LogReader_t;

/**
 * @brief Sets up a reader that starts at the oldest message in the log.
 *
 * @return OS_EOK on success, OS_EINVALPARAMS for NULL, or the error of
 *         MemoryAllocate (logged) when the buffer could not be allocated.
 */
__EXTERN oserr_t
LogReaderCreate(
    _In_ LogReader_t* reader);

/**
 * @brief Frees the buffer of a reader.
 */
__EXTERN void
LogReaderDestroy(
    _In_ LogReader_t* reader);

/**
 * @brief Checks one record in a buffer filled by OSKernelLogRead before it is
 * used: the header and all of Size must lie inside the bytes read, Size must
 * cover the header and the text, and the text must not be longer than
 * OSKERNELLOG_MESSAGE_MAX.
 *
 * @param offset    Offset of the record in the buffer.
 * @param bytesRead BytesRead of the read result. Must be at least offset.
 * @param record    The record at offset.
 * @return Nonzero when the record can be used.
 */
__EXTERN int
LogReaderRecordIsValid(
    _In_ size_t                     offset,
    _In_ size_t                     bytesRead,
    _In_ const OSKernelLogRecord_t* record);

/**
 * @brief Reads the next messages from the kernel log and shows them on the
 * console. Messages that were dropped from the log before they could be read
 * are reported with ConsoleShowDropped. The first read after a return to the start
 * reports none: some of the messages that are gone by then were shown before, and
 * nobody knows how many. Does not draw.
 *
 * @param reader      Reader to continue from.
 * @param recordCount Receives the number of messages read. Zero means there
 *                    were no new messages.
 * @return OS_EOK on success, the error from OSKernelLogRead, or OS_EPROTOCOL
 *         when a record in the buffer is malformed. Messages before the
 *         malformed record are still shown, and NextSequence still moves on.
 */
__EXTERN oserr_t
LogReaderShowNext(
    _In_  LogReader_t* reader,
    _Out_ uint32_t*    recordCount);

/**
 * @brief Starts the job that shows the kernel log on the console, from the oldest
 * message on. Call it once the console has its first target. Another call does
 * nothing, as the job goes on when the target changes.
 *
 * @return OS_EOK, also when the job was started before, OS_EOOM, or the error of
 *         LogReaderCreate. The next call tries again after a failure.
 */
__EXTERN oserr_t
LogReaderStart(void);

/**
 * @brief Job that shows new kernel log messages until it is cancelled or a
 * read fails. Queue it with usched_job_queue.
 *
 * @param argument          The LogReader_t to use. The job destroys it and
 *                          frees it with free() when it ends.
 * @param cancellationToken Token of the job.
 */
__EXTERN void
LogReaderJob(
    _In_ void* argument,
    _In_ void* cancellationToken);

#endif //!__SYSLOGD_READER_H__

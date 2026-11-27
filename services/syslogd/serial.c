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
 * Serial Output
 * - See serial.h for what the output does.
 * - Threads: SerialOutputJob runs on a job of its own. SerialOutputPortFound,
 *   SerialOutputPortRemoved and SerialOutputTransmitReady are called from
 *   event handlers, which run on the gracht server loop. Lock protects State,
 *   DeviceId, DriverId and TransmitNotice. Reader is only used by the job.
 * - Calls to the driver are sent on syslogd's gracht client and awaited with
 *   GRACHT_AWAIT_ASYNC, so the server loop can deliver the answer and the
 *   events while the job waits.
 */

#include <errno.h>
#include <gracht/link/vali.h>
#include <internal/_gracht.h>
#include <internal/_utils.h>
#include <os/services/lookup.h>
#include <os/syslog.h>
#include <os/usched/cond.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <os/usched/usched.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "reader.h"
#include "serial.h"

#include <ctt_serial_service_client.h>
#include <sys_device_service_client.h>

// deviced and the driver contract carry protocol IDs in 8 bits, so a serial
// port is reported with the low byte of the contract ID.
#define __SERIAL_PROTOCOL_ID ((uint8_t)(SERVICE_CTT_SERIAL_ID & 0xFF))

// How long the job sleeps when the log has no new messages, in microseconds.
// The same interval as the console reader in reader.c.
#define __SERIAL_POLL_US (25 * 1000)

// Longest wait for the transmit_ready event before a write is tried again,
// in microseconds. The event normally ends the wait early. The limit covers a
// port whose events could not be subscribed to. At 115200 baud the 4 KiB
// transmit buffer of the PL011 driver takes about 360 ms to send.
#define __SERIAL_TRANSMIT_WAIT_US (100 * 1000)

// How long the job waits for a port before it checks for cancellation again,
// in microseconds.
#define __SERIAL_PORT_WAIT_US (1000 * 1000)

// Room for the line that reports dropped messages, with the largest count.
#define __SERIAL_DROPPED_LINE_MAX 96

/**
 * @brief Whether the driver has reported transmit_ready since the last
 * write. A write that the driver takes only part of waits for it.
 */
enum __SerialTransmitNotice {
    __SERIAL_TRANSMIT_PENDING,
    __SERIAL_TRANSMIT_READY
};

/**
 * @brief The serial output. See the file comment for which fields Lock
 * protects. Changed is signalled when State changes and when transmit_ready
 * arrives. DeviceId and DriverId name the port while State is
 * SERIAL_OUTPUT_PRINTING. Reader holds the job's place in the kernel log.
 */
typedef struct __SerialOutput {
    struct usched_mtx           Lock;
    struct usched_cnd           Changed;
    enum SerialOutputState      State;
    uuid_t                      DeviceId;
    uuid_t                      DriverId;
    enum __SerialTransmitNotice TransmitNotice;
    LogReader_t                 Reader;
} __SerialOutput_t;

/**
 * @brief A copy of the port the job writes to, taken under Lock.
 */
typedef struct __SerialPort {
    uuid_t DeviceId;
    uuid_t DriverId;
} __SerialPort_t;

static const char* g_levelNames[] = {
    "trace",
    "debug",
    "warn",
    "error"
};

static __SerialOutput_t g_output;

static const char*
__LevelName(
    _In_ unsigned int level)
{
    if (level >= sizeof(g_levelNames) / sizeof(g_levelNames[0])) {
        return "unknown";
    }
    return g_levelNames[level];
}

static void
__SetState(
    _In_ enum SerialOutputState state)
{
    usched_mtx_lock(&g_output.Lock);
    g_output.State = state;
    usched_cnd_notify_all(&g_output.Changed);
    usched_mtx_unlock(&g_output.Lock);
}

// The caller holds Lock.
static int
__PortInUse(
    _In_ const __SerialPort_t* port)
{
    return g_output.State == SERIAL_OUTPUT_PRINTING && g_output.DeviceId == port->DeviceId;
}

oserr_t
SerialOutputInitialize(void)
{
    memset(&g_output, 0, sizeof(g_output));
    usched_mtx_init(&g_output.Lock, USCHED_MUTEX_PLAIN);
    usched_cnd_init(&g_output.Changed);
    g_output.State          = SERIAL_OUTPUT_STARTING;
    g_output.DeviceId       = UUID_INVALID;
    g_output.DriverId       = UUID_INVALID;
    g_output.TransmitNotice = __SERIAL_TRANSMIT_PENDING;

    // The reader starts at the oldest message in the log.
    return LogReaderCreate(&g_output.Reader);
}

enum SerialOutputState
SerialOutputGetState(void)
{
    enum SerialOutputState state;

    usched_mtx_lock(&g_output.Lock);
    state = g_output.State;
    usched_mtx_unlock(&g_output.Lock);
    return state;
}

size_t
SerialOutputFormatRecord(
    _In_  const OSKernelLogRecord_t* record,
    _In_  const char*                text,
    _Out_ char*                      line,
    _In_  size_t                     lineSize)
{
    char   formatted[SERIAL_OUTPUT_PREFIX_MAX + OSKERNELLOG_MESSAGE_MAX + 2];
    size_t length = 0;

    // formatted has room for the longest prefix and text, so snprintf never
    // cuts off the LF at the end.
    snprintf(
        &formatted[0],
        sizeof(formatted),
        "%09llu [%s-%u-%u] %s\n",
        (unsigned long long)(record->Timestamp / NSEC_PER_MSEC),
        __LevelName(record->Level),
        record->CoreID,
        record->ThreadID,
        text
    );

    // A terminal moves down one row on LF and back to column zero on CR. The
    // kernel sends CR LF for each LF too, see SerialPutCharacter.
    for (size_t i = 0; formatted[i] != '\0'; i++) {
        if (formatted[i] == '\n') {
            if (length + 2 > lineSize) {
                break;
            }
            line[length++] = '\r';
        } else if (length + 1 > lineSize) {
            break;
        }
        line[length++] = formatted[i];
    }
    return length;
}

void
SerialOutputPortFound(
    _In_ uuid_t  deviceId,
    _In_ uuid_t  driverId,
    _In_ uint8_t protocolId)
{
    enum SerialOutputState state;
    uuid_t                 portInUse;

    if (protocolId != __SERIAL_PROTOCOL_ID) {
        return;
    }

    usched_mtx_lock(&g_output.Lock);
    state     = g_output.State;
    portInUse = g_output.DeviceId;
    if (state == SERIAL_OUTPUT_WAITING) {
        g_output.State          = SERIAL_OUTPUT_PRINTING;
        g_output.DeviceId       = deviceId;
        g_output.DriverId       = driverId;
        g_output.TransmitNotice = __SERIAL_TRANSMIT_PENDING;
        usched_cnd_notify_all(&g_output.Changed);
    }
    usched_mtx_unlock(&g_output.Lock);

    // Log after the lock is released. The line goes into the kernel log, and
    // the job reads it from there.
    if (state == SERIAL_OUTPUT_WAITING) {
        DEBUG("syslogd: printing the log on serial port %u (driver %u)", deviceId, driverId);
    } else if (state == SERIAL_OUTPUT_PRINTING) {
        DEBUG("syslogd: serial port %u is not used, the log is printed on port %u", deviceId, portInUse);
    }
}

void
SerialOutputPortRemoved(
    _In_ uuid_t deviceId)
{
    int removed = 0;

    usched_mtx_lock(&g_output.Lock);
    if (g_output.State == SERIAL_OUTPUT_PRINTING && g_output.DeviceId == deviceId) {
        g_output.State    = SERIAL_OUTPUT_WAITING;
        g_output.DeviceId = UUID_INVALID;
        g_output.DriverId = UUID_INVALID;
        usched_cnd_notify_all(&g_output.Changed);
        removed = 1;
    }
    usched_mtx_unlock(&g_output.Lock);

    if (removed) {
        DEBUG("syslogd: serial port %u was removed, waiting for another port", deviceId);
    }
}

void
SerialOutputTransmitReady(
    _In_ uuid_t deviceId)
{
    usched_mtx_lock(&g_output.Lock);
    if (g_output.State == SERIAL_OUTPUT_PRINTING && g_output.DeviceId == deviceId) {
        g_output.TransmitNotice = __SERIAL_TRANSMIT_READY;
        usched_cnd_notify_all(&g_output.Changed);
    }
    usched_mtx_unlock(&g_output.Lock);
}

/**
 * @brief Reads the log once, without moving the cursor, to learn whether the
 * kernel prints the log to a serial port itself.
 *
 * @param printsOut Receives nonzero when it does.
 * @return OS_EOK, or the error from OSKernelLogRead.
 */
static oserr_t
__KernelPrintsToSerial(
    _Out_ int* printsOut)
{
    OSKernelLogReadResult_t result;
    oserr_t                 status;

    // OS_EBUFFER still fills in the result. It can only happen with a buffer
    // smaller than one record, but the flags are valid either way.
    status = OSKernelLogRead(
        g_output.Reader.NextSequence,
        g_output.Reader.Buffer,
        LOG_READER_BUFFER_SIZE,
        &result
    );
    if (status != OS_EOK && status != OS_EBUFFER) {
        return status;
    }

    *printsOut = (result.Flags & OSKERNELLOG_READ_SERIAL_CONSOLE) != 0;
    return OS_EOK;
}

// Asks deviced to send syslogd its device events, which include new ports.
static oserr_t
__SubscribeToDevices(void)
{
    struct vali_link_message context = VALI_MSG_INIT_HANDLE(OSServiceGetDevice());
    int                      result;

    result = sys_device_subscribe(GetGrachtClient(), &context.base);
    if (result != 0) {
        ERROR("syslogd: subscribing to device events failed: %i", result);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

// Asks deviced for one protocol_device event per serial port it has now.
static oserr_t
__AskForPorts(void)
{
    struct vali_link_message context = VALI_MSG_INIT_HANDLE(OSServiceGetDevice());
    int                      result;

    result = sys_device_get_devices_by_protocol(GetGrachtClient(), &context.base, __SERIAL_PROTOCOL_ID);
    if (result != 0) {
        ERROR("syslogd: asking for the serial ports failed: %i", result);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

/**
 * @brief Asks deviced for the serial ports it has, and for an event for
 * each new one. The answers arrive as protocol_device events, which main.c
 * passes to SerialOutputPortFound.
 *
 * @return OS_EOK, the error from OSServiceWaitForDevice, or OS_EUNKNOWN when
 *         a message could not be sent.
 */
static oserr_t
__FindPorts(void)
{
    oserr_t status;

    // deviced may start after syslogd. This job has nothing else to do until
    // then, so it waits without a limit.
    status = OSServiceWaitForDevice(0);
    if (status != OS_EOK) {
        ERROR("syslogd: waiting for the device service failed: %u", status);
        return status;
    }

    // Subscribe before asking for the ports, so a port that registers
    // between the two calls is still reported.
    status = __SubscribeToDevices();
    if (status != OS_EOK) {
        return status;
    }
    return __AskForPorts();
}

/**
 * @brief Waits until a port is in use, or the job is cancelled.
 *
 * @param cancellationToken Token of the job.
 * @param portOut Receives the port.
 * @return OS_EOK, OS_ECANCELLED, or OS_EUNKNOWN when the clock could not be
 *         read or the wait failed.
 */
static oserr_t
__WaitForPort(
    _In_  void*           cancellationToken,
    _Out_ __SerialPort_t* portOut)
{
    struct timespec until;

    usched_mtx_lock(&g_output.Lock);
    while (g_output.State == SERIAL_OUTPUT_WAITING) {
        if (usched_is_cancelled(cancellationToken)) {
            usched_mtx_unlock(&g_output.Lock);
            return OS_ECANCELLED;
        }

        if (usched_deadline_after_us(__SERIAL_PORT_WAIT_US, &until) != 0) {
            usched_mtx_unlock(&g_output.Lock);
            ERROR("syslogd: reading the clock for the serial port wait failed: errno %i", errno);
            return OS_EUNKNOWN;
        }

        // A timeout only means it is time to check for cancellation.
        if (usched_cnd_timedwait(&g_output.Changed, &g_output.Lock, &until) != 0 && errno != ETIME) {
            usched_mtx_unlock(&g_output.Lock);
            ERROR("syslogd: waiting for a serial port failed: errno %i", errno);
            return OS_EUNKNOWN;
        }
    }

    portOut->DeviceId = g_output.DeviceId;
    portOut->DriverId = g_output.DriverId;
    usched_mtx_unlock(&g_output.Lock);
    return OS_EOK;
}

/**
 * @brief Asks the driver to send the transmit_ready event of the port to
 * syslogd.
 *
 * @param port Port in use.
 * @return OS_EOK when syslogd gets the events, OS_EUNKNOWN or OS_EPROTOCOL
 *         when the call failed, or the error the driver answered.
 */
static oserr_t
__SubscribeToPort(
    _In_ const __SerialPort_t* port)
{
    struct vali_link_message context = VALI_MSG_INIT_HANDLE(port->DriverId);
    oserr_t                  result;
    oserr_t                  status;

    if (ctt_serial_subscribe_port(GetGrachtClient(), &context.base, port->DeviceId) != 0) {
        return OS_EUNKNOWN;
    }

    status = __GrachtAwaitCompleted(GetGrachtClient(), &context.base, GRACHT_AWAIT_ASYNC);
    if (status != OS_EOK) {
        return status;
    }

    if (ctt_serial_subscribe_port_result(GetGrachtClient(), &context.base, &result) != 0) {
        return OS_EPROTOCOL;
    }

    // OS_EEXISTS: syslogd is already on the list from an earlier time.
    if (result == OS_EEXISTS) {
        return OS_EOK;
    }
    return result;
}

/**
 * @brief Queues bytes in the driver's transmit buffer.
 *
 * @param port Port in use.
 * @param data Bytes to send.
 * @param length Number of bytes, at most CTT_SERIAL_LIMIT_TRANSFER_BYTES.
 * @param writtenOut Receives how many bytes the driver took.
 * @return OS_EOK, OS_EUNKNOWN or OS_EPROTOCOL when the call failed, or the
 *         error the driver answered.
 */
static oserr_t
__WriteChunk(
    _In_  const __SerialPort_t* port,
    _In_  const char*           data,
    _In_  size_t                length,
    _Out_ size_t*               writtenOut)
{
    struct vali_link_message context = VALI_MSG_INIT_HANDLE(port->DriverId);
    oserr_t                  result;
    oserr_t                  status;
    uint32_t                 written;

    if (ctt_serial_write(GetGrachtClient(), &context.base, port->DeviceId, (const uint8_t*)data, (uint32_t)length) != 0) {
        return OS_EUNKNOWN;
    }

    status = __GrachtAwaitCompleted(GetGrachtClient(), &context.base, GRACHT_AWAIT_ASYNC);
    if (status != OS_EOK) {
        return status;
    }

    if (ctt_serial_write_result(GetGrachtClient(), &context.base, &result, &written) != 0) {
        return OS_EPROTOCOL;
    }

    if (result != OS_EOK) {
        return result;
    }

    // A driver that claims to have taken more than it was given is broken.
    if (written > length) {
        return OS_EPROTOCOL;
    }

    *writtenOut = written;
    return OS_EOK;
}

/**
 * @brief Waits until the driver reports transmit_ready, or at most
 * __SERIAL_TRANSMIT_WAIT_US. A timeout is not an error, the caller writes
 * again either way.
 *
 * @param port Port in use.
 * @return OS_EOK, OS_ENOENT when the port is no longer in use, or
 *         OS_EUNKNOWN when the clock could not be read or the wait failed.
 */
static oserr_t
__WaitForTransmitReady(
    _In_ const __SerialPort_t* port)
{
    struct timespec until;
    oserr_t         status = OS_EOK;

    if (usched_deadline_after_us(__SERIAL_TRANSMIT_WAIT_US, &until) != 0) {
        ERROR("syslogd: reading the clock for the transmit wait failed: errno %i", errno);
        return OS_EUNKNOWN;
    }

    usched_mtx_lock(&g_output.Lock);
    while (g_output.TransmitNotice == __SERIAL_TRANSMIT_PENDING && __PortInUse(port)) {
        if (usched_cnd_timedwait(&g_output.Changed, &g_output.Lock, &until) != 0) {
            if (errno != ETIME) {
                ERROR("syslogd: waiting for transmit_ready failed: errno %i", errno);
                status = OS_EUNKNOWN;
            }
            break;
        }
    }

    if (status == OS_EOK && !__PortInUse(port)) {
        status = OS_ENOENT;
    }
    usched_mtx_unlock(&g_output.Lock);
    return status;
}

/**
 * @brief Writes all of text to the port. The driver may take only part of a
 * write when its transmit buffer is nearly full. The rest is written again
 * once the driver reports transmit_ready.
 *
 * @param port Port in use.
 * @param text Bytes to send.
 * @param length Number of bytes.
 * @param cancellationToken Token of the job.
 * @return OS_EOK when every byte was taken, OS_ECANCELLED, or the error of
 *         the write or the wait that failed.
 */
static oserr_t
__WriteText(
    _In_ const __SerialPort_t* port,
    _In_ const char*           text,
    _In_ size_t                length,
    _In_ void*                 cancellationToken)
{
    size_t  offset = 0;
    size_t  chunk;
    size_t  written;
    oserr_t status;

    while (offset < length) {
        if (usched_is_cancelled(cancellationToken)) {
            return OS_ECANCELLED;
        }

        chunk = length - offset;
        if (chunk > CTT_SERIAL_LIMIT_TRANSFER_BYTES) {
            chunk = CTT_SERIAL_LIMIT_TRANSFER_BYTES;
        }

        // Clear the notice before writing. The driver sends transmit_ready
        // only after a write it took part of, so the event for this write can
        // not arrive before the notice is cleared, and is not missed.
        usched_mtx_lock(&g_output.Lock);
        g_output.TransmitNotice = __SERIAL_TRANSMIT_PENDING;
        usched_mtx_unlock(&g_output.Lock);

        status = __WriteChunk(port, &text[offset], chunk, &written);
        if (status != OS_EOK) {
            return status;
        }

        offset += written;
        if (written < chunk) {
            status = __WaitForTransmitReady(port);
            if (status != OS_EOK) {
                return status;
            }
        }
    }
    return OS_EOK;
}

/**
 * @brief Counts the bytes at the start of a read that hold valid records.
 * The kernel never hands out a malformed record, so a count below BytesRead
 * means a kernel bug. The records after the first bad one are not used.
 *
 * @param result Result of the read. The records are in Reader.Buffer.
 * @return Bytes of valid records, at most result->BytesRead.
 */
static size_t
__CountValidBytes(
    _In_ const OSKernelLogReadResult_t* result)
{
    size_t offset = 0;

    while (offset < result->BytesRead) {
        const OSKernelLogRecord_t* record = (const OSKernelLogRecord_t*)((const uint8_t*)g_output.Reader.Buffer + offset);

        if (!LogReaderRecordIsValid(offset, result->BytesRead, record)) {
            break;
        }
        offset += record->Size;
    }
    return offset;
}

/**
 * @brief Prints the messages of one read on the port, and moves the cursor
 * past each message once all of its line was taken. When a write fails, the
 * cursor stays at that message, so it is printed again on the next port.
 * Once every message is printed, the cursor moves to result->NextSequence.
 *
 * @param port Port in use.
 * @param result Result of the read. The records are in Reader.Buffer.
 * @param validBytes Bytes of valid records, from __CountValidBytes. Only
 *        these are printed.
 * @param cancellationToken Token of the job.
 * @return OS_EOK, or the error from __WriteText.
 */
static oserr_t
__PrintRecords(
    _In_ const __SerialPort_t*          port,
    _In_ const OSKernelLogReadResult_t* result,
    _In_ size_t                         validBytes,
    _In_ void*                          cancellationToken)
{
    char    text[OSKERNELLOG_MESSAGE_MAX + 1];
    char    line[SERIAL_OUTPUT_LINE_MAX];
    size_t  offset = 0;
    size_t  length;
    oserr_t status;

    if (result->Dropped != 0) {
        // The line always fits, the largest count has 20 digits.
        snprintf(
            &line[0],
            __SERIAL_DROPPED_LINE_MAX,
            "[syslogd] %llu messages were dropped before they were printed\r\n",
            (unsigned long long)result->Dropped
        );
        length = strlen(&line[0]);
        status = __WriteText(port, &line[0], length, cancellationToken);
        if (status != OS_EOK) {
            return status;
        }
    }

    while (offset < validBytes) {
        const OSKernelLogRecord_t* record = (const OSKernelLogRecord_t*)((const uint8_t*)g_output.Reader.Buffer + offset);

        // The text in a record is not zero terminated.
        memcpy(&text[0], (const uint8_t*)record + sizeof(OSKernelLogRecord_t), record->Length);
        text[record->Length] = '\0';

        length = SerialOutputFormatRecord(record, &text[0], &line[0], sizeof(line));
        status = __WriteText(port, &line[0], length, cancellationToken);
        if (status != OS_EOK) {
            return status;
        }

        g_output.Reader.NextSequence = record->Sequence + 1;
        offset += record->Size;
    }

    // A read with a malformed record is skipped past as a whole, the same
    // way the console reader does.
    g_output.Reader.NextSequence = result->NextSequence;
    return OS_EOK;
}

/**
 * @brief Stops using a port whose write failed. The output waits for another
 * port. Nothing changes when the port was removed in the meantime.
 */
static void
__DropPort(
    _In_ const __SerialPort_t* port,
    _In_ oserr_t               reason)
{
    usched_mtx_lock(&g_output.Lock);
    if (__PortInUse(port)) {
        g_output.State    = SERIAL_OUTPUT_WAITING;
        g_output.DeviceId = UUID_INVALID;
        g_output.DriverId = UUID_INVALID;
        usched_cnd_notify_all(&g_output.Changed);
    }
    usched_mtx_unlock(&g_output.Lock);

    WARNING("syslogd: writing the log to serial port %u failed: %u, waiting for another port",
            port->DeviceId, reason);
}

/**
 * @brief Prints the log on the port in use until the job is cancelled or
 * reading the log fails. A port whose write fails is dropped, and the loop
 * waits for another one.
 */
static void
__PrintLoop(
    _In_ void* cancellationToken)
{
    OSKernelLogReadResult_t result;
    __SerialPort_t          port;
    uuid_t                  subscribedDevice = UUID_INVALID;
    size_t                  validBytes;
    oserr_t                 status;

    while (!usched_is_cancelled(cancellationToken)) {
        status = __WaitForPort(cancellationToken, &port);
        if (status != OS_EOK) {
            return;
        }

        // Without the events, every wait for room in the transmit buffer
        // takes the full __SERIAL_TRANSMIT_WAIT_US. Printing still works.
        if (port.DeviceId != subscribedDevice) {
            subscribedDevice = port.DeviceId;
            status = __SubscribeToPort(&port);
            if (status != OS_EOK) {
                WARNING("syslogd: serial port %u sends no transmit events (%u), writes are retried every %u ms",
                        port.DeviceId, status, (unsigned int)(__SERIAL_TRANSMIT_WAIT_US / 1000));
            }
        }

        status = OSKernelLogRead(
            g_output.Reader.NextSequence,
            g_output.Reader.Buffer,
            LOG_READER_BUFFER_SIZE,
            &result
        );
        if (status != OS_EOK) {
            ERROR("syslogd: reading the kernel log at message %llu failed: %u, the serial output stops",
                  (unsigned long long)g_output.Reader.NextSequence, status);
            return;
        }

        if (result.BytesRead == 0 && result.Dropped == 0) {
            if (usched_job_sleep_us(__SERIAL_POLL_US) != 0) {
                ERROR("syslogd: the serial output failed to sleep between reads, it stops");
                return;
            }
            continue;
        }

        validBytes = __CountValidBytes(&result);
        status = __PrintRecords(&port, &result, validBytes, cancellationToken);
        if (status == OS_ECANCELLED) {
            return;
        } else if (status != OS_EOK) {
            __DropPort(&port, status);
        } else if (validBytes != result.BytesRead) {
            ERROR("syslogd: the kernel log gave a malformed message, messages before %llu are skipped",
                  (unsigned long long)g_output.Reader.NextSequence);
        }
        usched_job_yield();
    }
}

void
SerialOutputJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    oserr_t status;
    int     kernelPrints;

    (void)argument;

    status = __KernelPrintsToSerial(&kernelPrints);
    if (status != OS_EOK) {
        ERROR("syslogd: reading the kernel log failed: %u, the log is not printed on serial", status);
        __SetState(SERIAL_OUTPUT_STOPPED);
        LogReaderDestroy(&g_output.Reader);
        return;
    }

    if (kernelPrints) {
        DEBUG("syslogd: the kernel prints the log on its own serial port, the serial output is not used");
        __SetState(SERIAL_OUTPUT_KERNEL_CONSOLE);
        LogReaderDestroy(&g_output.Reader);
        return;
    }

    // Wait for ports before asking for them, so the first port reported is
    // taken into use.
    __SetState(SERIAL_OUTPUT_WAITING);
    status = __FindPorts();
    if (status == OS_EOK) {
        __PrintLoop(cancellationToken);
    } else {
        ERROR("syslogd: finding serial ports failed: %u, the log is not printed on serial", status);
    }

    // Events may still arrive. They find the output stopped and do nothing.
    __SetState(SERIAL_OUTPUT_STOPPED);
    LogReaderDestroy(&g_output.Reader);
}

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
 * - Prints the kernel log on a serial port through the driver of the port
 *   (the serial contract). Used when the kernel has no serial console of
 *   its own, which is the case on BCM2712 boards. There the port is RP1
 *   UART0 on GPIO 14 and 15, run by the PL011 driver.
 * - The output reads the kernel log with a cursor of its own. A slow port
 *   never holds back the console on the framebuffer.
 * - The kernel keeps every message until it is read, so the lines logged
 *   before the port exists are printed once it shows up, from the oldest
 *   message on. Messages the kernel dropped before that are reported with
 *   one line.
 */

#ifndef __SYSLOGD_SERIAL_H__
#define __SYSLOGD_SERIAL_H__

#include <os/osdefs.h>
#include <os/types/syslog.h>

/**
 * @brief Where the serial output is in its life.
 */
enum SerialOutputState {
    // The job has not yet checked whether the kernel prints to serial.
    SERIAL_OUTPUT_STARTING,
    // The kernel prints the log to a serial port of its own. The output does
    // nothing, so lines are not printed twice.
    SERIAL_OUTPUT_KERNEL_CONSOLE,
    // Waiting for deviced to report a serial port.
    SERIAL_OUTPUT_WAITING,
    // A port is in use. Lines are written to it.
    SERIAL_OUTPUT_PRINTING,
    // The job has ended. Nothing is printed anymore.
    SERIAL_OUTPUT_STOPPED
};

/**
 * @brief Sets up the serial output. Call once, before the protocols of
 * syslogd's client can deliver events, and before SerialOutputJob.
 *
 * @return OS_EOK, or OS_EOOM when the read buffer could not be allocated.
 */
__EXTERN oserr_t
SerialOutputInitialize(void);

/**
 * @brief Job that prints the kernel log on a serial port until it is
 * cancelled. Queue it with usched_job_queue after SerialOutputInitialize.
 *
 * Flow:
 * 1. Read the log once to learn whether the kernel prints to serial itself.
 *    If it does, the job ends here.
 * 2. Ask deviced for serial ports, and for events about new ones.
 * 3. Wait for a port, then print the log on it from the oldest message on.
 *    When a write fails, wait for a port again. The lines that were not
 *    printed are printed on the next port.
 *
 * @param argument Not used.
 * @param cancellationToken Token of the job.
 */
__EXTERN void
SerialOutputJob(
    _In_ void* argument,
    _In_ void* cancellationToken);

/**
 * @brief Takes a serial port reported by deviced into use. Only the first
 * port is used. Ports reported while one is in use are ignored, and so are
 * devices of other protocols. Called by the sys_device protocol_device event
 * handler.
 *
 * @param deviceId Device of the port.
 * @param driverId Driver that runs the port.
 * @param protocolId Protocol ID of the event, the service ID of the contract
 *                   the device serves (SERVICE_CTT_SERIAL_ID for a serial port).
 */
__EXTERN void
SerialOutputPortFound(
    _In_ uuid_t   deviceId,
    _In_ uuid_t   driverId,
    _In_ uint16_t protocolId);

/**
 * @brief Stops using a port that was removed. The output waits for another
 * port. Does nothing when deviceId is not the port in use.
 *
 * @param deviceId Device that was removed.
 */
__EXTERN void
SerialOutputPortRemoved(
    _In_ uuid_t deviceId);

/**
 * @brief Wakes a write that waits for room in the driver's transmit buffer.
 * Called by the transmit_ready event handler of the serial contract.
 *
 * @param deviceId Device the event is about.
 */
__EXTERN void
SerialOutputTransmitReady(
    _In_ uuid_t deviceId);

/**
 * @brief Returns the state of the serial output.
 */
__EXTERN enum SerialOutputState
SerialOutputGetState(void);

/**
 * @brief Formats one log message as a line for a serial terminal:
 * "<milliseconds> [<level>-<core>-<thread>] <text>" followed by CR LF. This
 * is the format the kernel prints. Every LF in the text becomes CR LF, so a
 * terminal starts each line at column zero.
 *
 * @param record Header of the message.
 * @param text Zero terminated message text.
 * @param line Receives the line. It is not zero terminated.
 * @param lineSize Size of line in bytes. SERIAL_OUTPUT_LINE_MAX always fits
 *        the longest message. A shorter buffer cuts the line off.
 * @return Number of bytes written to line.
 */
__EXTERN size_t
SerialOutputFormatRecord(
    _In_  const OSKernelLogRecord_t* record,
    _In_  const char*                text,
    _Out_ char*                      line,
    _In_  size_t                     lineSize);

// Room for the timestamp and the "[level-core-thread] " prefix of a line.
#define SERIAL_OUTPUT_PREFIX_MAX 64

// Longest line SerialOutputFormatRecord makes: every character of the
// prefix and the text may be an LF that turns into two bytes.
#define SERIAL_OUTPUT_LINE_MAX (2 * (SERIAL_OUTPUT_PREFIX_MAX + OSKERNELLOG_MESSAGE_MAX + 1))

#endif //!__SYSLOGD_SERIAL_H__

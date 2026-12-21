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
 * Syslog Service
 * - Shows the kernel log on the boot framebuffer. The kernel itself only
 *   prints to serial and never draws on the screen.
 * - Prints the kernel log on a serial port through the port's driver, when
 *   the kernel has no serial console of its own. See serial.h.
 * - Messages are not sent to this service. Programs write them to the kernel
 *   log, and a reader job reads them from there.
 * - On systems without a 32 bit framebuffer nothing is drawn. The serial
 *   output and the protocol calls work either way.
 * - The sys_device and serial contract events below run on the gracht
 *   server loop. They only hand the event to serial.c.
 */

#include <ddk/service.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <os/syslog.h>
#include <os/usched/job.h>
#include <errno.h>
#include <stdlib.h>

#include "console/console.h"
#include "reader.h"
#include "serial.h"

#include <ctt_serial_service_client.h>
#include <sys_device_service_client.h>
#include <sys_log_service_server.h>

static oserr_t
__StartReader(void)
{
    LogReader_t* reader;
    oserr_t      status;

    reader = malloc(sizeof(LogReader_t));
    if (reader == NULL) {
        return OS_EOOM;
    }

    status = LogReaderCreate(reader);
    if (status != OS_EOK) {
        free(reader);
        return status;
    }

    // The job owns the reader from here and frees it when it ends.
    if (usched_job_queue(LogReaderJob, reader) == UUID_INVALID) {
        LogReaderDestroy(reader);
        free(reader);
        return OS_EOOM;
    }
    return OS_EOK;
}

// Starts the job that prints the log on a serial port. It decides on its own
// whether the kernel already prints to serial, see SerialOutputJob.
static oserr_t
__StartSerialOutput(void)
{
    oserr_t status;

    status = SerialOutputInitialize();
    if (status != OS_EOK) {
        return status;
    }

    if (usched_job_queue(SerialOutputJob, NULL) == UUID_INVALID) {
        return OS_EOOM;
    }
    return OS_EOK;
}

/**
 * Flow:
 * 1. Prepare the console's lock and state, so an inhibit that comes before
 *    the framebuffer is mapped is kept, and nothing is drawn after it.
 * 2. Register the protocols, so the service answers calls even when there is
 *    nothing to draw on, and gets the events of deviced and serial ports.
 * 3. Start the serial output. It must not depend on the framebuffer, since
 *    boards without one still have a serial port.
 * 4. Map the framebuffer. When this fails, nothing is drawn.
 * 5. Start the reader, which shows the whole kernel log from the oldest
 *    message on, and then keeps up with new ones.
 */
static void
__OnProtocolDevice(
    _In_ gracht_client_t* client,
    _In_ void*            context,
    _In_ const uuid_t     deviceId,
    _In_ const uuid_t     driverId,
    _In_ const uint16_t   protocolId)
{
    _CRT_UNUSED(client);
    _CRT_UNUSED(context);
    SerialOutputPortFound(deviceId, driverId, protocolId);
}

static void
__OnDeviceUpdate(
    _In_ gracht_client_t* client,
    _In_ void*            context,
    _In_ const uuid_t     deviceId,
    _In_ const uint8_t    connected)
{
    _CRT_UNUSED(client);
    _CRT_UNUSED(context);
    if (!connected) {
        SerialOutputPortRemoved(deviceId);
    }
}

static void
__OnTransmitReady(
    _In_ gracht_client_t* client,
    _In_ void*            context,
    _In_ const uuid_t     deviceId)
{
    _CRT_UNUSED(client);
    _CRT_UNUSED(context);
    SerialOutputTransmitReady(deviceId);
}

// The events of the device service: serial ports that appear and leave.
static const struct sys_device_client_events g_deviceEvents = {
    .protocol_device = __OnProtocolDevice,
    .device_update   = __OnDeviceUpdate
};

// The events of the serial ports. The log is only sent, so received bytes are
// left for other clients of the port to read, and data_received has no handler.
static const struct ctt_serial_client_events g_serialEvents = {
    .transmit_ready = __OnTransmitReady
};

void ServiceInitialize(
    _In_ struct ServiceStartupOptions* startupOptions)
{
    oserr_t status;
    int     result;

    // The console's lock must be ready before the first inhibit can arrive.
    ConsoleStartup();

    result = gracht_server_register_protocol(startupOptions->Server, &sys_log_server_protocol);
    if (result != 0) {
        ERROR("syslogd: failed to register the syslog protocol: %i", result);
    }

    // The event protocols must be registered before the serial output asks
    // deviced for ports, or the events are dropped.
    result = sys_device_client_register(GetGrachtClient(), &g_deviceEvents);
    if (result != 0) {
        ERROR("syslogd: failed to register the device protocol: %i", errno);
    }
    
    result = ctt_serial_client_register(GetGrachtClient(), &g_serialEvents);
    if (result != 0) {
        ERROR("syslogd: failed to register the serial protocol: %i", errno);
    }

    status = __StartSerialOutput();
    if (status != OS_EOK) {
        ERROR("syslogd: failed to start the serial output: %u", status);
    }

    status = ConsoleInitialize();
    if (status == OS_ENOTSUPPORTED) {
        DEBUG("syslogd: no 16 or 32 bit boot framebuffer, the log is not drawn");
        return;
    } else if (status != OS_EOK) {
        ERROR("syslogd: failed to set up the console: %u", status);
        return;
    }

    status = __StartReader();
    if (status != OS_EOK) {
        ERROR("syslogd: failed to start the log reader: %u", status);
    }
}

// Boot progress reporting is part of the protocol, but there is no splash
// screen to show it on yet.
void sys_log_report_stage_invocation(struct gracht_message* message, const char* stage, const int steps)
{
    _CRT_UNUSED(message);
    _CRT_UNUSED(stage);
    _CRT_UNUSED(steps);
}

void sys_log_report_progress_invocation(struct gracht_message* message, const char* progress)
{
    _CRT_UNUSED(message);
    _CRT_UNUSED(progress);
}

// The answer is sent only after ConsoleInhibit returned, which is after a
// running draw ended. The caller may then use the screen.
void sys_log_inhibit_invocation(struct gracht_message* message)
{
    int result;

    ConsoleInhibit();
    result = sys_log_inhibit_response(message, OS_EOK);
    if (result != 0) {
        ERROR("syslogd: failed to answer an inhibit: %i", result);
    }
}

void sys_log_uninhibit_invocation(struct gracht_message* message)
{
    _CRT_UNUSED(message);
    ConsoleUninhibit();
}

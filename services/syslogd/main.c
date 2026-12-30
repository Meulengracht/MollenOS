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
 * - Shows the kernel log on the boot framebuffer, and on an image of the display
 *   driver once one runs. See screen.h. The kernel itself only prints to serial
 *   and never draws on the screen.
 * - Prints the kernel log on a serial port through the port's driver, when
 *   the kernel has no serial console of its own. See serial.h.
 * - Messages are not sent to this service. Programs write them to the kernel
 *   log, and a reader job reads them from there.
 * - On systems without a 16 or 32 bit framebuffer nothing is drawn until a
 *   display driver runs. The serial output and the protocol calls work either
 *   way.
 * - The sys_device, serial and display contract events below run on the gracht
 *   server loop. They only hand the event to serial.c or screen.c.
 */

#include <ddk/service/service.h>
#include <ddk/service/caller.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <os/syslog.h>
#include <os/types/capabilities.h>
#include <os/usched/job.h>
#include <errno.h>

#include "console/console.h"
#include "reader.h"
#include "screen.h"
#include "serial.h"

#include <ctt_display_service_client.h>
#include <ctt_serial_service_client.h>
#include <sys_device_service_client.h>
#include <sys_log_service_server.h>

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

// Starts the job that gives the console an image of a display driver, once there
// is one.
static oserr_t
__StartScreenOutput(void)
{
    if (usched_job_queue(ScreenOutputJob, NULL) == UUID_INVALID) {
        return OS_EOOM;
    }
    return OS_EOK;
}

// Shows the log on the boot framebuffer. Without one the console gets its first
// target from the screen output, or never.
static void
__StartBootConsole(void)
{
    oserr_t status;

    status = ConsoleInitialize();
    if (status == OS_ENOTSUPPORTED) {
        DEBUG("syslogd: no 16 or 32 bit boot framebuffer, the log is not drawn on one");
        return;
    } else if (status != OS_EOK) {
        ERROR("syslogd: failed to set up the console: %u", status);
        return;
    }

    status = LogReaderStart();
    if (status != OS_EOK) {
        ERROR("syslogd: failed to start the log reader: %u", status);
    }
}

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
    ScreenOutputDriverFound(deviceId, driverId, protocolId);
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
        ScreenOutputDeviceRemoved(deviceId);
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

static void
__OnPresented(
    _In_ gracht_client_t*                   client,
    _In_ void*                              context,
    _In_ const uint32_t                     output,
    _In_ const struct ctt_displayobjectref* image,
    _In_ const uint64_t                     sequence,
    _In_ const uint64_t                     time)
{
    _CRT_UNUSED(client);
    _CRT_UNUSED(context);
    _CRT_UNUSED(sequence);
    _CRT_UNUSED(time);
    ScreenOutputPresented(output, image);
}

static void
__OnReleased(
    _In_ gracht_client_t*                   client,
    _In_ void*                              context,
    _In_ const struct ctt_displayobjectref* image)
{
    _CRT_UNUSED(client);
    _CRT_UNUSED(context);
    ScreenOutputReleased(image);
}

static void
__OnOutputChanged(
    _In_ gracht_client_t*                  client,
    _In_ void*                             context,
    _In_ const uint32_t                    output,
    _In_ const enum ctt_displayoutputstate state)
{
    _CRT_UNUSED(client);
    _CRT_UNUSED(context);
    _CRT_UNUSED(state);
    ScreenOutputChanged(output);
}

// The events of the device service: serial ports and displays that appear and
// leave.
static const struct sys_device_client_events g_deviceEvents = {
    .protocol_device = __OnProtocolDevice,
    .device_update   = __OnDeviceUpdate
};

// The events of the serial ports. The log is only sent, so received bytes are
// left for other clients of the port to read, and data_received has no handler.
static const struct ctt_serial_client_events g_serialEvents = {
    .transmit_ready = __OnTransmitReady
};

// The events of the display drivers. render_source_ready only comes to a session
// that controls a display, so it has no handler.
static const struct ctt_display_client_events g_displayEvents = {
    .presented      = __OnPresented,
    .released       = __OnReleased,
    .output_changed = __OnOutputChanged
};

/**
 * Flow:
 * 1. Prepare the locks and states of the console and the screen output, so an
 *    inhibit that comes before the framebuffer is mapped is kept, nothing is drawn
 *    after it, and every event finds them ready.
 * 2. Register the protocols, so the service answers calls even when there is
 *    nothing to draw on, and gets the events of deviced, serial ports and
 *    displays.
 * 3. Start the serial output. It must not depend on the framebuffer, since
 *    boards without one still have a serial port.
 * 4. Map the boot framebuffer, and start the reader, which shows the whole kernel
 *    log from the oldest message on, and then keeps up with new ones. Without a
 *    boot framebuffer nothing is drawn, and the service goes on.
 * 5. Start the screen output last. The boot framebuffer must be the first target
 *    of the console, as an image of a display driver replaces it for good.
 */
void ServiceInitialize(
    _In_ struct ServiceStartupOptions* startupOptions)
{
    oserr_t status;
    int     result;

    // The console's lock must be ready before the first inhibit can arrive.
    ConsoleStartup();
    ScreenOutputInitialize();

    result = gracht_server_register_protocol(startupOptions->Server, &sys_log_server_protocol);
    if (result != 0) {
        ERROR("syslogd: failed to register the syslog protocol: %i", result);
    }

    // The event protocols must be registered before the serial output and the
    // screen output ask deviced for drivers, or the events are dropped.
    result = sys_device_client_register(GetGrachtClient(), &g_deviceEvents);
    if (result != 0) {
        ERROR("syslogd: failed to register the device protocol: %i", errno);
    }
    
    result = ctt_serial_client_register(GetGrachtClient(), &g_serialEvents);
    if (result != 0) {
        ERROR("syslogd: failed to register the serial protocol: %i", errno);
    }

    result = ctt_display_client_register(GetGrachtClient(), &g_displayEvents);
    if (result != 0) {
        ERROR("syslogd: failed to register the display protocol: %i", errno);
    }

    status = __StartSerialOutput();
    if (status != OS_EOK) {
        ERROR("syslogd: failed to start the serial output: %u", status);
    }

    __StartBootConsole();

    status = __StartScreenOutput();
    if (status != OS_EOK) {
        ERROR("syslogd: failed to start the screen output: %u", status);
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

// Tells whether the caller may stop and start the drawing. The kernel captured the
// capabilities of the caller with the message, so it cannot name one it does not
// have. Only the driver of a display has a reason to, and its manifest names the
// capability.
static oserr_t
__CheckInhibitCaller(
    _In_ const struct gracht_message* message,
    _In_ const char*                  name)
{
    if (!ServiceCallerHasCapabilities(
            gracht_server_get_security_context(message),
            CAPABILITY_CONSOLE_INHIBIT)) {
        WARNING("syslogd: a caller without the console-inhibit capability is refused %s", name);
        return OS_EPERMISSIONS;
    }
    return OS_EOK;
}

// The answer is sent only after ConsoleInhibit returned, which is after a
// running draw ended. The caller may then use the screen.
void sys_log_inhibit_invocation(struct gracht_message* message)
{
    oserr_t status;
    int     result;

    status = __CheckInhibitCaller(message, "inhibit");
    if (status == OS_EOK) {
        ConsoleInhibit();
    }
    result = sys_log_inhibit_response(message, status);
    if (result != 0) {
        ERROR("syslogd: failed to answer an inhibit: %i", result);
    }
}

void sys_log_uninhibit_invocation(struct gracht_message* message)
{
    // The call has no answer, so a refusal is only in the log.
    if (__CheckInhibitCaller(message, "uninhibit") != OS_EOK) {
        return;
    }
    ConsoleUninhibit();
}

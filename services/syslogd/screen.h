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
 * Screen Output
 * - Gives the console an image of a display driver to draw on, so the kernel log
 *   is on the screen after a driver took the display from the firmware. Without
 *   such a driver nothing here changes: the console keeps the boot framebuffer.
 * - syslogd is a client of the display contract with the console role
 *   (docs/display-console-design.md). The driver shows the console image while no
 *   other program shows a picture, and says so with two events: presented, the
 *   image is on the screen, and released, it is there no more. The console draws
 *   between the two.
 * - Some displays show a copy of the image. The screen output then names the rows
 *   that were drawn, and the display copies them.
 * - The log on the serial port does not depend on any of this. A driver that does
 *   not answer, refuses or goes away costs the log on the screen only.
 */

#ifndef __SYSLOGD_SCREEN_H__
#define __SYSLOGD_SCREEN_H__

#include <ctt_display_service.h>
#include <os/osdefs.h>
#include "console/console.h"

/**
 * @brief Where the screen output is in its life.
 */
enum ScreenOutputState {
    // The job has not asked deviced for display drivers yet.
    SCREEN_OUTPUT_STARTING,
    // Waiting for deviced to report a display driver.
    SCREEN_OUTPUT_WAITING,
    // A display driver is in use.
    SCREEN_OUTPUT_CONNECTED,
    // The job has ended. No display driver is used anymore.
    SCREEN_OUTPUT_STOPPED
};

/**
 * @brief Sets up the screen output. Call once, before the protocols of syslogd's
 * client can deliver events, and before ScreenOutputJob.
 */
__EXTERN void
ScreenOutputInitialize(void);

/**
 * @brief Job that keeps a console session with a display driver until it is
 * cancelled. Queue it with usched_job_queue after ScreenOutputInitialize.
 *
 * Flow:
 * 1. Ask deviced for display drivers, and for events about new ones.
 * 2. Wait for a driver and open a console session on it.
 * 3. Read the output, choose the mode of the console, make an image of its size
 *    and apply it. Do that again when the output reports a change.
 * 4. When the driver answers a call with an error, keep the session and do step 3
 *    again at the next change of the output. When a call cannot be sent or gets no
 *    answer, drop the session and wait for a driver again.
 *
 * @param argument Not used.
 * @param cancellationToken Token of the job.
 */
__EXTERN void
ScreenOutputJob(
    _In_ void* argument,
    _In_ void* cancellationToken);

/**
 * @brief Takes a display driver reported by deviced into use. Only the first
 * device is used. Another driver of the same device takes the place of the one
 * before. Devices of other protocols are ignored. Called by the sys_device
 * protocol_device event handler.
 *
 * @param deviceId The display device.
 * @param driverId Driver that runs the device.
 * @param protocolId Protocol ID of the event, the service ID of the contract the
 *                   device serves (SERVICE_CTT_DISPLAY_ID for a display).
 */
__EXTERN void
ScreenOutputDriverFound(
    _In_ uuid_t   deviceId,
    _In_ uuid_t   driverId,
    _In_ uint16_t protocolId);

/**
 * @brief Stops using a display device that was removed. Does nothing when
 * deviceId is not the device in use.
 *
 * @param deviceId Device that was removed.
 */
__EXTERN void
ScreenOutputDeviceRemoved(
    _In_ uuid_t deviceId);

/**
 * @brief The image is on the screen. The console draws every row on it, and then
 * every new line. Called by the presented event handler of the display contract.
 */
__EXTERN void
ScreenOutputPresented(
    _In_ uint32_t                           output,
    _In_ const struct ctt_displayobjectref* image);

/**
 * @brief The image is not on the screen anymore. The console stops drawing on it.
 * After a change of the mode this can name the old image while a new one is on
 * the screen, and the console then goes on. Called by the released event handler
 * of the display contract.
 */
__EXTERN void
ScreenOutputReleased(
    _In_ const struct ctt_displayobjectref* image);

/**
 * @brief Tells a display that shows a copy of the console image which rows of it
 * were drawn. Does nothing for a display that shows the image itself, and for an
 * image that is not on the screen.
 *
 * The call to the display has no answer, and no send waits. Rows whose call could
 * not be sent are kept and sent with the next ones. The log reader job calls this in
 * every pass, so they are sent within its poll interval once there is room again.
 *
 * Only the log reader job calls this. The caller must hold no lock.
 *
 * @param change What the last ConsoleDraw drew. It can be nothing.
 */
__EXTERN void
ScreenOutputRowsDrawn(
    _In_ const ConsoleChange_t* change);

/**
 * @brief The output has another list of modes, or its monitor came or went. The
 * job applies the console again. Called by the output_changed event handler of the
 * display contract.
 */
__EXTERN void
ScreenOutputChanged(
    _In_ uint32_t output);

/**
 * @brief Returns the state of the screen output.
 */
__EXTERN enum ScreenOutputState
ScreenOutputGetState(void);

#endif //!__SYSLOGD_SCREEN_H__

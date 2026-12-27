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
 * Console
 * - Shows kernel log messages on the screen. Messages are written to a text
 *   grid, and ConsoleDraw draws the rows that changed.
 * - What the console draws on is its target: the boot framebuffer from
 *   ConsoleInitialize on, or an image of a display driver (ConsoleSetTarget).
 *   Without a target, messages are still written to the text grid.
 * - Only the log reader job calls ConsoleUpdateTarget, ConsoleShow* and
 *   ConsoleDraw. Inhibit and uninhibit come from protocol calls, and the target
 *   changes with the events of a display driver. Both run as other jobs and
 *   maybe on another thread. A lock is held for each draw and for each change of
 *   the state or the target, so a change waits for a draw that is running.
 */

#ifndef __SYSLOGD_CONSOLE_H__
#define __SYSLOGD_CONSOLE_H__

#include <os/osdefs.h>
#include <os/types/syslog.h>
#include <os/types/video.h>
#include "fb.h"

/**
 * @brief What ConsoleUpdateTarget left in the text grid.
 */
enum ConsoleText {
    // The grid still holds the text.
    CONSOLE_TEXT_KEPT,
    // The grid is a new and empty one. The caller must read the log again from
    // its start.
    CONSOLE_TEXT_EMPTY
};

/**
 * @brief What a draw changed. Rows are the pixel rows that were written, and Pixels
 * the target they were written to. Rows.Count is zero, and Pixels NULL, when nothing
 * was drawn.
 */
typedef struct ConsoleChange {
    const void*       Pixels;
    FramebufferRows_t Rows;
} ConsoleChange_t;

/**
 * @brief Prepares the lock and the state of the console. Call it once at
 * startup, before the syslog protocol is registered, so that an inhibit that
 * comes before ConsoleInitialize finds them ready.
 */
__EXTERN void
ConsoleStartup(void);

/**
 * @brief Maps the boot framebuffer and clears it, unless the console is
 * inhibited. Needs the boot-video capability.
 *
 * @return OS_EOK on success, OS_ENOTSUPPORTED when text cannot be drawn in the
 *         boot video mode (nothing is mapped then), or the error
 *         from querying or mapping the framebuffer or allocating the text grid.
 */
__EXTERN oserr_t
ConsoleInitialize(void);

/**
 * @brief Makes mapped pixels the target of the console, in place of the one it
 * had. Every row is drawn on it, also when the console was inhibited: the
 * pixels are on the screen now, so nothing else draws there. The boot
 * framebuffer is never drawn on again after this call.
 *
 * The log reader job takes the target into use, see ConsoleUpdateTarget.
 *
 * @param video  Size and format of the pixels. FramebufferCheckMode must accept
 *               it.
 * @param pixels The mapped pixels. They must stay mapped until
 *               ConsoleDropTarget returned for them.
 */
__EXTERN void
ConsoleSetTarget(
    _In_ const OSBootVideoDescriptor_t* video,
    _In_ void*                          pixels);

/**
 * @brief Stops drawing on pixels for good. Returns after a draw that is running
 * has ended, and the pixels may then be unmapped. Does nothing when the console
 * draws on other pixels by now.
 *
 * @param pixels Pixels that were given to ConsoleSetTarget, or not yet.
 */
__EXTERN void
ConsoleDropTarget(
    _In_ const void* pixels);

/**
 * @brief Takes the target of the last ConsoleSetTarget into use, if there is a
 * new one. A target with room for another number of columns or rows gets a new
 * text grid. When there is no memory for it, the console has no target until the
 * next ConsoleSetTarget.
 *
 * @return CONSOLE_TEXT_EMPTY when the text grid is a new one, otherwise
 *         CONSOLE_TEXT_KEPT.
 */
__EXTERN enum ConsoleText
ConsoleUpdateTarget(void);

/**
 * @brief Writes one message to the console as a line in the format the kernel
 * uses on serial: "<milliseconds> [<level>-<core>-<thread>] <text>". Trace
 * messages are not shown, because they would scroll the screen too fast.
 *
 * @param record Header of the message, as returned by OSKernelLogRead.
 * @param text   Zero terminated message text.
 */
__EXTERN void
ConsoleShowRecord(
    _In_ const OSKernelLogRecord_t* record,
    _In_ const char*                text);

/**
 * @brief Writes a line saying that count messages were dropped from the
 * kernel log before they could be shown.
 */
__EXTERN void
ConsoleShowDropped(
    _In_ uint64_t count);

/**
 * @brief Draws the rows that changed since the last draw. Does nothing while
 * the console is inhibited or has no target. After an uninhibit, and on a new
 * target, it clears the screen and draws every row.
 *
 * @return What was drawn. A target that needs more than the drawing gets that from
 *         the caller, after this call has let go of the lock.
 */
__EXTERN ConsoleChange_t
ConsoleDraw(void);

/**
 * @brief Stops drawing, for example while another program shows something on
 * the screen. Messages are still written to the text grid. Returns after a
 * draw that is running has ended. No draw starts after that until
 * ConsoleUninhibit, or until the console gets a new target. The caller may block
 * for the length of one draw.
 */
__EXTERN void
ConsoleInhibit(void);

/**
 * @brief Starts drawing again. The next ConsoleDraw redraws the whole screen.
 */
__EXTERN void
ConsoleUninhibit(void);

#endif //!__SYSLOGD_CONSOLE_H__

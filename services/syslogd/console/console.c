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
 * - Formats kernel log messages and shows them on the target of the console,
 *   the boot framebuffer or an image of a display driver.
 */

#include <ddk/system/video.h>
#include <os/syslog.h>
#include <os/usched/mutex.h>
#include <stdio.h>
#include "console.h"
#include "fb.h"
#include "text.h"

// Room for the timestamp and the "[level-core-thread] " prefix of a line.
#define __CONSOLE_LINE_PREFIX_MAX 64

// Room for the line that reports dropped messages, with the largest count.
#define __CONSOLE_DROPPED_LINE_MAX 96

// Color of the line that reports dropped messages, as 0xRRGGBB.
#define __CONSOLE_DROPPED_COLOR 0x9B59B6

// SHOWING draws changes. INHIBITED draws nothing. REDRAW is set by an
// uninhibit and makes the next draw clear the screen and draw every row,
// because something else may have drawn on the screen in the meantime.
enum __ConsoleState {
    __CONSOLE_STATE_SHOWING,
    __CONSOLE_STATE_INHIBITED,
    __CONSOLE_STATE_REDRAW
};

/**
 * @brief Whether the console has something to draw on.
 * NONE: Nothing. Messages are only kept.
 * NEW: NextVideo and NextPixels are the target. The log reader job has not taken
 *      them into use yet.
 * READY: Framebuffer is the target.
 */
enum __ConsoleTarget {
    __CONSOLE_TARGET_NONE,
    __CONSOLE_TARGET_NEW,
    __CONSOLE_TARGET_READY
};

/**
 * @brief The console of syslogd. Framebuffer and Grid are only used by the
 * log reader job, and by ConsoleInitialize before that job starts. DrawLock is
 * held for each draw on the framebuffer and for each change of the other fields,
 * so a change waits for a running draw to end.
 *
 * Lock order: DrawLock is the last lock to take. The code that holds it calls no
 * other service and waits for none. A display driver calls inhibit with its own
 * lock held, and its answers need that lock. If syslogd waited for such an answer
 * with DrawLock held, both would wait for each other.
 */
typedef struct __Console {
    Framebuffer_t           Framebuffer;
    TextGrid_t              Grid;
    struct usched_mtx       DrawLock;
    enum __ConsoleState     State;
    enum __ConsoleTarget    Target;
    OSBootVideoDescriptor_t NextVideo;
    void*                   NextPixels;
} __Console_t;

// Names match the ones the kernel prints on serial. Both tables are indexed
// by enum OSSysLogLevel. Colors are 0xRRGGBB.
static const char* g_levelNames[] = {
    "trace",
    "debug",
    "warn",
    "error"
};

static const uint32_t g_levelColors[] = {
    0x99E600,
    0x2ECC71,
    0x9B59B6,
    0xFF392B
};

static __Console_t g_console = { 0 };

void
ConsoleStartup(void)
{
    usched_mtx_init(&g_console.DrawLock, USCHED_MUTEX_PLAIN);
    g_console.State = __CONSOLE_STATE_SHOWING;
}

/**
 * @brief Sets up Framebuffer for a target, and a new Grid when the one there is
 * has another size. After a failure both are as they were.
 *
 * @param textOut Receives what is in the grid. Unchanged on failure.
 */
static oserr_t
__UseTarget(
    _In_  const OSBootVideoDescriptor_t* video,
    _In_  void*                          pixels,
    _Out_ enum ConsoleText*              textOut)
{
    Framebuffer_t framebuffer;
    TextGrid_t    grid;
    oserr_t       status;

    status = FramebufferCreate(&framebuffer, video, pixels);
    if (status != OS_EOK) {
        ERROR("syslogd: setting up the %ux%u console failed: %u",
              (unsigned int)video->Width, (unsigned int)video->Height, status);
        return status;
    }

    if (g_console.Grid.Cells != NULL && g_console.Grid.Columns == framebuffer.Columns &&
        g_console.Grid.Rows == framebuffer.Rows) {
        *textOut = CONSOLE_TEXT_KEPT;
    } else {
        status = TextGridCreate(&grid, framebuffer.Columns, framebuffer.Rows);
        if (status != OS_EOK) {
            ERROR("syslogd: creating a %ux%u text grid failed: %u",
                  framebuffer.Columns, framebuffer.Rows, status);
            FramebufferDestroy(&framebuffer);
            return status;
        }
        TextGridDestroy(&g_console.Grid);
        g_console.Grid = grid;
        *textOut = CONSOLE_TEXT_EMPTY;
    }

    FramebufferDestroy(&g_console.Framebuffer);
    g_console.Framebuffer = framebuffer;
    return OS_EOK;
}

oserr_t
ConsoleInitialize(void)
{
    OSBootVideoDescriptor_t video;
    void*                   pixels;
    enum ConsoleText        text;
    oserr_t                 status;

    status = BootVideoQuery(&video);
    if (status != OS_EOK) {
        ERROR("ConsoleInitialize failed to query the boot video mode: %u", status);
        return status;
    }

    // Check the mode before mapping, so nothing is mapped that cannot be
    // drawn on.
    status = FramebufferCheckMode(&video);
    if (status != OS_EOK) {
        return status;
    }

    pixels = BootVideoMapFramebuffer();
    if (pixels == NULL) {
        ERROR("ConsoleInitialize failed to map the boot framebuffer");
        return OS_EUNKNOWN;
    }

    // An inhibit may have come before the framebuffer was mapped. The screen
    // then belongs to someone else, and the uninhibit clears it later.
    usched_mtx_lock(&g_console.DrawLock);
    status = __UseTarget(&video, pixels, &text);
    if (status != OS_EOK) {
        usched_mtx_unlock(&g_console.DrawLock);
        return status;
    }
    g_console.Target = __CONSOLE_TARGET_READY;
    if (g_console.State != __CONSOLE_STATE_INHIBITED) {
        FramebufferClear(&g_console.Framebuffer);
    }
    usched_mtx_unlock(&g_console.DrawLock);
    return OS_EOK;
}

void
ConsoleSetTarget(
    _In_ const OSBootVideoDescriptor_t* video,
    _In_ void*                          pixels)
{
    usched_mtx_lock(&g_console.DrawLock);
    g_console.NextVideo  = *video;
    g_console.NextPixels = pixels;
    g_console.Target     = __CONSOLE_TARGET_NEW;
    g_console.State      = __CONSOLE_STATE_REDRAW;
    usched_mtx_unlock(&g_console.DrawLock);
}

void
ConsoleDropTarget(
    _In_ const void* pixels)
{
    const void* target = NULL;

    // Taking the lock waits for a running draw to end.
    usched_mtx_lock(&g_console.DrawLock);
    if (g_console.Target == __CONSOLE_TARGET_NEW) {
        target = g_console.NextPixels;
    } else if (g_console.Target == __CONSOLE_TARGET_READY) {
        target = g_console.Framebuffer.Pixels;
    }

    if (target != NULL && target == pixels) {
        g_console.Target = __CONSOLE_TARGET_NONE;
    }
    usched_mtx_unlock(&g_console.DrawLock);
}

enum ConsoleText
ConsoleUpdateTarget(void)
{
    enum ConsoleText text = CONSOLE_TEXT_KEPT;
    oserr_t          status;

    usched_mtx_lock(&g_console.DrawLock);
    if (g_console.Target != __CONSOLE_TARGET_NEW) {
        usched_mtx_unlock(&g_console.DrawLock);
        return CONSOLE_TEXT_KEPT;
    }

    status = __UseTarget(&g_console.NextVideo, g_console.NextPixels, &text);
    g_console.Target = status == OS_EOK ? __CONSOLE_TARGET_READY : __CONSOLE_TARGET_NONE;
    usched_mtx_unlock(&g_console.DrawLock);
    if (status != OS_EOK) {
        ERROR("syslogd: the log is not drawn until the display shows the console image again: %u", status);
    }
    return text;
}

// Writes a line to the text grid. There is no grid before the first target, and
// none when there was no memory for it.
static void
__WriteLine(
    _In_ uint32_t    color,
    _In_ const char* line)
{
    if (g_console.Grid.Cells != NULL) {
        TextGridWrite(&g_console.Grid, color, line);
    }
}

void
ConsoleShowRecord(
    _In_ const OSKernelLogRecord_t* record,
    _In_ const char*                text)
{
    char line[OSKERNELLOG_MESSAGE_MAX + __CONSOLE_LINE_PREFIX_MAX];

    // Unknown levels are skipped, as there is no name or color for them.
    if (record->Level == OSSYSLOGLEVEL_TRACE ||
        record->Level >= sizeof(g_levelNames) / sizeof(g_levelNames[0])) {
        return;
    }

    // snprintf ends the line with a zero byte, and cuts it off if it is
    // longer than the buffer.
    snprintf(
        &line[0],
        sizeof(line),
        "%09llu [%s-%u-%u] %s\n",
        (unsigned long long)(record->Timestamp / NSEC_PER_MSEC),
        g_levelNames[record->Level],
        record->CoreID,
        record->ThreadID,
        text
    );
    __WriteLine(g_levelColors[record->Level], &line[0]);
}

void
ConsoleShowDropped(
    _In_ uint64_t count)
{
    char line[__CONSOLE_DROPPED_LINE_MAX];

    snprintf(
        &line[0],
        sizeof(line),
        "[syslogd] %llu messages were dropped before they were shown\n",
        (unsigned long long)count
    );
    __WriteLine(__CONSOLE_DROPPED_COLOR, &line[0]);
}

ConsoleChange_t
ConsoleDraw(void)
{
    ConsoleChange_t change = { 0 };
    int             redraw;

    // The lock is held for the whole draw. An inhibit that comes meanwhile
    // waits for it, and its caller is answered only after the draw ended.
    usched_mtx_lock(&g_console.DrawLock);
    if (g_console.State == __CONSOLE_STATE_INHIBITED || g_console.Target != __CONSOLE_TARGET_READY) {
        usched_mtx_unlock(&g_console.DrawLock);
        return change;
    }

    redraw = g_console.State == __CONSOLE_STATE_REDRAW;
    if (redraw) {
        g_console.State = __CONSOLE_STATE_SHOWING;
        FramebufferClear(&g_console.Framebuffer);
        TextGridMarkAllDirty(&g_console.Grid);
    }
    change.Rows = FramebufferDrawGrid(&g_console.Framebuffer, &g_console.Grid);
    if (redraw) {
        // The clear wrote the margins too.
        change.Rows.First = 0;
        change.Rows.Count = g_console.Framebuffer.Height;
    }
    if (change.Rows.Count != 0) {
        change.Pixels = g_console.Framebuffer.Pixels;
    }
    usched_mtx_unlock(&g_console.DrawLock);
    return change;
}

void
ConsoleInhibit(void)
{
    // Taking the lock waits for a running draw to end. Every draw after this
    // one sees the inhibited state and draws nothing.
    usched_mtx_lock(&g_console.DrawLock);
    g_console.State = __CONSOLE_STATE_INHIBITED;
    usched_mtx_unlock(&g_console.DrawLock);
}

void
ConsoleUninhibit(void)
{
    // Only an inhibited console needs a redraw. A console that is showing
    // already keeps doing so.
    usched_mtx_lock(&g_console.DrawLock);
    if (g_console.State == __CONSOLE_STATE_INHIBITED) {
        g_console.State = __CONSOLE_STATE_REDRAW;
    }
    usched_mtx_unlock(&g_console.DrawLock);
}

/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * The quiet-logging state that decode-log.h declares. Each thread keeps its
 * own count of open quiet sections.
 */

#include <ddk/utils.h>

#include <firmware/tree/decode-log.h>

// Depth of nested quiet sections on this thread. See decode-log.h.
static _Thread_local unsigned int g_decodeQuietDepth;

void
FdtDecodeQuietBegin(void)
{
    g_decodeQuietDepth++;
}

void
FdtDecodeQuietEnd(void)
{
    // An unmatched end is a caller bug. Keep the count at zero, so logging
    // stays on instead of wrapping around to a permanently quiet thread.
    if (g_decodeQuietDepth == 0) {
        ERROR("FdtDecodeQuietEnd: no quiet section is open");
        return;
    }
    g_decodeQuietDepth--;
}

int
FdtDecodeIsQuiet(void)
{
    return g_decodeQuietDepth != 0;
}

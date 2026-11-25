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
 * Quiet decoding of firmware descriptions.
 *
 * Some callers decode a description only to make a decision, for example
 * whether a device must wait for a dependency owner. A description that does
 * not decode is reported later, when a driver actually uses it, so such a
 * check must not log anything. The caller wraps its decoding in
 * FdtDecodeQuietBegin and FdtDecodeQuietEnd, and the decoders log through
 * FDT_DECODE_ERROR and FDT_DECODE_WARNING.
 *
 * The quiet state belongs to the calling thread. Decoding never yields to
 * another job, so a job on another thread keeps its own log lines.
 */

#ifndef __FIRMWARE_DECODE_LOG_H__
#define __FIRMWARE_DECODE_LOG_H__

#include <ddk/utils.h>

/**
 * @brief Start a quiet section on this thread. Sections can nest.
 */
__EXTERN void
FdtDecodeQuietBegin(void);

/**
 * @brief End the quiet section started by the matching FdtDecodeQuietBegin.
 */
__EXTERN void
FdtDecodeQuietEnd(void);

/**
 * @brief Check whether this thread is inside a quiet section.
 *
 * @return Nonzero while decoding errors must not be logged.
 */
__EXTERN int
FdtDecodeIsQuiet(void);

// Log a decoding problem unless the thread is inside a quiet section.
#define FDT_DECODE_ERROR(...)   do { if (!FdtDecodeIsQuiet()) { ERROR(__VA_ARGS__); } } while (0)
#define FDT_DECODE_WARNING(...) do { if (!FdtDecodeIsQuiet()) { WARNING(__VA_ARGS__); } } while (0)

#endif //!__FIRMWARE_DECODE_LOG_H__

/**
 * Copyright, Philip Meulengracht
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
 *
 * Sequence numbers of TCP (RFC 9293 section 3.4).
 *
 * A sequence number is 32 bits wide and wraps from 0xFFFFFFFF back to 0. Two
 * numbers are therefore compared by their distance and not by their value:
 * a is before b when b - a, computed modulo 2^32, is between 1 and 2^31 - 1.
 * This only gives a sound answer for numbers that are less than 2^31 apart.
 * TCP keeps every number it compares inside one window, which is at most
 * 65535 bytes before window scaling, so that always holds. That covers the
 * bytes in flight (SND.UNA to SND.NXT), the held ranges ahead of RCV.NXT and
 * the acknowledgment check of RFC 5961, which looks at most one window
 * further back than SND.UNA.
 *
 * Adding to a sequence number is plain unsigned addition, which wraps by
 * itself in C. The functions here only exist so the code reads the same
 * everywhere.
 */

#ifndef __NETD_TCP_SEQUENCE_H__
#define __NETD_TCP_SEQUENCE_H__

#include <os/osdefs.h>
#include <stdbool.h>
#include <stdint.h>

/**
 * @brief Tells if sequence number a comes before b.
 *
 * @return true if a is before b, false if a equals b or comes after it.
 */
static inline bool
NetTcpSequenceIsBefore(
    _In_ uint32_t a,
    _In_ uint32_t b)
{
    // The difference is read as a signed number. A negative value means that
    // b is less than 2^31 ahead of a.
    return (int32_t)(a - b) < 0;
}

/**
 * @brief Tells if sequence number a comes before b or equals it.
 */
static inline bool
NetTcpSequenceIsBeforeOrAt(
    _In_ uint32_t a,
    _In_ uint32_t b)
{
    return (int32_t)(a - b) <= 0;
}

/**
 * @brief Tells if sequence number a comes after b.
 */
static inline bool
NetTcpSequenceIsAfter(
    _In_ uint32_t a,
    _In_ uint32_t b)
{
    return (int32_t)(a - b) > 0;
}

/**
 * @brief Tells if sequence number a comes after b or equals it.
 */
static inline bool
NetTcpSequenceIsAtOrAfter(
    _In_ uint32_t a,
    _In_ uint32_t b)
{
    return (int32_t)(a - b) >= 0;
}

/**
 * @brief Tells if a sequence number lies in the range that starts at first
 * and holds length numbers: first <= value < first + length. A range of
 * length zero holds no number.
 *
 * @param length Number of sequence numbers in the range. Must be below 2^31.
 */
static inline bool
NetTcpSequenceIsInside(
    _In_ uint32_t value,
    _In_ uint32_t first,
    _In_ uint32_t length)
{
    // value - first counts how far value lies past first, modulo 2^32. A
    // value before first gives a large count, which fails the test as well.
    return value - first < length;
}

/**
 * @brief Moves a sequence number forward. The result wraps past 0xFFFFFFFF.
 *
 * @param count Number of sequence numbers to move. Must be below 2^31.
 */
static inline uint32_t
NetTcpSequenceAdd(
    _In_ uint32_t sequence,
    _In_ uint32_t count)
{
    return sequence + count;
}

/**
 * @brief Returns the later of two sequence numbers, for example the end of
 * two held ranges that join.
 */
static inline uint32_t
NetTcpSequenceLatest(
    _In_ uint32_t a,
    _In_ uint32_t b)
{
    return NetTcpSequenceIsAfter(a, b) ? a : b;
}

/**
 * @brief Counts the sequence numbers from first up to last, without last.
 * The caller must know that first is not after last, for example because
 * NetTcpSequenceIsBeforeOrAt said so.
 *
 * @return last - first, modulo 2^32.
 */
static inline uint32_t
NetTcpSequenceDistance(
    _In_ uint32_t first,
    _In_ uint32_t last)
{
    return last - first;
}

#endif //!__NETD_TCP_SEQUENCE_H__

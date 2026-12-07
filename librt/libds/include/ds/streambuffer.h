/**
 * Copyright 2019, Philip Meulengracht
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
 * Streambuffer Type Definitions & Structures
 * - This header describes the base streambuffer-structure, prototypes
 *   and functionality, refer to the individual things for descriptions
 */

#ifndef __STREAMBUFFER_H__
#define __STREAMBUFFER_H__

#include <ds/dsdefs.h>
#include <os/types/async.h>
#include <os/types/time.h>

// Configuration flags for the stream
#define STREAMBUFFER_MULTIPLE_READERS     0x1U
#define STREAMBUFFER_MULTIPLE_WRITERS     0x2U
#define STREAMBUFFER_GLOBAL               0x4U
#define STREAMBUFFER_OVERWRITE_ENABLED    0x8U
#define STREAMBUFFER_DISABLED             0x10U

// Options for reads and writes
#define STREAMBUFFER_NO_BLOCK      0x1U
#define STREAMBUFFER_ALLOW_PARTIAL 0x2U
#define STREAMBUFFER_PRIORITY      0x4U
#define STREAMBUFFER_PEEK          0x8U

// Positions wrap at the largest multiple of capacity below UINT_MAX, keeping
// physical ring offsets continuous for non-power-of-two capacities as well.
typedef struct streambuffer {
    size_t       capacity;
    unsigned int options;
    
    _Atomic(int)          consumer_count;
    _Atomic(unsigned int) consumer_index;
    _Atomic(unsigned int) consumer_comitted_index;
    _Atomic(int)          producer_count;
    _Atomic(unsigned int) producer_index;
    _Atomic(unsigned int) producer_comitted_index;
    
    uint8_t buffer[];
} streambuffer_t;

typedef struct streambuffer_packet_ctx {
    streambuffer_t* _stream;
    unsigned int    _base;
    unsigned int    _state;
    size_t          _length;
} streambuffer_packet_ctx_t;

/**
 * One contiguous piece of the ring: length bytes at data. A packet that wraps
 * around the end of the ring is in two pieces.
 */
typedef struct streambuffer_span {
    uint8_t* data;
    size_t   length;
} streambuffer_span_t;

/**
 * Options of one read or write. deadline is an optional absolute time at which a
 * blocking call stops waiting. The call then returns what it did so far: the
 * bytes moved by a stream call, or 0 from a packet start call.
 */
typedef struct streambuffer_rw_options {
    unsigned int      flags;
    OSAsyncContext_t* async_context;
    OSTimestamp_t*    deadline;
} streambuffer_rw_options_t;

/**
 * @brief Initialize a ring with a capacity in [1, UINT_MAX / 2]. An invalid
 * capacity constructs a disabled, zero-capacity ring.
 *
 * @param stream Storage for the header followed by capacity bytes.
 * @param capacity Number of bytes in the ring, excluding its header.
 * @param options Stream configuration flags.
 */
DSDECL(void,
streambuffer_construct(
    _In_ streambuffer_t* stream,
    _In_ size_t          capacity,
    _In_ unsigned int    options));

DSDECL(oserr_t,
streambuffer_create(
    _In_  size_t           capacity,
    _In_  unsigned int     options,
    _Out_ streambuffer_t** stream_out));

DSDECL(void,
streambuffer_set_option(
    _In_ streambuffer_t* stream,
    _In_ unsigned int    option));

DSDECL(int,
streambuffer_has_option(
    _In_ streambuffer_t* stream,
    _In_ unsigned int    option));

DSDECL(void,
streambuffer_clear_option(
    _In_ streambuffer_t* stream,
    _In_ unsigned int    option));

DSDECL(void,
streambuffer_get_bytes_available_in(
    _In_  streambuffer_t* stream,
    _Out_ size_t*         bytesAvailableOut));

DSDECL(void,
streambuffer_get_bytes_available_out(
    _In_ streambuffer_t* stream,
    _Out_ size_t*        bytesAvailableOut));

DSDECL(size_t,
streambuffer_stream_out(
        _In_ streambuffer_t*            stream,
        _In_ void*                      buffer,
        _In_ size_t                     length,
        _In_ streambuffer_rw_options_t* options));

DSDECL(size_t,
streambuffer_write_packet_start(
        _In_ streambuffer_t*            stream,
        _In_ size_t                     length,
        _In_ streambuffer_rw_options_t* options,
        _In_ streambuffer_packet_ctx_t* packetCtx));

DSDECL(void,
streambuffer_write_packet_data(
        _In_ void*                      buffer,
        _In_ size_t                     length,
        _In_ streambuffer_packet_ctx_t* packetCtx));

DSDECL(void,
streambuffer_write_packet_end(
        _In_ streambuffer_packet_ctx_t* packetCtx));

DSDECL(size_t,
streambuffer_stream_in(
        _In_ streambuffer_t*            stream,
        _In_ void*                      buffer,
        _In_ size_t                     length,
        _In_ streambuffer_rw_options_t* options));

/**
 * @brief Starts reading the next packet. Without STREAMBUFFER_NO_BLOCK the call
 * waits until a whole packet is in the ring, or until options->deadline passes
 * when a deadline is given.
 * @return The payload length of the packet, or 0 when there is no packet: the
 *         ring is disabled, STREAMBUFFER_NO_BLOCK was given, or the deadline passed.
 */
DSDECL(size_t,
streambuffer_read_packet_start(
        _In_ streambuffer_t*            stream,
        _In_ streambuffer_rw_options_t* options,
        _In_ streambuffer_packet_ctx_t* packetCtx));

DSDECL(void,
streambuffer_read_packet_data(
        _In_ void*                      buffer,
        _In_ size_t                     length,
        _In_ streambuffer_packet_ctx_t* packetCtx));

DSDECL(void,
streambuffer_read_packet_end(
        _In_ streambuffer_packet_ctx_t* packetCtx));

/**
 * @brief Gives the place in the ring of the next bytes of a packet that is
 * being read or written, so the caller can read or write them in place instead
 * of through a buffer of its own. The context moves past the bytes, the same
 * way streambuffer_read_packet_data and streambuffer_write_packet_data move
 * it. Nothing is copied, and the packet is still ended with
 * streambuffer_read_packet_end or streambuffer_write_packet_end.
 *
 * @param packetCtx The context of a packet from streambuffer_read_packet_start
 *                  or streambuffer_write_packet_start.
 * @param length    Number of bytes. Must not reach past the end of the packet.
 * @param spans     Receives one span, or two when the bytes wrap around the
 *                  end of the ring. The first holds the bytes that come first.
 * @return The number of spans filled in: 0 for a length of zero, 1 or 2.
 */
DSDECL(int,
streambuffer_packet_spans(
        _In_  streambuffer_packet_ctx_t* packetCtx,
        _In_  size_t                     length,
        _Out_ streambuffer_span_t        spans[2]));

#endif //!__RINGBUFFER_H__

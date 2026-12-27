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
#define STREAMBUFFER_ENDED                0x20U

// Options for reads and writes
#define STREAMBUFFER_NO_BLOCK      0x1U
#define STREAMBUFFER_ALLOW_PARTIAL 0x2U
#define STREAMBUFFER_PRIORITY      0x4U
#define STREAMBUFFER_PEEK          0x8U

// Positions wrap at the largest multiple of capacity below UINT_MAX, keeping
// physical ring offsets continuous for non-power-of-two capacities as well.
//
// Wait words: readers sleep on consumer_wait_word and writers sleep on
// producer_wait_word. Bit 0 of a word is set while a thread of that side may be
// asleep on it. Bits 1 to 31 hold a number that changes with every wake, so a
// thread that is about to sleep sees that a wake came after it looked at the
// stream, and does not sleep. Readers and writers never sleep on the indices.
typedef struct streambuffer {
    size_t                capacity;
    _Atomic(unsigned int) options;
    
    _Atomic(int)          consumer_wait_word;
    _Atomic(unsigned int) consumer_index;
    _Atomic(unsigned int) consumer_comitted_index;
    _Atomic(int)          producer_wait_word;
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
 * bytes moved by a stream call, or 0 from a packet start call. A call on a
 * stream that was ended with streambuffer_end never waits.
 *
 * The calls that take options also accept a null pointer. It means no flags, no
 * deadline and no async context: a blocking call that moves all bytes.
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

/**
 * @brief Writes bytes into a stream. Without STREAMBUFFER_NO_BLOCK the call
 * waits for free room, or until options->deadline passes when a deadline is
 * given.
 *
 * A stream with STREAMBUFFER_OVERWRITE_ENABLED drops its oldest unread bytes to
 * make room. Any other stream never drops unread bytes. On such a stream,
 * STREAMBUFFER_ALLOW_PARTIAL writes the bytes that fit. With
 * STREAMBUFFER_NO_BLOCK the call then returns that count, which is 0 on a full
 * stream. Without STREAMBUFFER_NO_BLOCK it waits for more room and goes on
 * until every byte is written, the deadline passes or the stream is ended.
 * Without STREAMBUFFER_ALLOW_PARTIAL, bytes are only written when all that is
 * left to write fits.
 *
 * options may be null (see streambuffer_rw_options_t).
 *
 * @return The number of bytes written. When the deadline passes or the stream
 *         is ended, the bytes written so far, 0 when it was ended on entry.
 */
DSDECL(size_t,
streambuffer_stream_out(
        _In_ streambuffer_t*            stream,
        _In_ void*                      buffer,
        _In_ size_t                     length,
        _In_ streambuffer_rw_options_t* options));

/**
 * @brief Starts writing a packet. Without STREAMBUFFER_NO_BLOCK the call waits
 * for room for the whole packet, or until options->deadline passes when a
 * deadline is given. options may be null (see streambuffer_rw_options_t).
 *
 * Kernel code must not pass an async context. A kernel wait with one returns
 * before there is room, and this call cannot report that. Use
 * STREAMBUFFER_NO_BLOCK and streambuffer_wait_packet_room there.
 * @return The payload length of the packet, or 0 when it was not started: the
 *         ring is disabled or ended, the length does not fit,
 *         STREAMBUFFER_NO_BLOCK was given, or the deadline passed.
 */
DSDECL(size_t,
streambuffer_write_packet_start(
        _In_ streambuffer_t*            stream,
        _In_ size_t                     length,
        _In_ streambuffer_rw_options_t* options,
        _In_ streambuffer_packet_ctx_t* packetCtx));

/**
 * @brief Waits once until a reader makes room in a ring that has no room for a
 * packet. Takes nothing from the ring, so another writer can use the room first.
 * Call streambuffer_write_packet_start again after the wait, and wait again
 * when there is still no room.
 *
 * @param stream  The ring to wait on.
 * @param length  Payload length of the packet.
 * @param options The deadline and the async context of the wait. The flags are
 *                not used. May be null (see streambuffer_rw_options_t).
 * @return OS_EOK when the caller must try again: there is room, the ring
 *         changed, or the wait was woken. OS_EINVALPARAMS when the ring never
 *         takes this packet: it is disabled or ended, or the length does not
 *         fit. Otherwise the result of the wait, for example OS_ETIMEOUT, or
 *         OS_EINTERRUPTED when the ring changed right before the sleep. In the
 *         kernel a wait with an async context returns OS_EFORKED at once, and
 *         the result of the wait arrives in that context.
 */
DSDECL(oserr_t,
streambuffer_wait_packet_room(
        _In_ streambuffer_t*            stream,
        _In_ size_t                     length,
        _In_ streambuffer_rw_options_t* options));

DSDECL(void,
streambuffer_write_packet_data(
        _In_ void*                      buffer,
        _In_ size_t                     length,
        _In_ streambuffer_packet_ctx_t* packetCtx));

DSDECL(void,
streambuffer_write_packet_end(
        _In_ streambuffer_packet_ctx_t* packetCtx));

/**
 * @brief Reads bytes from a stream. Without STREAMBUFFER_NO_BLOCK the call waits
 * for the bytes, or until options->deadline passes when a deadline is given.
 * When the stream is ended, the call takes the bytes that are left even when
 * there are fewer than length and STREAMBUFFER_ALLOW_PARTIAL was not given.
 * options may be null (see streambuffer_rw_options_t).
 * @return The number of bytes read. 0 from an ended stream means that every
 *         byte has been read.
 */
DSDECL(size_t,
streambuffer_stream_in(
        _In_ streambuffer_t*            stream,
        _In_ void*                      buffer,
        _In_ size_t                     length,
        _In_ streambuffer_rw_options_t* options));

/**
 * @brief Starts reading the next packet. Without STREAMBUFFER_NO_BLOCK the call
 * waits until a whole packet is in the ring, or until options->deadline passes
 * when a deadline is given. An ended stream gives its remaining packets and then
 * 0, and never waits. options may be null (see streambuffer_rw_options_t).
 *
 * The writer stores the length of a packet in the ring in front of it. A length
 * of zero, or one that is too large for the ring, is refused. The call then
 * returns 0 at once, also when it may block, and takes nothing. Every later call
 * returns 0 as well, because the bad length stays in the ring.
 * @return The payload length of the packet, or 0 when there is no packet: the
 *         ring is disabled, the ring is ended and empty, STREAMBUFFER_NO_BLOCK
 *         was given, the deadline passed, or the stored length was refused. A
 *         length that is not 0 always fits in the ring.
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

/**
 * @brief Gives the place in the ring of readable bytes of a stream, so the
 * caller can read them in place. The bytes start offset bytes after the oldest
 * readable byte. Nothing is taken and no index changes. Use it only on a
 * stream with one reader.
 *
 * @param stream The stream to look into.
 * @param offset Number of readable bytes to skip.
 * @param length Number of bytes.
 * @param spans  Receives one span, or two when the bytes wrap around the end of
 *               the ring. The first holds the bytes that come first.
 * @return The number of spans filled in: 1 or 2. 0 when length is 0 or when the
 *         stream holds fewer than offset + length readable bytes.
 */
DSDECL(int,
streambuffer_stream_peek_spans(
        _In_  streambuffer_t*     stream,
        _In_  size_t              offset,
        _In_  size_t              length,
        _Out_ streambuffer_span_t spans[2]));

/**
 * @brief Removes the oldest readable bytes of a stream, after the caller read
 * them through streambuffer_stream_peek_spans, and wakes sleeping writers. Use
 * it only on a stream with one reader and without STREAMBUFFER_OVERWRITE_ENABLED.
 *
 * @param stream The stream to remove bytes from.
 * @param length Number of bytes to remove.
 * @return The number of bytes removed. Fewer than length when the stream held
 *         fewer readable bytes. 0 when nothing was removed, and then nobody is
 *         woken.
 */
DSDECL(size_t,
streambuffer_stream_consume(
        _In_ streambuffer_t* stream,
        _In_ size_t          length));

/**
 * @brief Gives the place in the ring of free room of a stream, so the caller
 * can write bytes in place, in any order. The room starts offset bytes after
 * the newest written byte. Nothing becomes readable and no index changes. Use
 * it only on a stream with one writer.
 *
 * @param stream The stream to write into.
 * @param offset Number of bytes of free room to skip.
 * @param length Number of bytes.
 * @param spans  Receives one span, or two when the room wraps around the end of
 *               the ring. The first holds the bytes that come first.
 * @return The number of spans filled in: 1 or 2. 0 when length is 0 or when the
 *         stream has less than offset + length bytes of free room.
 */
DSDECL(int,
streambuffer_stream_reserve_spans(
        _In_  streambuffer_t*     stream,
        _In_  size_t              offset,
        _In_  size_t              length,
        _Out_ streambuffer_span_t spans[2]));

/**
 * @brief Makes the next bytes of free room of a stream readable, after the
 * caller wrote them through streambuffer_stream_reserve_spans, and wakes
 * sleeping readers. Use it only on a stream with one writer.
 *
 * @param stream The stream to commit bytes to.
 * @param length Number of bytes to make readable.
 * @return The number of bytes made readable. Fewer than length when the stream
 *         had less free room. 0 when nothing was made readable, and then nobody
 *         is woken.
 */
DSDECL(size_t,
streambuffer_stream_commit(
        _In_ streambuffer_t* stream,
        _In_ size_t          length));

/**
 * @brief Ends a stream and wakes every sleeping reader and writer. Readers then
 * take the bytes or packets that are left and get 0 after that. A write that
 * starts after the end returns 0 at once. The side that ends a stream must not
 * write to it after this call.
 *
 * @param stream The stream to end.
 */
DSDECL(void,
streambuffer_end(
        _In_ streambuffer_t* stream));

#endif //!__RINGBUFFER_H__

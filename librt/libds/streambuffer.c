/**
 * MollenOS
 *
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
//#define __TRACE

#define __need_minmax
#include <ds/streambuffer.h>
#include <ds/ds.h>
#include <limits.h>
#include <os/futex.h>
#include <string.h>

#define STREAMBUFFER_CAN_OVERWRITE(stream) ((stream)->options & STREAMBUFFER_OVERWRITE_ENABLED)

#define STREAMBUFFER_PARTIAL_OP(options)  ((options) & STREAMBUFFER_ALLOW_PARTIAL)
#define STREAMBUFFER_PARTIAL_OP_SAFE(options, bytes_available)  (STREAMBUFFER_PARTIAL_OP(options) && (bytes_available) != 0)

#define STREAMBUFFER_CAN_READ(options, bytes_available, length)           ((bytes_available) == (length) || STREAMBUFFER_PARTIAL_OP_SAFE(options, bytes_available))
#define STREAMBUFFER_CAN_WRITE(options, bytes_available, length)          ((bytes_available) == (length) || STREAMBUFFER_PARTIAL_OP(options))
#define STREAMBUFFER_CAN_STREAM(stream, options, bytes_available, length) ((bytes_available) == (length) || STREAMBUFFER_CAN_OVERWRITE(stream) || STREAMBUFFER_PARTIAL_OP_SAFE(options, bytes_available))

#define STREAMBUFFER_CAN_BLOCK(options)           (((options) & STREAMBUFFER_NO_BLOCK) == 0)
#define STREAMBUFFER_HAS_MULTIPLE_READERS(stream) ((stream)->options & STREAMBUFFER_MULTIPLE_READERS)
#define STREAMBUFFER_HAS_MULTIPLE_WRITERS(stream) ((stream)->options & STREAMBUFFER_MULTIPLE_WRITERS)
#define STREAMBUFFER_WAIT_FLAGS(stream)           (((stream)->options & STREAMBUFFER_GLOBAL) ? FUTEX_FLAG_WAIT : (FUTEX_FLAG_WAIT | FUTEX_FLAG_PRIVATE))
#define STREAMBUFFER_WAKE_FLAGS(stream)           (((stream)->options & STREAMBUFFER_GLOBAL) ? FUTEX_FLAG_WAKE : (FUTEX_FLAG_WAKE | FUTEX_FLAG_PRIVATE))
#define STREAMBUFFER_IS_ENDED(stream)             ((atomic_load(&(stream)->options) & STREAMBUFFER_ENDED) != 0)

// Parts of a wait word (see streambuffer_t). STREAMBUFFER_WAIT_SLEEPER is set
// while a thread may sleep on the word. Every wake adds STREAMBUFFER_WAIT_STEP.
#define STREAMBUFFER_WAIT_SLEEPER 0x1
#define STREAMBUFFER_WAIT_STEP    0x2

typedef struct sb_packethdr {
    size_t packet_len;
} sb_packethdr_t;

static void
streambuffer_dump(
    _In_ streambuffer_t* stream)
{
    dstrace("[dump] capacity 0x%" PRIxIN ", options 0x%x", stream->capacity, stream->options);
    dstrace("[dump] buffer at 0x%" PRIxIN, &stream->buffer[0]);
    dstrace("[dump] producer_index %u, producer_comitted_index %u",
        atomic_load(&stream->producer_index), atomic_load(&stream->producer_comitted_index));
    dstrace("[dump] consumer_index %u, consumer_comitted_index %u",
        atomic_load(&stream->consumer_index), atomic_load(&stream->consumer_comitted_index));
    dstrace("[dump] producer_wait_word 0x%x, consumer_wait_word 0x%x",
        atomic_load(&stream->producer_wait_word), atomic_load(&stream->consumer_wait_word));
}

void
streambuffer_construct(
    _In_ streambuffer_t* stream,
    _In_ size_t          capacity,
    _In_ unsigned int    options)
{
    memset(stream, 0, sizeof(streambuffer_t));
    stream->capacity = capacity;
    stream->options  = options;
    if (capacity == 0 || capacity > UINT_MAX / 2) {
        stream->capacity = 0;
        stream->options |= STREAMBUFFER_DISABLED;
    }
}

oserr_t
streambuffer_create(
    _In_  size_t           capacity,
    _In_  unsigned int     options,
    _Out_ streambuffer_t** stream_out)
{
    // When calculating the number of bytes we want to actual structure size
    // without the buffer[1] and then capacity
    streambuffer_t* stream;

    if (capacity == 0 || capacity > UINT_MAX / 2) {
        return OS_EINVALPARAMS;
    }
    
    stream = (streambuffer_t*)dsalloc(sizeof(streambuffer_t) + capacity);
    if (!stream) {
        return OS_EOOM;
    }
    
    streambuffer_construct(stream, capacity, options);
    *stream_out = stream;
    return OS_EOK;
}

void
streambuffer_set_option(
    _In_ streambuffer_t* stream,
    _In_ unsigned int    option)
{
    stream->options |= option;
}

int
streambuffer_has_option(
    _In_ streambuffer_t* stream,
    _In_ unsigned int    option)
{
    return (stream->options & option) != 0;
}

void
streambuffer_clear_option(
    _In_ streambuffer_t* stream,
    _In_ unsigned int    option)
{
    stream->options &= ~(option);
}

static inline unsigned int
__AdvanceIndex(
    _In_ size_t       capacity,
    _In_ unsigned int index,
    _In_ size_t       length)
{
    // Wrap at a multiple of capacity so ring sizes keep their
    // offsets across counter rollover.
    unsigned int limit = (UINT_MAX / capacity) * capacity;
    unsigned int remaining = limit - index;

    return length >= remaining ? length - remaining : index + length;
}

static inline size_t
__IndexDistance(
    _In_ size_t capacity,
    _In_ size_t read_index,
    _In_ size_t write_index)
{
    size_t limit;

    if (write_index >= read_index) {
        return write_index - read_index;
    }

    limit = (UINT_MAX / capacity) * capacity;
    return limit - read_index + write_index;
}

static inline size_t
bytes_writable(
    _In_ size_t capacity,
    _In_ size_t read_index,
    _In_ size_t write_index)
{
    size_t distance;

    if (capacity == 0) {
        return 0;
    }
    
    distance = __IndexDistance(capacity, read_index, write_index);
    return distance <= capacity ? capacity - distance : 0;
}

static inline size_t
bytes_readable(
    _In_ size_t capacity,
    _In_ size_t read_index,
    _In_ size_t write_index)
{
    size_t distance;

    if (capacity == 0) {
        return 0;
    }
    
    distance = __IndexDistance(capacity, read_index, write_index);
    return distance <= capacity ? distance : 0;
}

// Sleeps until the other side of the stream changes the index at
// watched_index, or until the stream is ended. seen_index is the value the
// caller read from watched_index before it decided to wait.
//
// The sleeper sets the sleeper bit of its wait word first and looks at the
// stream again after that. A waker changes the index or ends the stream first
// and reads the wait word after that. So either the sleeper sees the change
// here, or the waker sees the bit and changes the word, and the kernel then
// refuses the sleep because the word no longer holds the expected value.
//
// Returns OS_EOK when the caller must look at the stream again, or the result
// of the wait. The bit may stay set when no sleep happens, which costs one wake
// call later.
static oserr_t
__WaitForOtherSide(
    _In_ streambuffer_t*            stream,
    _In_ _Atomic(int)*              wait_word,
    _In_ _Atomic(unsigned int)*     watched_index,
    _In_ unsigned int               seen_index,
    _In_ streambuffer_rw_options_t* options)
{
    OSFutexParameters_t parameters;
    int                 expected;

    expected = atomic_fetch_or(wait_word, STREAMBUFFER_WAIT_SLEEPER) | STREAMBUFFER_WAIT_SLEEPER;
    if (atomic_load(watched_index) != seen_index || STREAMBUFFER_IS_ENDED(stream)) {
        return OS_EOK;
    }

    parameters.Futex0    = wait_word;
    parameters.Expected0 = expected;
    parameters.Deadline  = options->deadline;
    parameters.Flags     = STREAMBUFFER_WAIT_FLAGS(stream);
    return dswait(&parameters, options->async_context);
}

// Wakes every thread that sleeps on wait_word. The caller must have changed
// the index the sleepers watch, or ended the stream, before this call. While
// the sleeper bit is clear this is one load. Otherwise the bit is cleared and
// the number in the word is moved on, so a sleeper that announced itself
// before the change cannot go to sleep on the old value.
static void
__WakeSleepers(
    _In_ streambuffer_t* stream,
    _In_ _Atomic(int)*   wait_word)
{
    OSFutexParameters_t parameters;
    int                 word = atomic_load(wait_word);
    int                 next;

    while (word & STREAMBUFFER_WAIT_SLEEPER) {
        // Unsigned arithmetic, so the number may roll over without overflow of
        // a signed value.
        next = (int)(((unsigned int)word & ~(unsigned int)STREAMBUFFER_WAIT_SLEEPER) + (unsigned int)STREAMBUFFER_WAIT_STEP);
        if (atomic_compare_exchange_weak(wait_word, &word, next)) {
            // The count of threads to wake goes in Expected0.
            parameters.Futex0    = wait_word;
            parameters.Expected0 = INT_MAX;
            parameters.Flags     = STREAMBUFFER_WAKE_FLAGS(stream);
            dswake(&parameters);
            return;
        }
    }
}

// Fills in the place of length bytes of the ring that start offset bytes after
// the ring position index. Returns 0 for a length of zero, else 1, or 2 when the
// bytes wrap around the end of the ring. The caller checks that the bytes fit.
static int
__RingSpans(
    _In_  streambuffer_t*     stream,
    _In_  unsigned int        index,
    _In_  size_t              offset,
    _In_  size_t              length,
    _Out_ streambuffer_span_t spans[2])
{
    size_t start;
    size_t first;

    if (length == 0) {
        return 0;
    }

    // The start stays inside the ring whatever the shared index holds.
    start = (index % stream->capacity + offset) % stream->capacity;
    first = MIN(length, stream->capacity - start);

    // What does not fit before the end of the ring continues at its start.
    spans[0].data = &stream->buffer[start];
    spans[0].length = first;
    if (first == length) {
        return 1;
    }

    spans[1].data = &stream->buffer[0];
    spans[1].length = length - first;
    return 2;
}

static void
streambuffer_try_truncate(
    _In_ streambuffer_t* stream,
    _In_ unsigned int    options,
    _In_ size_t          length)
{
    // when we check, we must check how many bytes are actually allocated, not currently comitted
    // as we have to take into account current readers. The write-index however
    // we have to only take into account how many bytes are actually comitted
    unsigned int write_index     = atomic_load(&stream->producer_comitted_index);
    unsigned int read_index      = atomic_load(&stream->consumer_index);
    size_t       bytes_available = MIN(
        bytes_readable(stream->capacity, read_index, write_index), 
        length);
    size_t       bytes_comitted  = bytes_available;
    if (!STREAMBUFFER_CAN_READ(options, bytes_available, length)) {
        // should not happen but abort if this occurs
        return;
    }

    // Perform the actual allocation, if this fails someone else is truncating
    // or reading, abort
    if (!atomic_compare_exchange_strong(&stream->consumer_index, 
            &read_index, __AdvanceIndex(stream->capacity, read_index, bytes_available))) {
        return;
    }
    
    // Synchronize with other consumers, we must wait for our turn to increament
    // the comitted index, otherwise we could end up telling writers that the wrong
    // index is writable. This can be skipped for single reader
    if (STREAMBUFFER_HAS_MULTIPLE_READERS(stream)) {
        unsigned int current_commit = atomic_load(&stream->consumer_comitted_index);
        while (current_commit != read_index) {
            current_commit = atomic_load(&stream->consumer_comitted_index);
        }
    }
    atomic_store(&stream->consumer_comitted_index, __AdvanceIndex(stream->capacity, read_index, bytes_comitted));
}

void
streambuffer_get_bytes_available_in(
    _In_  streambuffer_t* stream,
    _Out_ size_t*         bytesAvailableOut)
{
    if (!stream || !bytesAvailableOut) {
        return;
    }

    unsigned int write_index     = atomic_load(&stream->producer_comitted_index);
    unsigned int read_index      = atomic_load(&stream->consumer_index);
    size_t       bytes_available = bytes_readable(stream->capacity, read_index, write_index);
    *bytesAvailableOut = bytes_available;
}

void
streambuffer_get_bytes_available_out(
    _In_ streambuffer_t* stream,
    _Out_ size_t*        bytesAvailableOut)
{
    unsigned int write_index     = atomic_load(&stream->producer_index);
    unsigned int read_index      = atomic_load(&stream->consumer_comitted_index);
    size_t       bytes_available = bytes_writable(stream->capacity, read_index, write_index);
    *bytesAvailableOut = bytes_available;
}

size_t
streambuffer_stream_out(
        _In_ streambuffer_t*            stream,
        _In_ void*                      buffer,
        _In_ size_t                     length,
        _In_ streambuffer_rw_options_t* options)
{
    const uint8_t*            casted_ptr       = (const uint8_t*)buffer;
    size_t                    bytes_written    = 0;
    streambuffer_rw_options_t blocking_options = { 0 };
    oserr_t                   oserr;
    dstrace("[streambuffer_stream_out] 0x%" PRIxIN ", length %" PRIuIN ", options 0x%x",
        buffer, length, options);
    //streambuffer_dump(stream);
    
    // A null options pointer means a blocking call without flags, deadline
    // or async context.
    if (options == NULL) {
        options = &blocking_options;
    }

    // Has the streambuffer been disabled?
    if (stream->options & STREAMBUFFER_DISABLED) {
        return 0;
    }
    
    // Guard against bad lengths
    if (!length) {
        return 0;
    }

    // Make sure we write all the bytes
    while (bytes_written < length) {
        // An ended stream takes no more bytes, so stop with what was written.
        if (STREAMBUFFER_IS_ENDED(stream)) {
            break;
        }

        // when we check, we must check how many bytes are actually allocated, not committed
        // as we have to take into account current writers. The read index however
        // we have to only take into account how many bytes are actually read
        unsigned int write_index     = atomic_load(&stream->producer_index);
        unsigned int read_index      = atomic_load(&stream->consumer_comitted_index);
        size_t       bytes_available = MIN(
            bytes_writable(stream->capacity, read_index, write_index),
            length - bytes_written);
        size_t       bytes_comitted  = bytes_available;
        if (!STREAMBUFFER_CAN_STREAM(stream, options->flags, bytes_available, (length - bytes_written))) {
            if (!STREAMBUFFER_CAN_BLOCK(options->flags)) {
                break;
            }
            
            oserr = __WaitForOtherSide(stream, &stream->producer_wait_word,
                &stream->consumer_comitted_index, read_index, options);
            if (oserr == OS_ETIMEOUT) {
                // The deadline passed. Waiting again would return at once and
                // keep the loop spinning.
                break;
            }
            continue; // Start over
        }
        
        // Handle overwrite, empty the queue by the needed amount of bytes. A
        // stream without overwrite never drops unread bytes: a partial write
        // writes what fits and goes around the loop for the rest.
        if (bytes_available < (length - bytes_written) && STREAMBUFFER_CAN_OVERWRITE(stream)) {
            streambuffer_try_truncate(stream, options->flags, (length - bytes_written));
            continue;
        }
        
        // Perform the actual allocation
        if (!atomic_compare_exchange_strong(&stream->producer_index, 
                &write_index, __AdvanceIndex(stream->capacity, write_index, bytes_available))) {
            continue;
        }

        streambuffer_write_packet_data((void*)(casted_ptr + bytes_written), bytes_comitted,
            &(streambuffer_packet_ctx_t) { ._stream = stream, ._state = write_index });
        bytes_written += bytes_comitted;
        
        // Synchronize with other producers, we must wait for our turn to increament
        // the comitted index, otherwise we could end up telling readers that the wrong
        // index is readable. This can be skipped for single writer
        if (STREAMBUFFER_HAS_MULTIPLE_WRITERS(stream)) {
            unsigned int current_commit = atomic_load(&stream->producer_comitted_index);
            while (current_commit != write_index) {
                current_commit = atomic_load(&stream->producer_comitted_index);
            }
        }

        atomic_store(&stream->producer_comitted_index, __AdvanceIndex(stream->capacity, write_index, bytes_comitted));
        __WakeSleepers(stream, &stream->consumer_wait_word);
    }
    return bytes_written;
}

size_t
streambuffer_write_packet_start(
        _In_ streambuffer_t*            stream,
        _In_ size_t                     length,
        _In_ streambuffer_rw_options_t* options,
        _In_ streambuffer_packet_ctx_t* packetCtx)
{
    size_t                    bytes_allocated  = 0;
    streambuffer_rw_options_t blocking_options = { 0 };
    oserr_t                   oserr;
    size_t                    adjusted_length;
    sb_packethdr_t            header = { .packet_len = length };
    
    // A null options pointer means a blocking call without flags, deadline
    // or async context.
    if (options == NULL) {
        options = &blocking_options;
    }

    // Has the streambuffer been disabled?
    if (stream->options & STREAMBUFFER_DISABLED) {
        return 0;
    }

    // Guard against bad lengths
    if (!length || length > (stream->capacity - sizeof(sb_packethdr_t))) {
        return 0;
    }

    adjusted_length = length + sizeof(sb_packethdr_t);
    
    // Make sure we write all the bytes in one go
    while (!bytes_allocated) {
        // An ended stream takes no more packets.
        if (STREAMBUFFER_IS_ENDED(stream)) {
            break;
        }

        // when we check, we must check how many bytes are actually allocated, not committed
        // as we have to take into account current writers. The read index however
        // we have to only take into account how many bytes are actually read
        unsigned int write_index     = atomic_load(&stream->producer_index);
        unsigned int read_index      = atomic_load(&stream->consumer_comitted_index);
        size_t       bytes_available = MIN(
            bytes_writable(stream->capacity, read_index, write_index),
            adjusted_length);
        
        if (bytes_available < adjusted_length) {
            if (!STREAMBUFFER_CAN_BLOCK(options->flags)) {
                break;
            }
            
            oserr = __WaitForOtherSide(stream, &stream->producer_wait_word,
                &stream->consumer_comitted_index, read_index, options);
            if (oserr == OS_ETIMEOUT) {
                // The deadline passed. Waiting again would return at once and
                // keep the loop spinning.
                break;
            }
            continue; // Start over
        }
        
        // Perform the actual allocation
        if (!atomic_compare_exchange_strong(&stream->producer_index, 
                &write_index, __AdvanceIndex(stream->capacity, write_index, bytes_available))) {
            continue;
        }
        
        // Store base before writing the packet header
        packetCtx->_stream = stream;
        packetCtx->_base   = write_index;
        packetCtx->_state  = write_index;
        packetCtx->_length = header.packet_len;
        streambuffer_write_packet_data(
                &header,
                sizeof(sb_packethdr_t),
                packetCtx
        );
        bytes_allocated = header.packet_len;
    }
    return bytes_allocated;
}

oserr_t
streambuffer_wait_packet_room(
        _In_ streambuffer_t*            stream,
        _In_ size_t                     length,
        _In_ streambuffer_rw_options_t* options)
{
    streambuffer_rw_options_t blocking_options = { 0 };
    unsigned int              read_index;
    unsigned int              write_index;

    if (options == NULL) {
        options = &blocking_options;
    }

    // streambuffer_write_packet_start refuses these packets for good, so there
    // is no room to wait for. The capacity can be smaller than a packet header.
    if ((stream->options & STREAMBUFFER_DISABLED) || STREAMBUFFER_IS_ENDED(stream)) {
        return OS_EINVALPARAMS;
    }
    if (!length || stream->capacity < sizeof(sb_packethdr_t) ||
        length > (stream->capacity - sizeof(sb_packethdr_t))) {
        return OS_EINVALPARAMS;
    }

    // Read the read index first. If other writers and the reader move on between
    // the two loads, the room can then only look too small, and the wait below
    // sees that the read index changed. The other order could pair an old write
    // index with a newer read index, and sleep on a ring that is empty.
    read_index  = atomic_load(&stream->consumer_comitted_index);
    write_index = atomic_load(&stream->producer_index);
    if (bytes_writable(stream->capacity, read_index, write_index) >= length + sizeof(sb_packethdr_t)) {
        return OS_EOK;
    }
    return __WaitForOtherSide(stream, &stream->producer_wait_word,
        &stream->consumer_comitted_index, read_index, options);
}

void
streambuffer_write_packet_data(
        _In_ void*                      buffer,
        _In_ size_t                     length,
        _In_ streambuffer_packet_ctx_t* packetCtx)
{
    streambuffer_t* stream        = packetCtx->_stream;
    uint8_t*        casted_ptr = (uint8_t*)buffer;
    size_t          capacity = stream->capacity;
    unsigned int    write_index = (packetCtx->_state % capacity);
    size_t          chunk;

    // Packet data occupies at most two contiguous ring spans. Keep the loop
    // valid for callers that pass a larger range as well.
    while (length != 0) {
        chunk = MIN(length, capacity - write_index);
        memcpy(&stream->buffer[write_index], casted_ptr, chunk);
        casted_ptr += chunk;
        length -= chunk;
        write_index = (write_index + chunk) % capacity;
    }

    packetCtx->_state = write_index;
}

void
streambuffer_write_packet_end(
        _In_ streambuffer_packet_ctx_t* packetCtx)
{
    streambuffer_t*     stream = packetCtx->_stream;
    size_t              adjusted_length;
    
    // Synchronize with other producers, we must wait for our turn to increament
    // the comitted index, otherwise we could end up telling readers that the wrong
    // index is readable. This can be skipped for single writer
    if (STREAMBUFFER_HAS_MULTIPLE_WRITERS(stream)) {
        unsigned int write_index    = packetCtx->_base;
        unsigned int current_commit = atomic_load(&stream->producer_comitted_index);
        while (current_commit != write_index) {
            current_commit = atomic_load(&stream->producer_comitted_index);
        }
    }

    adjusted_length = packetCtx->_length + sizeof(sb_packethdr_t);
    atomic_store(
        &stream->producer_comitted_index,
        __AdvanceIndex(stream->capacity, packetCtx->_base, adjusted_length)
    );
    __WakeSleepers(stream, &stream->consumer_wait_word);
}

size_t
streambuffer_stream_in(
        _In_ streambuffer_t*            stream,
        _In_ void*                      buffer,
        _In_ size_t                     length,
        _In_ streambuffer_rw_options_t* options)
{
    uint8_t*                  casted_ptr       = (uint8_t*)buffer;
    size_t                    bytes_read       = 0;
    streambuffer_rw_options_t blocking_options = { 0 };
    oserr_t                   oserr;
    dstrace("[streambuffer_stream_in] 0x%" PRIxIN ", length %" PRIuIN ", options 0x%x",
        buffer, length, options);
    //streambuffer_dump(stream);
    
    // A null options pointer means a blocking call without flags, deadline
    // or async context.
    if (options == NULL) {
        options = &blocking_options;
    }

    // Has the streambuffer been disabled?
    if (stream->options & STREAMBUFFER_DISABLED) {
        return 0;
    }

    // Make sure there are bytes to read
    while (bytes_read < length) {
        // Read the end flag before the indices. Every byte was committed before
        // the stream was ended, so the indices read after the flag hold them all.
        int          ended           = STREAMBUFFER_IS_ENDED(stream);

        // when we check, we must check how many bytes are actually allocated, not currently comitted
        // as we have to take into account current readers. The write-index however
        // we have to only take into account how many bytes are actually comitted
        unsigned int write_index     = atomic_load(&stream->producer_comitted_index);
        unsigned int read_index      = atomic_load(&stream->consumer_index);
        size_t       bytes_available = MIN(
            bytes_readable(stream->capacity, read_index, write_index), 
            length - bytes_read);
        size_t       bytes_comitted  = bytes_available;

        // No more bytes come to an ended stream, so the bytes that are left are
        // taken even when they are fewer than asked for.
        if (!STREAMBUFFER_CAN_READ(options->flags, bytes_available, (length - bytes_read)) &&
            !(ended && bytes_available != 0)) {
            if (ended || !STREAMBUFFER_CAN_BLOCK(options->flags)) {
                break;
            }
            
            oserr = __WaitForOtherSide(stream, &stream->consumer_wait_word,
                &stream->producer_comitted_index, write_index, options);
            if (oserr == OS_ETIMEOUT) {
                // The deadline passed. Waiting again would return at once and
                // keep the loop spinning.
                break;
            }
            continue; // Start over
        }

        // A peek copies the bytes without removing them from the stream. It is
        // done in a single pass, because a second pass would read the same bytes
        // again. Only use it when there is a single reader, otherwise another
        // reader can remove the bytes while they are being copied.
        if (options->flags & STREAMBUFFER_PEEK) {
            streambuffer_read_packet_data(casted_ptr, bytes_comitted,
                &(streambuffer_packet_ctx_t) { ._stream = stream, ._state = read_index });
            bytes_read = bytes_comitted;
            break;
        }

        // Perform the actual allocation
        if (!atomic_compare_exchange_strong(&stream->consumer_index, 
                &read_index, __AdvanceIndex(stream->capacity, read_index, bytes_available))) {
            continue;
        }
        
        streambuffer_read_packet_data(casted_ptr + bytes_read, bytes_comitted,
            &(streambuffer_packet_ctx_t) { ._stream = stream, ._state = read_index });
        bytes_read += bytes_comitted;
        
        // Synchronize with other consumers, we must wait for our turn to increament
        // the comitted index, otherwise we could end up telling writers that the wrong
        // index is writable. This can be skipped for single reader
        if (STREAMBUFFER_HAS_MULTIPLE_READERS(stream)) {
            unsigned int current_commit = atomic_load(&stream->consumer_comitted_index);
            while (current_commit != read_index) {
                current_commit = atomic_load(&stream->consumer_comitted_index);
            }
        }

        atomic_store(&stream->consumer_comitted_index, __AdvanceIndex(stream->capacity, read_index, bytes_comitted));
        __WakeSleepers(stream, &stream->producer_wait_word);
        break;
    }
    return bytes_read;
}

size_t
streambuffer_read_packet_start(
        _In_ streambuffer_t*            stream,
        _In_ streambuffer_rw_options_t* options,
        _In_ streambuffer_packet_ctx_t* packetCtx)
{
    size_t                    bytes_read       = 0;
    streambuffer_rw_options_t blocking_options = { 0 };
    sb_packethdr_t            header;
    oserr_t                   oserr;
    //streambuffer_dump(stream);
    
    // A null options pointer means a blocking call without flags, deadline
    // or async context.
    if (options == NULL) {
        options = &blocking_options;
    }

    // Has the streambuffer been disabled?
    if (stream->options & STREAMBUFFER_DISABLED) {
        return 0;
    }

    // Make sure there are bytes to read
    while (!bytes_read) {
        // Read the end flag before the indices, so a packet committed before
        // the stream was ended is seen.
        int          ended           = STREAMBUFFER_IS_ENDED(stream);

        // when we check, we must check how many bytes are actually allocated, not currently comitted
        // as we have to take into account current readers. The write-index however
        // we have to only take into account how many bytes are actually comitted
        unsigned int write_index     = atomic_load(&stream->producer_comitted_index);
        unsigned int read_index      = atomic_load(&stream->consumer_index);
        size_t       bytes_available = bytes_readable(stream->capacity, read_index, write_index);
        size_t       length          = sizeof(sb_packethdr_t);
        
        // Validate that it is indeed a header we are looking at, and then readjust
        // the number of bytes available, since we want to block as long as the entire packet
        // is not written into the pipe
        if (bytes_available >= sizeof(sb_packethdr_t)) {
            streambuffer_read_packet_data(
                    &header,
                    sizeof(sb_packethdr_t),
                    &(streambuffer_packet_ctx_t) {
                        ._stream = stream,
                        ._state = read_index,
                    }
            );

            // The writer may be another process, so the length can be any value.
            // Refuse one that streambuffer_write_packet_start does not write. This
            // is checked before the header size is added, as the sum can overflow.
            if (header.packet_len == 0 || header.packet_len > (stream->capacity - sizeof(sb_packethdr_t))) {
                // Another reader may have taken the packet while the header was
                // read, and a writer may have used the room again. The length is
                // only bad when the read index has not moved. This writes the same
                // index back, so nothing is taken from the stream.
                if (!atomic_compare_exchange_strong(&stream->consumer_index,
                        &read_index, read_index)) {
                    continue;
                }

                // The header stays where it is, so waiting would not help.
                break;
            }
            length = header.packet_len + sizeof(sb_packethdr_t);
        }
        bytes_available = MIN(bytes_available, length);
        
        if (bytes_available < length) {
            // No more packets come to an ended stream.
            if (ended || !STREAMBUFFER_CAN_BLOCK(options->flags)) {
                break;
            }
            
            oserr = __WaitForOtherSide(stream, &stream->consumer_wait_word,
                &stream->producer_comitted_index, write_index, options);
            if (oserr == OS_ETIMEOUT) {
                // The deadline passed before a whole packet arrived. Waiting
                // again would return at once and keep the loop spinning.
                break;
            }
            continue; // Start over
        }
        
        // Perform the actual allocation if PEEK was not specified.
        if (!(options->flags & STREAMBUFFER_PEEK)) {
            if (!atomic_compare_exchange_strong(&stream->consumer_index, 
                    &read_index, __AdvanceIndex(stream->capacity, read_index, bytes_available))) {
                continue;
            }
        }

        // Set the base at the actual base, but adjust the state_index so the user
        // of this do not read the sb_packethdr_t instance
        bytes_read = bytes_available - sizeof(sb_packethdr_t);
        packetCtx->_stream = stream;
        packetCtx->_base   = read_index;
        packetCtx->_state  = __AdvanceIndex(stream->capacity, read_index, sizeof(sb_packethdr_t));
        packetCtx->_length = bytes_read;
    }
    return bytes_read;
}

void
streambuffer_read_packet_data(
        _In_ void*                      buffer,
        _In_ size_t                     length,
        _In_ streambuffer_packet_ctx_t* packetCtx)
{
    streambuffer_t* stream = packetCtx->_stream;
    uint8_t*        casted_ptr = (uint8_t*)buffer;
    unsigned int    read_index = (packetCtx->_state % stream->capacity);
    size_t          chunk;

    // Write the data to the provided buffer
    while (length != 0) {
        chunk = MIN(length, stream->capacity - read_index);
        memcpy(casted_ptr, &stream->buffer[read_index], chunk);
        casted_ptr += chunk;
        length -= chunk;
        read_index = (read_index + chunk) % stream->capacity;
    }

    packetCtx->_state = read_index;
}

void
streambuffer_read_packet_end(
        _In_ streambuffer_packet_ctx_t* packetCtx)
{
    streambuffer_t*     stream = packetCtx->_stream;

    // Synchronize with other consumers, we must wait for our turn to increament
    // the comitted index, otherwise we could end up telling writers that the wrong
    // index is writable. This can be skipped for single reader
    if (STREAMBUFFER_HAS_MULTIPLE_READERS(stream)) {
        unsigned int read_index     = packetCtx->_base;
        unsigned int current_commit = atomic_load(&stream->consumer_comitted_index);
        while (current_commit != read_index) {
            current_commit = atomic_load(&stream->consumer_comitted_index);
        }
    }

    // Take into account an invisible instance of sb_packethdr_t
    packetCtx->_length += sizeof(sb_packethdr_t);
    
    atomic_store(
        &stream->consumer_comitted_index,
        __AdvanceIndex(
            stream->capacity,
            packetCtx->_base,
            packetCtx->_length
        )
    );
    __WakeSleepers(stream, &stream->producer_wait_word);
}

int
streambuffer_packet_spans(
        _In_  streambuffer_packet_ctx_t* packetCtx,
        _In_  size_t                     length,
        _Out_ streambuffer_span_t        spans[2])
{
    streambuffer_t* stream = packetCtx->_stream;
    int             count;

    // The bytes start at the current position of the context. The context
    // moves past them. A length of zero leaves the context alone.
    count = __RingSpans(stream, packetCtx->_state, 0, length, spans);
    if (count == 0) {
        return 0;
    }

    packetCtx->_state = (unsigned int)((packetCtx->_state % stream->capacity + length) % stream->capacity);
    return count;
}

int
streambuffer_stream_peek_spans(
        _In_  streambuffer_t*     stream,
        _In_  size_t              offset,
        _In_  size_t              length,
        _Out_ streambuffer_span_t spans[2])
{
    unsigned int write_index = atomic_load(&stream->producer_comitted_index);
    unsigned int read_index  = atomic_load(&stream->consumer_index);
    size_t       readable    = bytes_readable(stream->capacity, read_index, write_index);

    // Written so offset + length cannot overflow.
    if (length == 0 || offset > readable || length > readable - offset) {
        return 0;
    }
    return __RingSpans(stream, read_index, offset, length, spans);
}

size_t
streambuffer_stream_consume(
        _In_ streambuffer_t* stream,
        _In_ size_t          length)
{
    unsigned int write_index = atomic_load(&stream->producer_comitted_index);
    unsigned int read_index  = atomic_load(&stream->consumer_index);
    size_t       removed     = MIN(bytes_readable(stream->capacity, read_index, write_index), length);
    unsigned int next_index;

    if (removed == 0) {
        return 0;
    }

    // There is one reader, so nobody else moves the read indices. The
    // committed index tells writers that the room is free again.
    next_index = __AdvanceIndex(stream->capacity, read_index, removed);
    atomic_store(&stream->consumer_index, next_index);
    atomic_store(&stream->consumer_comitted_index, next_index);
    __WakeSleepers(stream, &stream->producer_wait_word);
    return removed;
}

int
streambuffer_stream_reserve_spans(
        _In_  streambuffer_t*     stream,
        _In_  size_t              offset,
        _In_  size_t              length,
        _Out_ streambuffer_span_t spans[2])
{
    unsigned int write_index = atomic_load(&stream->producer_index);
    unsigned int read_index  = atomic_load(&stream->consumer_comitted_index);
    size_t       room        = bytes_writable(stream->capacity, read_index, write_index);

    // Written so offset + length cannot overflow.
    if (length == 0 || offset > room || length > room - offset) {
        return 0;
    }
    return __RingSpans(stream, write_index, offset, length, spans);
}

size_t
streambuffer_stream_commit(
        _In_ streambuffer_t* stream,
        _In_ size_t          length)
{
    unsigned int write_index = atomic_load(&stream->producer_index);
    unsigned int read_index  = atomic_load(&stream->consumer_comitted_index);
    size_t       committed   = MIN(bytes_writable(stream->capacity, read_index, write_index), length);
    unsigned int next_index;

    if (committed == 0) {
        return 0;
    }

    // There is one writer, so nobody else moves the write indices. The
    // committed index tells readers that the bytes are there.
    next_index = __AdvanceIndex(stream->capacity, write_index, committed);
    atomic_store(&stream->producer_index, next_index);
    atomic_store(&stream->producer_comitted_index, next_index);
    __WakeSleepers(stream, &stream->consumer_wait_word);
    return committed;
}

void
streambuffer_end(
        _In_ streambuffer_t* stream)
{
    // Set the flag before reading the wait words. A sleeper sets its bit
    // before it reads the flag, so one of the two sees the other.
    atomic_fetch_or(&stream->options, STREAMBUFFER_ENDED);
    __WakeSleepers(stream, &stream->consumer_wait_word);
    __WakeSleepers(stream, &stream->producer_wait_word);
}

#if 0
int main()
{
    cout << "read: 0, write: 15 == " << bytes_readable(128, 0, 15) << endl; // == 15
    cout << "read: 120, write: 130 == " << bytes_readable(128, 120, 130) << endl; // == 10
    cout << "read: 130, write: 200 == " << bytes_readable(128, 130, 200) << endl; // == 70
    cout << "read: 20, write: 15 == " << bytes_readable(128, 20, 15) << endl; // == 0

    // test rollover
    unsigned int almost_at_max = UINT_MAX - 15;
    cout << "read: " << almost_at_max << ", write: 15 == " << bytes_readable(128, almost_at_max, 15) << endl << endl; // == 30
    
    cout << "write: 0, read: 15 == " << bytes_writable(128, 15, 0) << endl; // == 128
    cout << "write: 120, read: 130 == " << bytes_writable(128, 130, 120) << endl; // == 128
    cout << "write: 200, read: 130 == " << bytes_writable(128, 130, 200) << endl; // == 58
    cout << "write: 20, read: 15 == " << bytes_writable(128, 15, 20) << endl; // == 123
    
    // test rollover
    almost_at_max = UINT_MAX - 15;
    cout << "read: " << almost_at_max << ", write: 15 == " << bytes_writable(128, almost_at_max, 15) << endl; // == 98
    return 0;
}
#endif

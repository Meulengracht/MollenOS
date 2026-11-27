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
 * Fixed-size byte queue (a ring buffer) for the receive and transmit sides of
 * a port. Bytes leave in the order they were added. The queue never grows,
 * so callers check the free space and decide what to do with bytes that do
 * not fit. It has no lock of its own: the port lock protects it.
 */

#ifndef __PL011_BUFFER_H__
#define __PL011_BUFFER_H__

#include <os/osdefs.h>

// Bytes each queue holds. A power of two, so positions wrap with a mask.
#define PL011_BUFFER_SIZE 4096U
#define PL011_BUFFER_MASK (PL011_BUFFER_SIZE - 1U)

/**
 * @brief Byte queue storage. Head is where the next byte is added and Tail
 * where the next byte is taken, both counted from the start of Data. Count
 * is the number of bytes waiting, so Head equals (Tail + Count) masked.
 * Zeroed storage is an empty queue.
 */
typedef struct Pl011Buffer {
    uint8_t  Data[PL011_BUFFER_SIZE];
    uint32_t Head;
    uint32_t Tail;
    uint32_t Count;
} Pl011Buffer_t;

/**
 * @brief Number of bytes waiting in the queue.
 */
__EXTERN uint32_t
Pl011BufferCount(
    _In_ const Pl011Buffer_t* buffer);

/**
 * @brief Number of bytes that can still be added.
 */
__EXTERN uint32_t
Pl011BufferSpace(
    _In_ const Pl011Buffer_t* buffer);

/**
 * @brief Add one byte at the end of the queue.
 * @param buffer Queue to add to.
 * @param value Byte to add.
 * @return OS_EOK, or OS_EBUFFER when the queue is full. The queue is
 *         unchanged on failure.
 */
__EXTERN oserr_t
Pl011BufferPush(
    _InOut_ Pl011Buffer_t* buffer,
    _In_    uint8_t        value);

/**
 * @brief Add as many bytes as fit at the end of the queue.
 * @param buffer Queue to add to.
 * @param data Bytes to add, readable for length bytes.
 * @param length Number of bytes offered.
 * @return Number of bytes added, from the start of data.
 */
__EXTERN uint32_t
Pl011BufferWrite(
    _InOut_ Pl011Buffer_t* buffer,
    _In_    const uint8_t* data,
    _In_    uint32_t       length);

/**
 * @brief Look at the first byte of the queue without taking it.
 * @param buffer Queue to read. Must not be empty.
 * @return The byte that Pl011BufferDrop would remove next.
 */
__EXTERN uint8_t
Pl011BufferPeek(
    _In_ const Pl011Buffer_t* buffer);

/**
 * @brief Remove the first byte of the queue.
 * @param buffer Queue to change. Must not be empty.
 */
__EXTERN void
Pl011BufferDrop(
    _InOut_ Pl011Buffer_t* buffer);

/**
 * @brief Take up to length bytes from the start of the queue.
 * @param buffer Queue to take from.
 * @param data Receives the bytes, writable for length bytes.
 * @param length Most bytes to take.
 * @return Number of bytes taken.
 */
__EXTERN uint32_t
Pl011BufferRead(
    _InOut_ Pl011Buffer_t* buffer,
    _Out_   uint8_t*       data,
    _In_    uint32_t       length);

#endif //!__PL011_BUFFER_H__

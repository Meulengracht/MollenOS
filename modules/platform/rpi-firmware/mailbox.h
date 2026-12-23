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
 * Mailbox transport of the Raspberry Pi firmware driver (brcm,bcm2835-mbox).
 *
 * Register window, 0x40 bytes, 32-bit accesses only:
 *   0x00 MAIL0 read     answers from the firmware (read mailbox)
 *   0x18 MAIL0 status   bit 30: the read mailbox is empty
 *   0x1C MAIL0 config   bit 0: interrupt when the read mailbox has data
 *   0x20 MAIL1 write    messages to the firmware (write mailbox)
 *   0x38 MAIL1 status   bit 31: the write mailbox is full
 *
 * A message is one 32-bit word: the device address of a 16-byte aligned
 * buffer in the upper 28 bits and the channel in the low 4 bits. The firmware
 * answers with the same word on the read mailbox once it has written its
 * answer into the buffer.
 *
 * Message slots:
 * The driver's DMA page is cut into RPI_MAILBOX_SLOT_SIZE byte slots, and
 * each call uses one slot. A call that times out leaves its slot "waiting":
 * the firmware may still write into it and answer it later. A waiting slot is
 * not used again until its answer has been read. Since every slot has its own
 * address, the answer word tells which call it belongs to. That way a late
 * answer is never taken for the answer of a later call, and the firmware
 * never writes into a slot that a later call is filling in.
 *
 * Callers serialize all calls on one mailbox (the firmware's CallLock).
 */

#ifndef __RPI_FIRMWARE_MAILBOX_H__
#define __RPI_FIRMWARE_MAILBOX_H__

#include <ddk/io.h>
#include <os/osdefs.h>

#include "log.h"

// Size of the register window and the registers in it.
#define RPI_MAILBOX_WINDOW_SIZE   0x40U
#define RPI_MAILBOX_MAIL0_READ    0x00U
#define RPI_MAILBOX_MAIL0_STATUS  0x18U
#define RPI_MAILBOX_MAIL0_CONFIG  0x1CU
#define RPI_MAILBOX_MAIL1_WRITE   0x20U
#define RPI_MAILBOX_MAIL1_STATUS  0x38U

// Status register bits.
#define RPI_MAILBOX_STATUS_FULL   0x80000000U
#define RPI_MAILBOX_STATUS_EMPTY  0x40000000U

// The property channel, and the channel field of a message word. The rest of
// the word is the buffer address, so buffers must be 16-byte aligned.
#define RPI_MAILBOX_CHANNEL_PROPERTY 8U
#define RPI_MAILBOX_CHANNEL_MASK     0xFU

// Bytes per message slot. A multiple of 16, so every slot is a valid buffer
// address. The largest message the driver sends is 48 bytes.
#define RPI_MAILBOX_SLOT_SIZE     64U

// At most this many slots are used, one bit each in WaitingSlots.
#define RPI_MAILBOX_MAX_SLOTS     64U

// Deadline of one call that serves a GPIO or clock request, in
// microseconds, from the start of the call to the answer. A firmware property call
// normally finishes well within a millisecond, a clock change within a few.
// deviced gives each GPIO or clock request
// DM_CONTROLLER_CALL_DEADLINE_MS (1000 ms). Setting a GPIO direction
// and raising a clock rate take two calls each. Two calls of 20 ms take
// 40 ms, which leaves 960 ms for IPC and for scheduling the driver.
#define RPI_MAILBOX_CALL_DEADLINE_US 20000U

// Deadline of the one call that tells the firmware to stop driving the
// display, in microseconds. This is the only request with a longer deadline.
// On a Pi 4 with a screen on HDMI1 (2026-12-20) the firmware had a picture
// up and did not answer this call within 20 ms. It then answered nothing for
// at least 240 ms more, so the next two clock requests timed out as well.
// With no screen at boot the same call was answered within 20 ms. Linux
// (branch rpi-6.12.y, rpi_firmware_transaction in
// drivers/firmware/raspberrypi.c) waits 3 seconds for every firmware call
// and does not retry. deviced waits DM_CONTROLLER_DISPLAY_STOP_DEADLINE_MS
// (3500 ms) for this request. While the call waits, CallLock and the device's
// ServeLock are held, so every other request to this driver waits too.
#define RPI_MAILBOX_DISPLAY_STOP_DEADLINE_US 3000000U

// Deadline of one call during setup, in microseconds. No request of deviced
// waits for setup, so the 1000 ms above do not limit it. Right after boot the
// firmware can be slow: on the Compute Module 5 it left the first call
// without an answer for more than 20 ms in two boots, and the driver then
// gave the device up, so no firmware clock had an owner. Linux (branch
// rpi-6.12.y) waits 3 seconds for every firmware call
// (rpi_firmware_transaction in drivers/firmware/raspberrypi.c).
#define RPI_MAILBOX_SETUP_DEADLINE_US 1000000U

// Polling: in the first RPI_MAILBOX_BUSY_PHASE_US of a call the status is
// read every RPI_MAILBOX_BUSY_INTERVAL_US with a busy wait, which covers a
// normal call with little delay. After that the call is a slow one, and the
// job sleeps RPI_MAILBOX_SLEEP_INTERVAL_US between reads, so a slow firmware
// does not hold a CPU. This follows the SDHCI polling rule (busy first, then
// sleep), with smaller numbers because a property call is shorter.
#define RPI_MAILBOX_BUSY_PHASE_US     1000U
#define RPI_MAILBOX_BUSY_INTERVAL_US  10U
#define RPI_MAILBOX_SLEEP_INTERVAL_US 1000U

// Most answers one drain reads before it gives up. The read mailbox holds 8
// words, so this empties a full mailbox twice over.
#define RPI_MAILBOX_DRAIN_LIMIT   16U

/**
 * @brief State of the mailbox transport.
 * Registers must stay acquired and Buffer must stay allocated while any slot
 * waits, because the firmware may still write into it.
 */
typedef struct RpiMailbox {
    // Register window, acquired and mapped.
    DeviceIo_t*   Registers;
    // CPU view of the message page.
    uint8_t*      Buffer;
    // Device address of the message page. 16-byte aligned, and the whole
    // page lies below 4 GiB.
    uint32_t      BufferAddress;
    // Number of slots in the page, at most RPI_MAILBOX_MAX_SLOTS.
    uint32_t      SlotCount;
    // Bit n is set while slot n waits for the answer to a call that ended
    // without it.
    uint64_t      WaitingSlots;
    // Repeat check for the warnings about stale answers.
    RpiLogLimit_t DrainLimit;
} RpiMailbox_t;

/**
 * @brief Set up the transport over an acquired register window and a DMA
 * page, switch the "has data" interrupt off (the driver polls), and read and
 * drop whatever answers the read mailbox still holds from earlier users,
 * such as the boot loader.
 *
 * @param mailbox State to set up.
 * @param registers Acquired register window of at least RPI_MAILBOX_WINDOW_SIZE bytes.
 * @param buffer CPU view of the message page.
 * @param bufferSize Size of the page in bytes, at least RPI_MAILBOX_SLOT_SIZE.
 * @param bufferAddress Device address of the page.
 * @return OS_EOK, or OS_ENOTSUPPORTED when the page is too small, not 16-byte
 *         aligned or not entirely below 4 GiB.
 */
__EXTERN oserr_t
RpiMailboxInitialize(
    _In_ RpiMailbox_t* mailbox,
    _In_ DeviceIo_t*   registers,
    _In_ void*         buffer,
    _In_ size_t        bufferSize,
    _In_ uint64_t      bufferAddress);

/**
 * @brief Pick a slot for the next call: the lowest slot that does not wait
 * for a late answer. Answers already in the read mailbox are read first, so
 * slots whose late answer came are free again.
 *
 * @param mailbox Transport state.
 * @param slotOut Receives the slot number.
 * @param dataOut Receives the CPU address of the slot, RPI_MAILBOX_SLOT_SIZE bytes.
 * @param failureOut Set to RpiFailureNoSlot when every slot waits.
 * @return OS_EOK, or OS_EBUSY when every slot waits for a late answer.
 */
__EXTERN oserr_t
RpiMailboxTakeSlot(
    _In_  RpiMailbox_t* mailbox,
    _Out_ uint32_t*     slotOut,
    _Out_ void**        dataOut,
    _Out_ RpiFailure_t* failureOut);

/**
 * @brief Send the message in one slot to the property channel and wait for
 * its answer, within the given deadline.
 *
 * The slot must be filled in. This issues a write barrier before the message
 * word goes to MAIL1, and a read barrier after the matching answer word was
 * read, so the slot can be read once this returns OS_EOK. Answers in MAIL0
 * that name a waiting slot free that slot and the wait goes on.
 *
 * @param mailbox Transport state.
 * @param slot Slot from RpiMailboxTakeSlot.
 * @param deadlineUs Longest time the call may take, in microseconds, from
 *                   its start to the answer: RPI_MAILBOX_CALL_DEADLINE_US
 *                   for a GPIO or clock request,
 *                   RPI_MAILBOX_DISPLAY_STOP_DEADLINE_US for the display
 *                   stop, RPI_MAILBOX_SETUP_DEADLINE_US in setup.
 * @param failureOut What went wrong, when the call fails.
 * @return OS_EOK when the answer for this slot came.
 *         OS_ETIMEOUT when MAIL1 stayed full (nothing was sent) or the
 *         answer did not come in time (the slot now waits).
 *         OS_EPROTOCOL when MAIL0 gave a word for another channel or for an
 *         address that is no slot waiting for an answer. The slot now waits,
 *         because the firmware may still answer it.
 */
__EXTERN oserr_t
RpiMailboxCall(
    _In_  RpiMailbox_t* mailbox,
    _In_  uint32_t      slot,
    _In_  uint32_t      deadlineUs,
    _Out_ RpiFailure_t* failureOut);

/**
 * @brief Read every answer the read mailbox holds, up to
 * RPI_MAILBOX_DRAIN_LIMIT. An answer for a waiting slot frees that slot. Any
 * other answer is dropped with a warning.
 * @param mailbox Transport state.
 */
__EXTERN void
RpiMailboxDrain(
    _In_ RpiMailbox_t* mailbox);

/**
 * @brief Tell whether any slot still waits for a late answer. The page must
 * not be freed while one does.
 * @param mailbox Transport state.
 * @return true when a slot waits.
 */
__EXTERN bool
RpiMailboxHasWaitingSlots(
    _In_ const RpiMailbox_t* mailbox);

#endif //!__RPI_FIRMWARE_MAILBOX_H__

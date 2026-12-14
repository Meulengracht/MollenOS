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
 * Mailbox transport: one message out on MAIL1, its answer back on MAIL0,
 * by polling the status registers under a deadline. See mailbox.h for the
 * registers and for how message slots keep late answers apart.
 *
 * Only register accesses, the time helpers of ddk/time.h and usched, and
 * logging are used here.
 * None of them calls deviced, so a call can run while a GPIO or clock
 * request is handled.
 */

#include <os/barrier.h>
#include <os/usched/job.h>
#include <ddk/time.h>
#include <ddk/utils.h>
#include <errno.h>

#include "mailbox.h"

// The mailbox registers only take 32-bit accesses.
#define __REGISTER_WIDTH sizeof(uint32_t)

static uint32_t
__ReadRegister(
    _In_ RpiMailbox_t* mailbox,
    _In_ size_t        offset)
{
    return (uint32_t)DeviceIoRead(mailbox->Registers, offset, __REGISTER_WIDTH);
}

static oserr_t
__WriteRegister(
    _In_ RpiMailbox_t* mailbox,
    _In_ size_t        offset,
    _In_ uint32_t      value)
{
    return DeviceIoWrite(mailbox->Registers, offset, value, __REGISTER_WIDTH);
}

static uint32_t
__SlotWord(
    _In_ const RpiMailbox_t* mailbox,
    _In_ uint32_t            slot)
{
    return (mailbox->BufferAddress + slot * RPI_MAILBOX_SLOT_SIZE) | RPI_MAILBOX_CHANNEL_PROPERTY;
}

// Finds the slot a MAIL0 word names. Returns false for another channel, an
// address outside the page, or an address inside a slot instead of at its
// start.
static bool
__SlotOfWord(
    _In_  const RpiMailbox_t* mailbox,
    _In_  uint32_t            word,
    _Out_ uint32_t*           slotOut)
{
    uint32_t address = word & ~RPI_MAILBOX_CHANNEL_MASK;
    uint32_t offset;

    if ((word & RPI_MAILBOX_CHANNEL_MASK) != RPI_MAILBOX_CHANNEL_PROPERTY || address < mailbox->BufferAddress) {
        return false;
    }
    offset = address - mailbox->BufferAddress;
    if (offset % RPI_MAILBOX_SLOT_SIZE != 0 || offset / RPI_MAILBOX_SLOT_SIZE >= mailbox->SlotCount) {
        return false;
    }
    *slotOut = offset / RPI_MAILBOX_SLOT_SIZE;
    return true;
}

static bool
__SlotWaits(
    _In_ const RpiMailbox_t* mailbox,
    _In_ uint32_t            slot)
{
    return (mailbox->WaitingSlots & (1ULL << slot)) != 0;
}

// Takes one word that is not the answer the current call waits for. A late
// answer frees its slot. Returns false for a word that belongs to no waiting
// slot.
static bool
__TakeLateAnswer(
    _In_ RpiMailbox_t* mailbox,
    _In_ uint32_t      word)
{
    uint32_t slot;

    if (!__SlotOfWord(mailbox, word, &slot) || !__SlotWaits(mailbox, slot)) {
        return false;
    }
    mailbox->WaitingSlots &= ~(1ULL << slot);
    return true;
}

static void
__WarnDropped(
    _In_ RpiMailbox_t* mailbox,
    _In_ uint32_t      word)
{
    uint32_t heldBack;

    if (RpiLogShouldWrite(&mailbox->DrainLimit, 0, word, (uint32_t)RpiFailureWrongAnswer, &heldBack)) {
        WARNING("RPI-FW: dropped mailbox answer 0x%08x that belongs to no call, %u repeats not logged",
            word, heldBack);
    }
}

void
RpiMailboxDrain(
    _In_ RpiMailbox_t* mailbox)
{
    uint32_t word;

    // A word is read only after the status showed one, never from an empty
    // mailbox. The limit stops the loop if the firmware keeps sending.
    for (uint32_t i = 0; i < RPI_MAILBOX_DRAIN_LIMIT; i++) {
        if (__ReadRegister(mailbox, RPI_MAILBOX_MAIL0_STATUS) & RPI_MAILBOX_STATUS_EMPTY) {
            return;
        }
        word = __ReadRegister(mailbox, RPI_MAILBOX_MAIL0_READ);
        if (!__TakeLateAnswer(mailbox, word)) {
            __WarnDropped(mailbox, word);
        }
    }
}

bool
RpiMailboxHasWaitingSlots(
    _In_ const RpiMailbox_t* mailbox)
{
    return mailbox->WaitingSlots != 0;
}

oserr_t
RpiMailboxInitialize(
    _In_ RpiMailbox_t* mailbox,
    _In_ DeviceIo_t*   registers,
    _In_ void*         buffer,
    _In_ size_t        bufferSize,
    _In_ uint64_t      bufferAddress)
{
    size_t  slotCount = bufferSize / RPI_MAILBOX_SLOT_SIZE;
    oserr_t oserr;

    // The answer word carries the address in its upper 28 bits, so the
    // page must be 16-byte aligned and lie entirely below 4 GiB.
    if (slotCount == 0 || (bufferAddress & RPI_MAILBOX_CHANNEL_MASK) != 0 ||
        bufferAddress + bufferSize - 1 > UINT32_MAX) {
        ERROR("RPI-FW: message page at device address 0x%llx, %zu bytes, cannot be sent to the firmware",
            (unsigned long long)bufferAddress, bufferSize);
        return OS_ENOTSUPPORTED;
    }
    if (slotCount > RPI_MAILBOX_MAX_SLOTS) {
        slotCount = RPI_MAILBOX_MAX_SLOTS;
    }

    mailbox->Registers = registers;
    mailbox->Buffer = buffer;
    mailbox->BufferAddress = (uint32_t)bufferAddress;
    mailbox->SlotCount = (uint32_t)slotCount;
    mailbox->WaitingSlots = 0;
    mailbox->DrainLimit = (RpiLogLimit_t) { 0 };

    // The driver polls, so the "has data" interrupt stays off.
    oserr = __WriteRegister(mailbox, RPI_MAILBOX_MAIL0_CONFIG, 0);
    if (oserr != OS_EOK) {
        ERROR("RPI-FW: switching the mailbox interrupt off failed: %u", oserr);
        return oserr;
    }

    // A boot loader may have left answers behind. No slot waits yet, so
    // every word read here is dropped.
    RpiMailboxDrain(mailbox);
    return OS_EOK;
}

oserr_t
RpiMailboxTakeSlot(
    _In_  RpiMailbox_t* mailbox,
    _Out_ uint32_t*     slotOut,
    _Out_ void**        dataOut,
    _Out_ RpiFailure_t* failureOut)
{
    // Late answers that came since the last call free their slots first.
    if (mailbox->WaitingSlots != 0) {
        RpiMailboxDrain(mailbox);
    }

    for (uint32_t slot = 0; slot < mailbox->SlotCount; slot++) {
        if (!__SlotWaits(mailbox, slot)) {
            *slotOut = slot;
            *dataOut = mailbox->Buffer + slot * RPI_MAILBOX_SLOT_SIZE;
            return OS_EOK;
        }
    }
    *failureOut = (RpiFailure_t) { RpiFailureNoSlot, mailbox->SlotCount };
    return OS_EBUSY;
}

// Waits between two status reads: a busy wait at first, a sleep once the call
// has run past the busy phase.
static void
__Pause(
    _In_ uint64_t startUs)
{
    oserr_t oserr;

    // A wait that fails or ends early only makes the next status read come
    // sooner. The deadline is checked against the clock, so it still holds.
    if (DDKGetTimeUs(OSTimeSource_MONOTONIC) - startUs < RPI_MAILBOX_BUSY_PHASE_US) {
        oserr = DDKStallUs(RPI_MAILBOX_BUSY_INTERVAL_US);
        if (oserr != OS_EOK) {
            WARNING("RPI-FW: busy-waiting between mailbox polls failed: %u", oserr);
        }
        return;
    }

    if (usched_job_sleep_us(RPI_MAILBOX_SLEEP_INTERVAL_US) != 0) {
        WARNING("RPI-FW: sleeping between mailbox polls failed: errno %i", errno);
    }
}

static bool
__DeadlinePassed(
    _In_ uint64_t startUs,
    _In_ uint32_t deadlineUs)
{
    return DDKGetTimeUs(OSTimeSource_MONOTONIC) - startUs >= deadlineUs;
}

// Waits until MAIL1 has room, then sends the word. Nothing is sent when the
// deadline passes first.
static oserr_t
__Send(
    _In_  RpiMailbox_t* mailbox,
    _In_  uint32_t      word,
    _In_  uint64_t      startUs,
    _In_  uint32_t      deadlineUs,
    _Out_ RpiFailure_t* failureOut)
{
    uint32_t status;
    oserr_t  oserr;

    for (;;) {
        status = __ReadRegister(mailbox, RPI_MAILBOX_MAIL1_STATUS);
        if (!(status & RPI_MAILBOX_STATUS_FULL)) {
            break;
        }
        if (__DeadlinePassed(startUs, deadlineUs)) {
            *failureOut = (RpiFailure_t) { RpiFailureWriteDeadline, status };
            return OS_ETIMEOUT;
        }
        __Pause(startUs);
    }

    // The slot must be in memory before the firmware can see the word.
    wmb();
    
    // The caller logs the failure together with the request it belongs to.
    oserr = __WriteRegister(mailbox, RPI_MAILBOX_MAIL1_WRITE, word);
    if (oserr != OS_EOK) {
        *failureOut = (RpiFailure_t) { RpiFailureWriteRegister, word };
        return oserr;
    }
    return OS_EOK;
}

// Waits for the answer word of one slot. Late answers for waiting slots are
// taken on the way.
static oserr_t
__WaitForAnswer(
    _In_  RpiMailbox_t* mailbox,
    _In_  uint32_t      expected,
    _In_  uint64_t      startUs,
    _In_  uint32_t      deadlineUs,
    _Out_ RpiFailure_t* failureOut)
{
    uint32_t word;

    for (;;) {
        if (!(__ReadRegister(mailbox, RPI_MAILBOX_MAIL0_STATUS) & RPI_MAILBOX_STATUS_EMPTY)) {
            word = __ReadRegister(mailbox, RPI_MAILBOX_MAIL0_READ);
            if (word == expected) {
                return OS_EOK;
            }
            if (!__TakeLateAnswer(mailbox, word)) {
                *failureOut = (RpiFailure_t) { RpiFailureWrongAnswer, word };
                return OS_EPROTOCOL;
            }
            // A late answer was taken. Look again at once, ours may be next.
            continue;
        }
        if (__DeadlinePassed(startUs, deadlineUs)) {
            *failureOut = (RpiFailure_t) { RpiFailureAnswerDeadline, 0 };
            return OS_ETIMEOUT;
        }
        __Pause(startUs);
    }
}

oserr_t
RpiMailboxCall(
    _In_  RpiMailbox_t* mailbox,
    _In_  uint32_t      slot,
    _In_  uint32_t      deadlineUs,
    _Out_ RpiFailure_t* failureOut)
{
    uint32_t word = __SlotWord(mailbox, slot);
    uint64_t startUs = DDKGetTimeUs(OSTimeSource_MONOTONIC);
    oserr_t  oserr;

    // One deadline covers both waits, so a call never takes longer than
    // deadlineUs plus one poll interval.
    oserr = __Send(mailbox, word, startUs, deadlineUs, failureOut);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = __WaitForAnswer(mailbox, word, startUs, deadlineUs, failureOut);
    if (oserr != OS_EOK) {
        // The firmware has the message and may still write into the slot
        // and answer it. The slot is kept out of use until that answer has
        // been read, see mailbox.h.
        mailbox->WaitingSlots |= 1ULL << slot;
        return oserr;
    }

    // The answer word came after the firmware wrote the slot. Read the slot
    // only after the barrier.
    rmb();
    return OS_EOK;
}

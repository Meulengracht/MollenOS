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
 * Property layer of the Raspberry Pi firmware driver: one request with one
 * tag, built in a mailbox slot, and the checks on its answer.
 *
 * Message layout, all words 32-bit little-endian:
 *   0x00 total size in bytes, end tag included
 *   0x04 buffer code: 0 in a request. The answer has 0x80000000 for success,
 *        or 0x80000001 when the firmware could not parse the request.
 *   0x08 tag id
 *   0x0C size of the value buffer in bytes, a multiple of 4
 *   0x10 tag code: 0 in a request. In the answer bit 31 is set when the
 *        firmware handled the tag, and bits 0-30 hold the answer length.
 *        The real firmware of a Pi 4 left this word at 0 for set GPIO
 *        config and display stop, while it set bit 31 for the clock and
 *        information tags.
 *        Linux never reads this word, see RpiPropertyRequest_t.
 *   0x14 value buffer: the request values, overwritten by the answer
 *   ...  end tag, a 0 word
 *
 * The tag ids and value layouts come from the Raspberry Pi firmware header
 * in Linux (include/soc/bcm2835/raspberrypi-firmware.h).
 */

#ifndef __RPI_FIRMWARE_PROPERTY_H__
#define __RPI_FIRMWARE_PROPERTY_H__

#include <os/osdefs.h>

#include "log.h"
#include "mailbox.h"

// Tags. Values: firmware revision {revision}, board model {model}, board
// revision {revision}, ARM memory {base, size}.
#define RPI_TAG_GET_FIRMWARE_REVISION 0x00000001U
#define RPI_TAG_GET_BOARD_MODEL       0x00010001U
#define RPI_TAG_GET_BOARD_REVISION    0x00010002U
#define RPI_TAG_GET_ARM_MEMORY        0x00010005U

// Clock tags. Values: {clock id, state} for both state tags, where bit 0 of
// the state is "on" and bit 1 is "does not exist". {clock id, rate in Hz}
// for both rate tags. A set rate request carries the asked rate, and its
// answer carries the rate the firmware set. Linux's clock driver sends a
// third word, disable_turbo (named "skip setting turbo" by the firmware), as
// 0 with every clock tag, so the driver does the same. It only matters when
// the ARM clock is set.
#define RPI_TAG_GET_CLOCK_STATE       0x00030001U
#define RPI_TAG_GET_CLOCK_RATE        0x00030002U
#define RPI_TAG_SET_CLOCK_STATE       0x00038001U
#define RPI_TAG_SET_CLOCK_RATE        0x00038002U

// GPIO expander tags. Values: {gpio, state} for both state tags, and
// {gpio, direction, polarity, term_en, term_pull_up} for get config, with
// one more word, the output state, for set config. The firmware writes 0
// into gpio when it handled the request, and that field alone decides, as in
// Linux's gpio-raspberrypi-exp.c.
#define RPI_TAG_GET_GPIO_STATE        0x00030041U
#define RPI_TAG_SET_GPIO_STATE        0x00038041U
#define RPI_TAG_GET_GPIO_CONFIG       0x00030043U
#define RPI_TAG_SET_GPIO_CONFIG       0x00038043U

// Display tag, sent with no value words: tells the firmware to stop driving
// the display (RPI_FIRMWARE_NOTIFY_DISPLAY_DONE in Linux). Linux's display
// driver sends it with an empty value buffer before it programs the display
// itself, and reads nothing from the answer. The display service decides by
// the buffer code alone (display.c), so the tag code and the answer length
// that RpiPropertyRead checks do not fail it.
#define RPI_TAG_NOTIFY_DISPLAY_DONE   0x00030066U

// Buffer codes and the "answered" bit of the tag code.
#define RPI_PROPERTY_CODE_REQUEST     0x00000000U
#define RPI_PROPERTY_CODE_SUCCESS     0x80000000U
#define RPI_PROPERTY_CODE_PARSE_ERROR 0x80000001U
#define RPI_PROPERTY_TAG_ANSWERED     0x80000000U
#define RPI_PROPERTY_LENGTH_MASK      0x7FFFFFFFU

// Words before the value buffer (size, buffer code, tag, value size, tag
// code) and after it (end tag).
#define RPI_PROPERTY_HEADER_WORDS     5U
#define RPI_PROPERTY_END_WORDS        1U

// Largest value buffer the driver uses: set GPIO config, 6 words.
#define RPI_PROPERTY_MAX_VALUE_WORDS  6U

_Static_assert((RPI_PROPERTY_HEADER_WORDS + RPI_PROPERTY_MAX_VALUE_WORDS + RPI_PROPERTY_END_WORDS) *
               sizeof(uint32_t) <= RPI_MAILBOX_SLOT_SIZE, "the largest message must fit one mailbox slot");

/**
 * @brief One property request and, after RpiPropertyCall, its answer.
 * The caller sets Tag, ValueWords, AnswerWords, AcceptUnanswered and the
 * request values in Value. On OS_EOK, Value holds the answer.
 *
 * Linux checks only the buffer code after a property call, never the tag
 * code. Its GPIO expander driver then decides by the gpio field alone. The
 * GPIO services set AcceptUnanswered to do the same. The clock and
 * information tags leave it clear and need bit 31 of the tag code, because
 * the firmware sets it for them and their answers have no field that tells
 * success.
 */
typedef struct RpiPropertyRequest {
    // Tag id, one of RPI_TAG_*.
    uint32_t Tag;
    // Words in the value buffer, request values and room for the answer.
    // 0 to RPI_PROPERTY_MAX_VALUE_WORDS. A tag with no values, such as
    // RPI_TAG_NOTIFY_DISPLAY_DONE, sends an empty value buffer.
    uint32_t ValueWords;
    // Words of the answer the caller reads. A shorter answer length is
    // noted once per tag, but is not an error: Linux checks no lengths, and
    // the fields decide. Words the firmware did not write keep their
    // request values. At most ValueWords.
    uint32_t AnswerWords;
    uint32_t Value[RPI_PROPERTY_MAX_VALUE_WORDS];
    // Accept an answer with bit 31 of the tag code clear. The caller must
    // then decide by a field of the answer, as the GPIO services do with
    // the gpio field.
    bool     AcceptUnanswered;
    // Set by RpiPropertyRead: bit 31 of the tag code was set.
    bool     Answered;
    // Answer length in bytes from the tag code, set by RpiPropertyRead. It
    // is 0 when Answered is false, since the length bits mean nothing then.
    uint32_t AnswerLength;
} RpiPropertyRequest_t;

/**
 * @brief Write a request into a mailbox slot. The whole slot is cleared
 * first, so nothing of an earlier message stays behind.
 * @param slot CPU address of a slot of RPI_MAILBOX_SLOT_SIZE bytes.
 * @param request Request to write. ValueWords must be valid.
 */
__EXTERN void
RpiPropertyWrite(
    _In_ void*                       slot,
    _In_ const RpiPropertyRequest_t* request);

/**
 * @brief Check the answer in a slot and copy its value words into the
 * request.
 * @param slot CPU address of the slot, read after the answer word came.
 * @param request Request the slot was written from. Value receives the answer.
 * @param failureOut What went wrong, when this fails.
 * When bit 31 of the tag code is clear and AcceptUnanswered is set, the
 * length check is skipped, AnswerLength is 0, and every value word is copied
 * as the firmware left it. Words it did not write keep their request values.
 * @return OS_EOK.
 *         OS_EDEVFAULT for buffer code 0x80000001 (the firmware could not
 *         parse the request).
 *         OS_EPROTOCOL for another buffer code, or an answer length longer
 *         than the value buffer. A shorter length is not checked here.
 *         OS_EPROTOCOL when bit 31 of the tag code is clear and
 *         AcceptUnanswered is not set. The firmware answered the message but
 *         not the tag. This says nothing about what the board can do, so it
 *         is not OS_ENOTSUPPORTED, which deviced and the drivers above read
 *         as "this operation does not exist".
 */
__EXTERN oserr_t
RpiPropertyRead(
    _In_  const void*           slot,
    _In_  RpiPropertyRequest_t* request,
    _Out_ RpiFailure_t*         failureOut);

/**
 * @brief Tell whether the firmware read the message and answered it, but did
 * not answer its tag. Firmware for BCM2712 (Raspberry Pi 5, Compute Module 5)
 * has dropped several tags, such as get board model and get board revision,
 * and answers them with buffer code 0x80000001 ("could not parse the
 * request"). Older firmware leaves an unknown tag without bit 31 in its tag
 * code. Transport failures (deadlines, a wrong answer word, no free slot)
 * are not refusals.
 * @param failure What went wrong in a failed RpiPropertyCall.
 * @return true for RpiFailureParseError and RpiFailureNotAnswered.
 */
__EXTERN bool
RpiPropertyTagRefused(
    _In_ const RpiFailure_t* failure);

/**
 * @brief Run one property request: take a slot, write the request, send it
 * and wait for the answer, then check the answer. An answer length shorter
 * than AnswerWords is written once per tag as a NOTICE (trace level) line,
 * so a hardware run shows it, and the call still succeeds. An accepted answer
 * with bit 31 of the tag code clear is written once per tag as a WARNING
 * line with the tag code, which every build shows.
 * The caller must hold the firmware's CallLock.
 * @param mailbox Transport state.
 * @param notes Notes written so far, for the short answer line.
 * @param request Request in, answer out.
 * @param deadlineUs Longest time the call may take, in microseconds:
 *                   RPI_MAILBOX_CALL_DEADLINE_US for a GPIO or clock
 *                   request, RPI_MAILBOX_DISPLAY_STOP_DEADLINE_US for the
 *                   display stop, RPI_MAILBOX_SETUP_DEADLINE_US in setup.
 * @param failureOut What went wrong, when this fails.
 * @return OS_EOK, or an error from RpiMailboxTakeSlot, RpiMailboxCall or
 *         RpiPropertyRead.
 */
__EXTERN oserr_t
RpiPropertyCall(
    _In_  RpiMailbox_t*         mailbox,
    _In_  RpiLogNotes_t*        notes,
    _In_  RpiPropertyRequest_t* request,
    _In_  uint32_t              deadlineUs,
    _Out_ RpiFailure_t*         failureOut);

#endif //!__RPI_FIRMWARE_PROPERTY_H__

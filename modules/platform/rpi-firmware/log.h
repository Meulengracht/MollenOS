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
 * Failure reasons of a firmware call and the rate-limited error log.
 *
 * The mailbox and property layers return an oserr_t and fill in an
 * RpiFailure_t that says what exactly went wrong. Only the layer that knows
 * which request it served (the GPIO, clock and display services and the
 * board information at setup) writes the error line, so each failed request gives
 * one line. deviced may repeat a failing request often, for example while a
 * clock stays unusable, so a line that repeats the previous one is held back
 * for RPI_LOG_REPEAT_INTERVAL_US and counted.
 */

#ifndef __RPI_FIRMWARE_LOG_H__
#define __RPI_FIRMWARE_LOG_H__

#include <os/osdefs.h>

// A failure line that repeats the previous one is written again at most once
// in this time, in microseconds. The line then says how many were held back.
#define RPI_LOG_REPEAT_INTERVAL_US 10000000ULL

/**
 * What went wrong in a firmware call, and the oserr_t each reason gives (also
 * in README.md, under "Error mapping"):
 *   RpiFailureNoSlot          OS_EBUSY
 *   RpiFailureWriteDeadline   OS_ETIMEOUT
 *   RpiFailureWriteRegister   the error of the register write
 *   RpiFailureAnswerDeadline  OS_ETIMEOUT
 *   RpiFailureWrongAnswer     OS_EPROTOCOL
 *   RpiFailureParseError      OS_EDEVFAULT
 *   RpiFailureBufferCode      OS_EPROTOCOL
 *   RpiFailureNotAnswered     OS_EPROTOCOL, for the clock and information
 *                             tags only
 *   RpiFailureLongAnswer      OS_EPROTOCOL, except for the display stop
 *                             tag
 *   RpiFailureGpioStatus      OS_EDEVFAULT
 *   RpiFailureClockMismatch   OS_EPROTOCOL
 *   RpiFailureClockMissing    OS_ENOENT
 *   RpiFailureRateTooLow      OS_EDEVFAULT
 * Four more things look like failures but are none. They are notes, see
 * enum RpiLogNote below.
 */
enum RpiFailureReason {
    RpiFailureNone,
    // Every message slot still waits for the answer to a call that timed out.
    RpiFailureNoSlot,
    // The write mailbox (MAIL1) stayed full until the deadline.
    RpiFailureWriteDeadline,
    // Writing the message word to the MAIL1 register failed. Detail holds the
    // word. The call returns the error of the register write.
    RpiFailureWriteRegister,
    // No answer came from the read mailbox (MAIL0) before the deadline.
    RpiFailureAnswerDeadline,
    // MAIL0 gave an answer for another channel or another buffer address.
    RpiFailureWrongAnswer,
    // The buffer code is 0x80000001: the firmware could not parse the request.
    RpiFailureParseError,
    // The buffer code is neither 0x80000000 nor 0x80000001.
    RpiFailureBufferCode,
    // Bit 31 of the tag code is clear: the firmware did not mark the tag as
    // answered. It is OS_EPROTOCOL and not OS_ENOTSUPPORTED, because the
    // layers above read OS_ENOTSUPPORTED as "this operation does not exist".
    // Only the clock and information tags fail this way. For a GPIO tag and
    // the display stop tag it is RpiNoteTagNotAnswered.
    RpiFailureNotAnswered,
    // The answer is longer than the value buffer, so it was cut off. For the
    // display stop tag it is RpiNoteLongAnswer.
    RpiFailureLongAnswer,
    // The gpio field of the answer is not 0: the firmware did not clear it.
    // It still holds the line number when the firmware did not handle the
    // tag, or an error value.
    RpiFailureGpioStatus,
    // The answer names another clock than the request.
    RpiFailureClockMismatch,
    // The firmware says the clock does not exist (bit 1 of the state).
    RpiFailureClockMissing,
    // After a set rate request the firmware answered a rate below the asked
    // one. Detail holds the answered rate. A clock the firmware does not
    // have answers 0 here, because the rate tags have no "does not exist"
    // bit.
    RpiFailureRateTooLow
};

/**
 * Things that are worth one line on hardware but are no failures. Linux
 * accepts all four. Each is written once per tag (RpiLogFirstTime), and the
 * request goes on.
 */
enum RpiLogNote {
    // A GPIO tag or the display stop tag came back with bit 31 of the tag
    // code clear. Linux never reads the tag code. The real firmware of a
    // Pi 4 leaves it at 0 for set GPIO config and for display stop. The GPIO
    // tags accept it (AcceptUnanswered in property.h) and the gpio field of
    // the answer decides. The display stop service accepts it because the
    // buffer code was success (display.c).
    RpiNoteTagNotAnswered,
    // The answer length is shorter than the fields the driver reads. Linux
    // does not check the length. The fields decide whether the request
    // worked.
    RpiNoteShortAnswer,
    // A set clock state answer shows the old state. Linux reads no state
    // back, and its clock driver says the firmware does not really stop a
    // clock that is switched off.
    RpiNoteClockUnchanged,
    // The display stop tag came back with an answer length longer than its
    // empty value buffer. The real firmware of a CM5 answers 4 bytes. Linux
    // reads no answer length, so the display stop service accepts it because
    // the buffer code was success (display.c). The value is not read.
    RpiNoteLongAnswer
};

/**
 * @brief What went wrong in a firmware call. Detail is the word that showed
 * the problem: the MAIL0 value, the buffer code, the answer length, the gpio
 * field, the clock state or the clock rate. It is 0 when no word applies.
 */
typedef struct RpiFailure {
    enum RpiFailureReason Reason;
    uint32_t              Detail;
} RpiFailure_t;

/**
 * @brief State of the repeat check for one log line source. Zero it before
 * first use. Calls must be serialized by the caller.
 */
typedef struct RpiLogLimit {
    // A line was written before, so the key below is valid.
    bool     Used;
    // Key of the last line written. Tag is the property tag, or 0 for a line
    // about no tag. Target is what the line is about: the line or clock
    // number, a teardown step, a mask of controller kinds or a mailbox
    // word. Cause is why it was written: an RpiFailureReason for a request,
    // or the oserr_t of a teardown step.
    uint32_t Tag;
    uint32_t Target;
    uint32_t Cause;
    // Monotonic time in microseconds (DDKGetTimeUs) the last line was written.
    uint64_t LastUs;
    // Lines held back since the last line written.
    uint32_t HeldBack;
} RpiLogLimit_t;

// Number of different notes RpiLogFirstTime remembers.
#define RPI_LOG_NOTE_COUNT 16U

/**
 * @brief The notes written so far, for things that are worth one line on
 * hardware but are not failures. Zero it before first use. Calls must be
 * serialized by the caller.
 */
typedef struct RpiLogNotes {
    uint32_t        Count;
    uint32_t        Tags[RPI_LOG_NOTE_COUNT];
    enum RpiLogNote Notes[RPI_LOG_NOTE_COUNT];
} RpiLogNotes_t;

/**
 * @brief Decide whether a note is written: only the first time for each pair
 * of tag and note. Once RPI_LOG_NOTE_COUNT pairs are known, no new note is
 * written.
 * @param notes Notes written so far.
 * @param tag Property tag the note is about.
 * @param note What the note is about.
 * @return true when the caller writes the note.
 */
__EXTERN bool
RpiLogFirstTime(
    _In_ RpiLogNotes_t*  notes,
    _In_ uint32_t        tag,
    _In_ enum RpiLogNote note);

/**
 * @brief Give the text for a failure reason, for log lines.
 * @param reason Failure reason.
 * @return A constant string. Never NULL.
 */
__EXTERN const char*
RpiFailureText(
    _In_ enum RpiFailureReason reason);

/**
 * @brief Decide whether a log line is written, by the repeat rule of this
 * file. A line is written when no line was written before, when its key
 * differs from the last line written, or when RPI_LOG_REPEAT_INTERVAL_US has
 * passed since that line. Otherwise it is counted as held back.
 *
 * @param limit Repeat check state of the caller.
 * @param tag Property tag, or 0 when the line is about no tag.
 * @param target Line or clock number, or another number that tells lines apart.
 * @param cause Why the line is written: an RpiFailureReason, or an oserr_t for
 *              a line about a failed teardown step.
 * @param heldBackOut Receives the number of lines held back since the last
 *        line written, when this returns true.
 * @return true when the caller writes the line.
 */
__EXTERN bool
RpiLogShouldWrite(
    _In_  RpiLogLimit_t* limit,
    _In_  uint32_t       tag,
    _In_  uint32_t       target,
    _In_  uint32_t       cause,
    _Out_ uint32_t*      heldBackOut);

/**
 * @brief Write one error line for a failed firmware request, unless it
 * repeats the previous line of the same limit within
 * RPI_LOG_REPEAT_INTERVAL_US. A held back line is only counted, and the next
 * line written says how many were held back.
 *
 * @param limit Repeat check state of the caller.
 * @param deviceId Device the request was for, for the log line.
 * @param tag Property tag of the failed request.
 * @param action What the request did, for example "reading GPIO line".
 * @param target Line or clock number the request was for, as deviced gave it.
 * @param status Result the request gives back.
 * @param failure What went wrong.
 */
__EXTERN void
RpiLogFailure(
    _In_ RpiLogLimit_t*      limit,
    _In_ uuid_t              deviceId,
    _In_ uint32_t            tag,
    _In_ const char*         action,
    _In_ uint32_t            target,
    _In_ oserr_t             status,
    _In_ const RpiFailure_t* failure);

#endif //!__RPI_FIRMWARE_LOG_H__

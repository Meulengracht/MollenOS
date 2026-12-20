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
 * Property layer: builds one-tag requests in a mailbox slot and checks the
 * answers. See property.h for the message layout.
 */

#include <ddk/utils.h>

#include "property.h"

// Word positions in a message.
#define __WORD_SIZE        0U
#define __WORD_CODE        1U
#define __WORD_TAG         2U
#define __WORD_VALUE_SIZE  3U
#define __WORD_TAG_CODE    4U
#define __WORD_VALUE       5U

#define __SLOT_WORDS (RPI_MAILBOX_SLOT_SIZE / sizeof(uint32_t))

void
RpiPropertyWrite(
    _In_ void*                       slot,
    _In_ const RpiPropertyRequest_t* request)
{
    volatile uint32_t* words = slot;
    uint32_t           messageWords = RPI_PROPERTY_HEADER_WORDS + request->ValueWords + RPI_PROPERTY_END_WORDS;

    // The slot is shared with the firmware, so it is written through a
    // volatile pointer. Clearing it all also sets the end tag to 0.
    for (uint32_t i = 0; i < __SLOT_WORDS; i++) {
        words[i] = 0;
    }

    words[__WORD_SIZE] = messageWords * sizeof(uint32_t);
    words[__WORD_CODE] = RPI_PROPERTY_CODE_REQUEST;
    words[__WORD_TAG] = request->Tag;
    words[__WORD_VALUE_SIZE] = request->ValueWords * sizeof(uint32_t);
    words[__WORD_TAG_CODE] = 0;
    for (uint32_t i = 0; i < request->ValueWords; i++) {
        words[__WORD_VALUE + i] = request->Value[i];
    }
}

oserr_t
RpiPropertyRead(
    _In_  const void*           slot,
    _In_  RpiPropertyRequest_t* request,
    _Out_ RpiFailure_t*         failureOut)
{
    const volatile uint32_t* words = slot;
    uint32_t                 code = words[__WORD_CODE];
    uint32_t                 tagCode = words[__WORD_TAG_CODE];
    uint32_t                 length = tagCode & RPI_PROPERTY_LENGTH_MASK;

    if (code == RPI_PROPERTY_CODE_PARSE_ERROR) {
        *failureOut = (RpiFailure_t) { RpiFailureParseError, code };
        return OS_EDEVFAULT;
    }
    
    if (code != RPI_PROPERTY_CODE_SUCCESS) {
        *failureOut = (RpiFailure_t) { RpiFailureBufferCode, code };
        return OS_EPROTOCOL;
    }

    request->Answered = (tagCode & RPI_PROPERTY_TAG_ANSWERED) != 0;
    if (!request->Answered && !request->AcceptUnanswered) {
        *failureOut = (RpiFailure_t) { RpiFailureNotAnswered, tagCode };
        return OS_EPROTOCOL;
    }

    // Without bit 31 the length bits are not an answer length, so they are
    // not checked. The caller decides by the fields.
    if (!request->Answered) {
        request->AnswerLength = 0;
    } else {
        // The firmware puts the full answer length here even when the value
        // buffer was too small for it. A longer answer was cut off, and
        // reading it would go past the buffer. A shorter one is left to the
        // caller.
        request->AnswerLength = length;
        if (length > request->ValueWords * sizeof(uint32_t)) {
            *failureOut = (RpiFailure_t) { RpiFailureLongAnswer, length };
            return OS_EPROTOCOL;
        }
    }

    for (uint32_t i = 0; i < request->ValueWords; i++) {
        request->Value[i] = words[__WORD_VALUE + i];
    }
    return OS_EOK;
}

bool
RpiPropertyTagRefused(
    _In_ const RpiFailure_t* failure)
{
    return failure->Reason == RpiFailureParseError || failure->Reason == RpiFailureNotAnswered;
}

oserr_t
RpiPropertyCall(
    _In_  RpiMailbox_t*         mailbox,
    _In_  RpiLogNotes_t*        notes,
    _In_  RpiPropertyRequest_t* request,
    _In_  uint32_t              deadlineUs,
    _Out_ RpiFailure_t*         failureOut)
{
    uint32_t slot;
    void*    data;
    oserr_t  oserr;

    oserr = RpiMailboxTakeSlot(mailbox, &slot, &data, failureOut);
    if (oserr != OS_EOK) {
        return oserr;
    }

    RpiPropertyWrite(data, request);
    oserr = RpiMailboxCall(mailbox, slot, deadlineUs, failureOut);
    if (oserr != OS_EOK) {
        return oserr;
    }
    oserr = RpiPropertyRead(data, request, failureOut);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // An accepted answer without bit 31 is shown once per tag at WARNING
    // level, so every board run shows it together with the tag code.
    if (!request->Answered) {
        if (RpiLogFirstTime(notes, request->Tag, RpiNoteTagNotAnswered)) {
            WARNING("RPI-FW: tag 0x%08x answered with tag code 0x%08x (bit 31 clear), deciding by the gpio field",
                request->Tag, ((const volatile uint32_t*)data)[__WORD_TAG_CODE]);
        }
        return OS_EOK;
    }

    // Linux checks no answer lengths. The caller decides by the fields, and
    // a short length is only shown once, for hardware bring-up.
    if (request->AnswerLength < request->AnswerWords * sizeof(uint32_t) &&
        RpiLogFirstTime(notes, request->Tag, RpiNoteShortAnswer)) {
        NOTICE("RPI-FW: tag 0x%08x answered with %u bytes, %u expected, deciding by the fields",
            request->Tag, request->AnswerLength, request->AnswerWords * (uint32_t)sizeof(uint32_t));
    }
    return OS_EOK;
}

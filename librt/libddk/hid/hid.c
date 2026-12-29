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
 * HID: the state of a device, and what the state tells about the parsed
 * report descriptor (the description for the start line and the input
 * types). Parsing is in report_parser.c, report handling in report_handler.c.
 */

#include "report.h"
#include <ddk/utils.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// What a top-level collection is, by its usage page and usage. The names in
// g_collectionNames are indexed by this enum.
enum __CollectionKind {
    __COLLECTION_KEYBOARD,
    __COLLECTION_POINTER,
    __COLLECTION_CONSUMER_CONTROL,
    __COLLECTION_OTHER
};

static const char* g_collectionNames[] = {
    "keyboard",
    "pointer",
    "consumer control",
    "other"
};

static enum __CollectionKind
__CollectionKind(
    _In_ const HidReportCollection_t* collection)
{
    if (collection->UsagePage == HID_USAGE_PAGE_GENERIC_PC) {
        switch (collection->Usage) {
            case HID_REPORT_USAGE_KEYBOARD:
            case HID_REPORT_USAGE_KEYPAD:
                return __COLLECTION_KEYBOARD;
            case HID_REPORT_USAGE_POINTER:
            case HID_REPORT_USAGE_MOUSE:
                return __COLLECTION_POINTER;
            default:
                break;
        }
    }
    else if (collection->UsagePage == HID_REPORT_USAGE_PAGE_CONSUMER &&
             collection->Usage == HID_REPORT_USAGE_CONSUMER_CONTROL) {
        return __COLLECTION_CONSUMER_CONTROL;
    }
    return __COLLECTION_OTHER;
}

void
HIDStateInitialize(
    _In_ HIDState_t*        state,
    _In_ uuid_t             deviceId,
    _In_ const HIDEvents_t* events)
{
    memset(state, 0, sizeof(HIDState_t));
    state->DeviceId   = deviceId;
    state->Events     = *events;
    state->InputState = HID_INPUT_WAITING;
}

void
HIDStateDescribe(
    _In_  HIDState_t* state,
    _Out_ char*       text,
    _In_  size_t      size)
{
    HidReportCollectionItem_t* item = NULL;
    size_t                     used = 0;
    int                        written;

    text[0] = '\0';
    if (state->Collection != NULL) {
        item = state->Collection->Childs;
    }

    // The children of the root are the top-level collections. Each one adds
    // its name, joined by " + ". snprintf stops at the end of text.
    for (; item != NULL && used < size; item = item->Link) {
        const HidReportCollection_t* collection;
        enum __CollectionKind        kind;
        const char*                  separator = used != 0 ? " + " : "";

        if (item->CollectionType != HID_TYPE_COLLECTION) {
            continue;
        }

        collection = (const HidReportCollection_t*)item->ItemPointer;
        kind = __CollectionKind(collection);
        if (kind != __COLLECTION_OTHER) {
            written = snprintf(
                &text[used], size - used,
                "%s%s",
                separator,
                g_collectionNames[kind]
            );
        }
        else {
            written = snprintf(
                &text[used], size - used,
                "%s%s (0x%x:0x%x)", separator,
                g_collectionNames[kind],
                (unsigned int)collection->UsagePage,
                (unsigned int)collection->Usage
            );
        }
        if (written < 0) {
            return;
        }
        used += (size_t)written;
    }

    if (used == 0) {
        written = snprintf(text, size, "no collections");
        if (written < 0) {
            return;
        }
        used = (size_t)written;
    }

    // The input reports come last.
    if (used < size) {
        snprintf(
            &text[used], size - used,
            ", %u report%s, up to %u bytes",
            state->InputReportCount, state->InputReportCount == 1 ? "" : "s",
            (unsigned int)state->ReportLength
        );
    }
}

size_t
HIDStateInputTypes(
    _In_  HIDState_t*        state,
    _Out_ enum HIDInputType* types,
    _In_  size_t             capacity)
{
    HidReportCollectionItem_t* item;
    size_t                     count = 0;

    if (state->Collection == NULL) {
        return 0;
    }

    for (item = state->Collection->Childs; item != NULL && count < capacity; item = item->Link) {
        if (item->InputType != HID_INPUT_TYPE_NONE) {
            types[count++] = (enum HIDInputType)item->InputType;
        }
    }
    return count;
}

int
HIDStateIsKeyboard(
    _In_ HIDState_t* state)
{
    HidReportCollectionItem_t* item;

    if (state->Collection == NULL) {
        return 0;
    }

    for (item = state->Collection->Childs; item != NULL; item = item->Link) {
        if (item->CollectionType == HID_TYPE_COLLECTION &&
            __CollectionKind((const HidReportCollection_t*)item->ItemPointer) == __COLLECTION_KEYBOARD) {
            return 1;
        }
    }
    return 0;
}

void
HIDStateDestroy(
    _In_ HIDState_t* state)
{
    HidReportCollectionDestroy(state->Collection);
    free(state->Report);
    free(state->PreviousReport);
    state->Collection       = NULL;
    state->Report           = NULL;
    state->PreviousReport   = NULL;
    state->ReportLength     = 0;
    state->InputReportCount = 0;
    state->InputState       = HID_INPUT_WAITING;
    state->FirstKeyUsage    = 0;
    state->FirstWheelValue  = 0;
}

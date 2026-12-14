/**
 * MollenOS
 *
 * Copyright 2017, Philip Meulengracht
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
 * Human Input Device Driver (Generic)
 */

//#define __TRACE

#include "hid.h"
#include <ddk/utils.h>
#include <stdio.h>
#include <stdlib.h>

#include <ctt_input_service_server.h>

#ifndef PRIxIN
#define PRIxIN "zx"
#endif
#ifndef PRIuIN
#define PRIuIN "zu"
#endif

static UsbHidReportCollection_t* __CreateCollection(
    _In_ UsbHidReportGlobalStats_t* globalState,
    _In_ UsbHidReportItemStats_t*   itemState)
{
    UsbHidReportCollection_t* collection;
    TRACE("__CreateCollection()");

    collection = (UsbHidReportCollection_t*)malloc(sizeof(UsbHidReportCollection_t));
    if (!collection) {
        return NULL;
    }

    collection->UsagePage = globalState->UsagePage;
    collection->Usage     = itemState->Usages[0];
    collection->Childs    = NULL;
    collection->Parent    = NULL;
    return collection;
}

static oserr_t __CreateCollectionChild(
    _In_ UsbHidReportCollection_t*  reportCollection,
    _In_ UsbHidReportGlobalStats_t* globalStats,
    _In_ uint8_t                    inputType,
    _In_ int                        collectionType,
    _In_ void*                      item)
{
    UsbHidReportCollectionItem_t* child;
    TRACE("__CreateCollectionChild(inputType=%u, collectionType=%i)", inputType, collectionType);

    child = (UsbHidReportCollectionItem_t*)malloc(sizeof(UsbHidReportCollectionItem_t));
    if (!child) {
        ERROR("__CreateCollectionChild child was null");
        return OS_EOOM;
    }

    child->CollectionType = collectionType;
    child->InputType      = inputType;
    child->ItemPointer    = item;
    child->Link           = NULL;

    // Make a local copy of the global active stats
    memcpy(&child->Stats, globalStats, sizeof(UsbHidReportGlobalStats_t));

    // Either insert at root if childs are null or insert at end
    if (reportCollection->Childs == NULL) {
        reportCollection->Childs = child;
    }
    else {
        UsbHidReportCollectionItem_t* currentChild = reportCollection->Childs;
        while (currentChild->Link) {
            currentChild = currentChild->Link;
        }
        currentChild->Link = child;
    }
    return OS_EOK;
}

void __ParseGlobalStateTag(
    _In_ UsbHidReportGlobalStats_t* globalStats,
    _In_ uint8_t                    tag,
    _In_ uint32_t                   value,
    _In_ uint8_t                    valueSize)
{
    TRACE("__ParseGlobalStateTag(tag=%x, value=0x%x)", tag, value);
    switch (tag) {
        // The usage page is the most frequently data appearing in collections
        // they describe the type of device.
        case HID_GLOBAL_USAGE_PAGE: {
            globalStats->UsagePage = value;
        } break;

        // The logical minimum setting, describes the
        // lowest logical value to expect
        case HID_GLOBAL_LOGICAL_MIN: {
            // Detect new pairs of logical-min/max
            if (globalStats->HasLogicalMin != 0) {
                globalStats->HasLogicalMax = 0;
            }

            // Store the value and mark its presence
                globalStats->LogicalMin    = (valueSize > 0 && valueSize < 4 &&
                    (value & (1U << (valueSize * 8 - 1)))) ?
                    (int32_t)(value | (UINT32_MAX << (valueSize * 8))) : (int32_t)value;
            globalStats->HasLogicalMin = 1;

            // If we have it's counter-part we have to sanitize
            // its value, because if low-part is higher/equal to
            // higher part, then we have to negate the value by
            // signing it. (It means the low-part is negative)
            if (globalStats->HasLogicalMax != 0) {
                if ((int)(globalStats->LogicalMin) >= (int)(globalStats->LogicalMax)) {
                    globalStats->LogicalMin = ~(globalStats->LogicalMin);
                    globalStats->LogicalMin++;
                }
            }
        } break;

        // The logical maximum setting, describes the
        // highest logical value to expect
        case HID_GLOBAL_LOGICAL_MAX: {
            // Detect new pairs of logical-min/max
            if (globalStats->HasLogicalMax != 0) {
                globalStats->HasLogicalMin = 0;
            }

            // Store the value and mark its presence. Only sign-extend if the logical
            // minimum is negative, otherwise the value is unsigned (e.g. 0xFF == 255, not -1)
            globalStats->LogicalMax    = (valueSize > 0 && valueSize < 4 &&
                globalStats->LogicalMin < 0 &&
                    (value & (1U << (valueSize * 8 - 1)))) ?
                    (int32_t)(value | (UINT32_MAX << (valueSize * 8))) : (int32_t)value;
            globalStats->HasLogicalMax = 1;

            // If we have it's counter-part we have to sanitize
            // its value, because if low-part is higher/equal to
            // higher part, then we have to negate the value by
            // signing it. (It means the low-part is negative)
            if (globalStats->HasLogicalMin != 0) {
                if ((int)(globalStats->LogicalMin) >= (int)(globalStats->LogicalMax)) {
                    globalStats->LogicalMin = ~(globalStats->LogicalMin);
                    globalStats->LogicalMin++;
                }
            }
        } break;

        // The physical minimum setting, describes the
        // lowest phyiscal value to expect
        case HID_GLOBAL_PHYSICAL_MIN: {
            // Detect new pairs of physical-min/max
            if (globalStats->HasPhysicalMin != 0) {
                globalStats->HasPhysicalMax = 0;
            }

            // Store the value and mark its presence
                globalStats->PhysicalMin    = (valueSize > 0 && valueSize < 4 &&
                    (value & (1U << (valueSize * 8 - 1)))) ?
                    (int32_t)(value | (UINT32_MAX << (valueSize * 8))) : (int32_t)value;
            globalStats->HasPhysicalMin = 1;

            // If we have it's counter-part we have to sanitize
            // its value, because if low-part is higher/equal to
            // higher part, then we have to negate the value by
            // signing it. (It means the low-part is negative)
            if (globalStats->HasPhysicalMax != 0) {
                if ((int)(globalStats->PhysicalMin) >= (int)(globalStats->PhysicalMax)) {
                    globalStats->PhysicalMin = ~(globalStats->PhysicalMin);
                    globalStats->PhysicalMin++;
                }
            }
        } break;

        // The physical maximum setting, describes the
        // highest phyiscal value to expect
        case HID_GLOBAL_PHYSICAL_MAX: {
            // Detect new pairs of physical-min/max
            if (globalStats->HasPhysicalMax != 0) {
                globalStats->HasPhysicalMin = 0;
            }

            // Store the value and mark its presence. Only sign-extend if the physical
            // minimum is negative, otherwise the value is unsigned (e.g. 0xFF == 255, not -1)
            globalStats->PhysicalMax    = (valueSize > 0 && valueSize < 4 &&
                globalStats->PhysicalMin < 0 &&
                (value & (1U << (valueSize * 8 - 1)))) ?
                (int32_t)(value | (UINT32_MAX << (valueSize * 8))) : (int32_t)value;
            globalStats->HasPhysicalMax = 1;

            // If we have it's counter-part we have to sanitize
            // its value, because if low-part is higher/equal to
            // higher part, then we have to negate the value by
            // signing it. (It means the low-part is negative)
            if (globalStats->HasPhysicalMin != 0) {
                if ((int)(globalStats->PhysicalMin) >= (int)(globalStats->PhysicalMax)) {
                    globalStats->PhysicalMin = ~(globalStats->PhysicalMin);
                    globalStats->PhysicalMin++;
                }
            }
        } break;

        // The Unit & Unit Exponent describes the type of data-unit
        // we can expect from the device, or this given input/output.
        // and if there is an exponent attached we need that for the calculations
        case HID_GLOBAL_UNIT_VALUE: {
            globalStats->UnitType = (int32_t)value;
        } break;
        case HID_GLOBAL_UNIT_EXPONENT: {
            globalStats->UnitExponent = (int32_t)value;
        } break;

        // Report items like ID, Count and Size tells about the actual
        // report that we recieve from the device under data-transfers.
        // These must be present if the device can send us reports. (Except Id)
        case HID_GLOBAL_REPORT_ID: {
            // HID report identifiers are valid even when the ID is 0,
            // so track the presence separately from the value itself.
            globalStats->ReportId = value;
            globalStats->HasReportId = 1;
        } break;
        case HID_GLOBAL_REPORT_COUNT: {
            globalStats->ReportCount = value;
        } break;
        case HID_GLOBAL_REPORT_SIZE: {
            globalStats->ReportSize = value;
        } break;

        // If there is anything we don't handle it's not vital,
        // but we should trace it in case we want to handle it
        default: {
            TRACE("Global Item %u", tag);
        } break;
    }
}

struct ReportParserContext {
    UsbHidReportCollection_t* CurrentCollection;
    UsbHidReportCollection_t* RootCollection;
    UsbHidReportGlobalStats_t GlobalStats;
    UsbHidReportItemStats_t   ItemStats;

    uint8_t                   InputType;
    int                       ParseDepth;
    int                       ReportIdsUsed;
    uint32_t                  LongestReport;
    uint32_t                  BitOffset;
    uint32_t                  ReportBitOffsets[256];
    UsbHidReportGlobalStats_t GlobalStack[8];
    uint8_t                   GlobalStackDepth;
};

static oserr_t HidCollectionDestroy(
    _In_ UsbHidReportCollection_t* reportCollection);

static void __ParseReportTagMainCollection(
        _In_ struct ReportParserContext* context)
{
    UsbHidReportCollection_t* collection;
    UsbHidReportCollection_t* parent;
    UsbHidReportGlobalStats_t rootGlobals = { 0 };
    UsbHidReportItemStats_t   rootItems = { 0 };
    oserr_t                   oserr;
    TRACE("__ParseReportTagMainCollection()");

    // A descriptor can have several top-level collections, for example a
    // pointer and a consumer control. They all become children of one root
    // collection, which has no usage of its own. It is created with the first
    // top-level collection.
    if (context->RootCollection == NULL) {
        context->RootCollection = __CreateCollection(&rootGlobals, &rootItems);
        if (context->RootCollection == NULL) {
            ERROR("__ParseReportTagMainCollection root collection is null");
            return;
        }
    }

    collection = __CreateCollection(&context->GlobalStats, &context->ItemStats);
    if (!collection) {
        ERROR("__ParseReportTagMainCollection collection is null");
        return;
    }

    parent = context->CurrentCollection;
    if (parent == NULL) {
        parent = context->RootCollection;
    }

    oserr = __CreateCollectionChild(parent, &context->GlobalStats, context->InputType,
            HID_TYPE_COLLECTION, collection);
    if (oserr != OS_EOK) {
        ERROR("__ParseReportTagMainCollection failed to add the collection: %u", oserr);
        free(collection);
        return;
    }
    collection->Parent = parent;
    context->CurrentCollection = collection;
    context->ParseDepth++;
}

static void __ParseReportTagMainCollectionEnd(
        _In_ struct ReportParserContext* context)
{
    TRACE("__ParseReportTypeMain()");
    if (context->CurrentCollection != NULL) {
        // The end of a top-level collection leaves the parser outside of any
        // collection, where main items other than a collection are skipped.
        if (context->CurrentCollection->Parent == context->RootCollection) {
            context->CurrentCollection = NULL;
        }
        else {
            context->CurrentCollection = context->CurrentCollection->Parent;
        }
    }

    // Note the current depth
    context->ParseDepth--;
}

static void __ParseReportTagInput(
        _In_ struct ReportParserContext* context,
        _In_ uint32_t                    packet)
{
    UsbHidReportInputItem_t* inputItem;
    uint32_t*                bitOffset;
    uint64_t                 itemBits;
    TRACE("__ParseReportTypeMain(packet=0x%x)", packet);

    inputItem = (UsbHidReportInputItem_t*)malloc(sizeof(UsbHidReportInputItem_t));
    if (!inputItem) {
        ERROR("__ParseReportTagInput inputItem is null");
        return;
    }

    itemBits = (uint64_t)context->GlobalStats.ReportCount * context->GlobalStats.ReportSize;
    if (context->GlobalStats.ReportCount == 0 ||
        context->GlobalStats.ReportSize == 0 ||
        context->GlobalStats.ReportSize > 64 ||
        itemBits > UINT32_MAX) {
        free(inputItem);
        return;
    }

    if (context->GlobalStats.HasReportId) {
        bitOffset = &context->ReportBitOffsets[(uint8_t)context->GlobalStats.ReportId];
    }
    else {
        bitOffset = &context->BitOffset;
    }

    // If the constant bit is set it overrides rest
    // of the bits.
    if (packet & 0x1) {
        inputItem->Flags = REPORT_INPUT_TYPE_CONSTANT;
    }
    else {
        // Ok, so the data available is actual dynamic data, not constant data
        // Now determine if its variable data or array data
        if (packet & 0x2) {
            // If bit 2 is set, the data is variable and relative,
            // otherwise the data is variable but absolute
            if (packet & 0x4) {
                inputItem->Flags = REPORT_INPUT_TYPE_RELATIVE;
            }
            else {
                inputItem->Flags = REPORT_INPUT_TYPE_ABSOLUTE;
            }
        }
        else {
            inputItem->Flags = REPORT_INPUT_TYPE_ARRAY;
        }
    }

    // Debug
    TRACE("Input type %u at bit-offset %u, with data-size in bits %u",
          inputItem->Flags, *bitOffset,
          (context->GlobalStats.ReportCount * context->GlobalStats.ReportSize));

    // Create a new copy of the current local state that applies
    // only to this input item. Override BitOffset member
    memcpy(&inputItem->LocalState, &context->ItemStats, sizeof(UsbHidReportItemStats_t));
    inputItem->LocalState.BitOffset = *bitOffset;

    if (UINT32_MAX - *bitOffset < itemBits) {
        free(inputItem);
        ERROR("__ParseReportTagInput report is too large");
        return;
    }

    // Append it as a child note now that we aren't a child
    if (__CreateCollectionChild(context->CurrentCollection, &context->GlobalStats, context->InputType,
            HID_TYPE_INPUT, inputItem) != OS_EOK) {
        ERROR("__ParseReportTagInput failed to add the input item");
        free(inputItem);
        return;
    }

    // Adjust BitOffset now to past this item
    // and also sanitize current length, make sure we store the longest report
    *bitOffset += (uint32_t)itemBits;
    if (*bitOffset > context->LongestReport) {
        context->LongestReport = *bitOffset;
    }
}

static void __ParseReportTypeMain(
        _In_ struct ReportParserContext* context,
        _In_ uint8_t                     tag,
        _In_ uint32_t                    packet)
{
    int i;
    TRACE("__ParseReportTypeMain(tag=%x, packet=0x%x)", tag, packet);

    switch (tag) {
        // The collection contains a number of collection items
        // which can be anything. They usually describe a different
        // kind of report-collection which means the input device
        // has a number of configurations
        case HID_MAIN_COLLECTION: {
            __ParseReportTagMainCollection(context);
        } break;

            // The end of collection marker means our collection is
            // closed, and we should switch to parent collection context
        case HID_MAIN_ENDCOLLECTION: {
            __ParseReportTagMainCollectionEnd(context);
        } break;

            // Input items can describe any kind of physical input device
            // as mouse pointers, buttons, joysticks etc. The type of data
            // we recieve is described as either Constant, Relative, Absolute or Array
        case HID_MAIN_INPUT: {
            __ParseReportTagInput(context, packet);
        } break;

            // Output examples could be @todo
        case HID_MAIN_OUTPUT: {

        } break;

            // Feature examples could be @todo
        case HID_MAIN_FEATURE: {

        } break;

        default:  {
            break;
        }
    }

    // At the end of a collection item we need to reset the local collection item stats
    for (i = 0; i < 16; i++) {
        context->ItemStats.Usages[i] = 0;
    }
    context->ItemStats.UsageMin  = 0;
    context->ItemStats.UsageMax  = 0;
    context->ItemStats.BitOffset = 0;
}

static void __ParseReportTypeLocal(
        _In_ struct ReportParserContext* context,
        _In_ uint8_t                     tag,
        _In_ uint32_t                    packet)
{
    TRACE("__ParseReportTypeLocal(tag=%x, packet=0x%x)", tag, packet);
    switch (tag) {
        // The usage tag describes which kind of device we are dealing
        // with and are usefull for determing how to handle it.
        case HID_LOCAL_USAGE: {
            int j;

            // Determine the kind of input device
            if (packet == HID_REPORT_USAGE_POINTER || packet == HID_REPORT_USAGE_MOUSE) {
                context->InputType = CTT_INPUT_TYPE_MOUSE;
            }
            else if (packet == HID_REPORT_USAGE_KEYBOARD) {
                context->InputType = CTT_INPUT_TYPE_KEYBOARD;
            }
            else if (packet == HID_REPORT_USAGE_KEYPAD) {
                context->InputType = CTT_INPUT_TYPE_KEYPAD;
            }
            else if (packet == HID_REPORT_USAGE_JOYSTICK) {
                context->InputType = CTT_INPUT_TYPE_JOYSTICK;
            }
            else if (packet == HID_REPORT_USAGE_GAMEPAD) {
                context->InputType = CTT_INPUT_TYPE_GAMEPAD;
            }

            // There can be multiple usages for a descriptor so store
            // up to 16 usages. A value of zero is valid for some usage
            // tables, so the first zero slot is treated as the insertion
            // point rather than the end of the list.
            for (j = 0; j < 16; j++) {
                if (context->ItemStats.Usages[j] == 0) {
                    context->ItemStats.Usages[j] = packet;
                    break;
                }
            }
        } break;

        // The usage min and max tells us the boundaries of
        // the data package
        case HID_LOCAL_USAGE_MIN: {
            context->ItemStats.UsageMin = packet;
        } break;
        case HID_LOCAL_USAGE_MAX: {
            context->ItemStats.UsageMax = packet;
        } break;

        // If there is anything we don't handle it's not vital,
        // but we should trace it in case we want to handle it
        default: {
            TRACE("%u: Local Item %u", context->ParseDepth, tag);
        } break;
    }
}

static void __ParsePacket(
        _In_ struct ReportParserContext* context,
        _In_ uint8_t                     type,
        _In_ uint8_t                     tag,
    _In_ uint32_t                    packet,
    _In_ uint8_t                     packetLength)
{
    TRACE("__ParsePacket(type=%x, tag=%x, packet=0x%x)", type, tag, packet);
    // The first item that appears in type main MUST be collection otherwise just skip
    if (!context->CurrentCollection && type == HID_REPORT_TYPE_MAIN && tag != HID_MAIN_COLLECTION) {
        return;
    }

    // The type we encounter can be of these types:
    // Main, Global, Local or LongItem
    switch (type) {
        // Main items describe an upper container of either inputs, outputs
        // features or a collection of items (Tag variable)
        case HID_REPORT_TYPE_MAIN: {
            __ParseReportTypeMain(context, tag, packet);
        } break;

            // Global items are actually a global state for the entire collection
            // and contains settings that are applied to all children elements
            // They can also carry a report-id which means they only apply to a given
            // report
        case HID_REPORT_TYPE_GLOBAL: {
            if (tag == HID_GLOBAL_PUSH) {
                if (context->GlobalStackDepth < 8) {
                    context->GlobalStack[context->GlobalStackDepth++] = context->GlobalStats;
                }
            }
            else if (tag == HID_GLOBAL_POP) {
                if (context->GlobalStackDepth != 0) {
                    context->GlobalStats = context->GlobalStack[--context->GlobalStackDepth];
                }
            }
            else {
                __ParseGlobalStateTag(&context->GlobalStats, tag, packet, packetLength);
                if (context->GlobalStats.HasReportId) {
                    context->ReportIdsUsed = 1;
                }
            }
        } break;

            // Local items are a local state that only applies to items in the current
            // collection, and thus are reset between major items.
        case HID_REPORT_TYPE_LOCAL: {
            __ParseReportTypeLocal(context, tag, packet);
        } break;

        default:  {
            break;
        }
    }
}

size_t
HidParseReportDescriptor(
    _In_ HIDDevice_t*   hidDevice,
    _In_ const uint8_t* descriptor,
    _In_ size_t         descriptorLength)
{
    struct ReportParserContext context = { 0 };
    size_t                     i;
    int                        parseFailed = 0;
    TRACE("HidParseReportDescriptor(hidDevice=0x%" PRIxIN ", descriptorLength=0x%" PRIuIN ")",
          hidDevice, descriptorLength);

    // Make sure the report-id state is reset explicitly. Report ID 0 is valid,
    // so a separate flag is required instead of relying on UUID_INVALID.
    context.GlobalStats.ReportId = 0;
    context.GlobalStats.HasReportId = 0;
    context.InputType = CTT_INPUT_TYPE_INVALID;

    // Iterate the report descriptor
    for (i = 0; i < descriptorLength; /* Increase manually */) {
        if (descriptor[i] == 0xFE) {
            if (descriptorLength - i < 3 || descriptor[i + 1] > descriptorLength - i - 3) {
                ERROR("HidParseReportDescriptor truncated long item");
                parseFailed = 1;
                break;
            }
            i += (size_t)descriptor[i + 1] + 3;
            continue;
        }

        // Bits 0-1 (Must be either 0, 1, 2 or 4) 3 = 4
        uint8_t  packetLength = descriptor[i] & 0x03;
        uint8_t  type         = descriptor[i] & 0x0C; // Bits 2-3
        uint8_t  tag          = descriptor[i] & 0xF0; // Bits 4-7
        uint32_t packet       = 0;

        // Sanitize size, if 3, it must be 4
        if (packetLength == 3) {
            packetLength++;
        }

        if (packetLength > descriptorLength - i - 1) {
            ERROR("HidParseReportDescriptor truncated item");
            parseFailed = 1;
            break;
        }

        // Get actual packet (The byte(s) after the header)
        if (packetLength == 1) {
            packet = descriptor[i + 1];
        }
        else if (packetLength == 2) {
            packet = descriptor[i + 1]
                     | (uint32_t)((descriptor[i + 2] << 8) & 0xFF00);
        }
        else if (packetLength == 4) {
            packet = descriptor[i + 1]
                     | (uint32_t)((descriptor[i + 2] << 8) & 0xFF00)
                     | (uint32_t)((descriptor[i + 3] << 16) & 0xFF0000)
                     | (uint32_t)((descriptor[i + 4] << 24) & 0xFF000000);
        }

        // Update Report Pointer
        i += (packetLength + 1);

        // Parse packet
        __ParsePacket(&context, type, tag, packet, packetLength);
    }

    // The root collection holds every collection that was created, also when
    // the descriptor ended inside a collection.
    if (parseFailed) {
        if (context.RootCollection != NULL) {
            HidCollectionDestroy(context.RootCollection);
        }
        return 0;
    }

    // Count the input reports. Items before the first report ID use
    // BitOffset, the others use the offset of their report ID.
    hidDevice->InputReportCount = context.BitOffset != 0 ? 1 : 0;
    for (i = 0; i < 256; i++) {
        if (context.ReportBitOffsets[i] != 0) {
            hidDevice->InputReportCount++;
        }
    }

    // Store the collection in the device
    // and return the calculated number of maximum bytes reports can use
    hidDevice->Collection = context.RootCollection;
    if (context.ReportIdsUsed) {
        return DIVUP(context.LongestReport, 8) + 1;
    }
    else {
        return DIVUP(context.BitOffset, 8);
    }
}

static oserr_t
HidCollectionDestroy(
    _In_ UsbHidReportCollection_t* reportCollection)
{
    UsbHidReportCollectionItem_t *ChildIterator = NULL, *Temporary = NULL;

    if (!reportCollection) {
        return OS_EINVALPARAMS;
    }

    // Iterate its children
    ChildIterator = reportCollection->Childs;
    while (ChildIterator != NULL) {
        switch (ChildIterator->CollectionType) {
            case HID_TYPE_COLLECTION: {
                HidCollectionDestroy((UsbHidReportCollection_t*)ChildIterator->ItemPointer);
            } break;
            default: {
                free(ChildIterator->ItemPointer);
            }
        }

        // Switch link, free iterator
        Temporary = ChildIterator;
        ChildIterator = ChildIterator->Link;
        free(Temporary);
    }

    // Last step is to free the given collection
    free(reportCollection);
    return OS_EOK;
}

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
    _In_ const UsbHidReportCollection_t* collection)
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
    } else if (collection->UsagePage == HID_REPORT_USAGE_PAGE_CONSUMER &&
             collection->Usage == HID_REPORT_USAGE_CONSUMER_CONTROL) {
        return __COLLECTION_CONSUMER_CONTROL;
    }
    return __COLLECTION_OTHER;
}

void
HidDescribeCollections(
    _In_  HIDDevice_t* hidDevice,
    _Out_ char*        text,
    _In_  size_t       size)
{
    UsbHidReportCollectionItem_t* item = NULL;
    size_t                        used = 0;
    int                           written;

    text[0] = '\0';
    if (hidDevice->Collection != NULL) {
        item = hidDevice->Collection->Childs;
    }

    // The children of the root are the top-level collections. Each one adds
    // its name, joined by " + ". snprintf stops at the end of text.
    for (; item != NULL && used < size; item = item->Link) {
        const UsbHidReportCollection_t* collection;
        enum __CollectionKind           kind;
        const char*                     separator = used != 0 ? " + " : "";

        if (item->CollectionType != HID_TYPE_COLLECTION) {
            continue;
        }

        collection = (const UsbHidReportCollection_t*)item->ItemPointer;
        kind = __CollectionKind(collection);
        if (kind != __COLLECTION_OTHER) {
            written = snprintf(&text[used], size - used, "%s%s", separator, g_collectionNames[kind]);
        } else {
            written = snprintf(&text[used], size - used, "%s%s (0x%x:0x%x)", separator,
                               g_collectionNames[kind], (unsigned int)collection->UsagePage,
                               (unsigned int)collection->Usage);
        }

        if (written < 0) {
            break;
        }
        used += (size_t)written;
    }

    if (text[0] == '\0') {
        snprintf(text, size, "no collections");
    }
}

int
HidIsKeyboard(
    _In_ HIDDevice_t* hidDevice)
{
    UsbHidReportCollectionItem_t* item;

    if (hidDevice->Collection == NULL) {
        return 0;
    }

    for (item = hidDevice->Collection->Childs; item != NULL; item = item->Link) {
        if (item->CollectionType == HID_TYPE_COLLECTION &&
            __CollectionKind((const UsbHidReportCollection_t*)item->ItemPointer) == __COLLECTION_KEYBOARD) {
            return 1;
        }
    }
    return 0;
}

oserr_t
HidCollectionCleanup(
    _In_ HIDDevice_t* hidDevice)
{
    if (!hidDevice) {
        return OS_EINVALPARAMS;
    }
    return HidCollectionDestroy(hidDevice->Collection);
}

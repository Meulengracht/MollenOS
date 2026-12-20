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
 * Generic device-tree pin-state decoder. See pins.h.
 */

#include <ddk/utils.h>
#include <firmware/bindings/pins.h>
#include <string.h>

struct __PinStateWalk {
    uint32_t            GroupNode;
    int                 GroupDepth;
    struct FdtPinState* State;
    oserr_t             Status;
};

static int
__IsMetadataProperty(
    _In_ const char* name)
{
    return strcmp(name, "phandle") == 0 ||
           strcmp(name, "linux,phandle") == 0 ||
           strcmp(name, "name") == 0;
}

static int
__IsSupportedEntryProperty(
    _In_ const char* name)
{
    return __IsMetadataProperty(name) ||
           strcmp(name, "pins") == 0 ||
           strcmp(name, "function") == 0 ||
           strcmp(name, "bias-disable") == 0 ||
           strcmp(name, "bias-pull-up") == 0 ||
           strcmp(name, "bias-pull-down") == 0 ||
           strcmp(name, "input-enable") == 0;
}

static oserr_t
__CheckGroupProperties(
    _In_ const struct FdtResources* node)
{
    for (size_t i = 0; i < node->View.PropertyCount; i++) {
        const char* name = node->View.Properties[i].Name;

        if (!__IsMetadataProperty(name)) {
            WARNING("__CheckGroupProperties: pin state %u has unsupported property \"%s\"",
                    node->NodeOffset, name);
            return OS_ENOTSUPPORTED;
        }
    }
    return OS_EOK;
}

static oserr_t
__DecodeBias(
    _In_  const struct FdtResources* entry,
    _Out_ enum FdtPinBias*           biasOut)
{
    static const struct {
        const char*     Name;
        enum FdtPinBias Bias;
    } properties[] = {
        { "bias-disable", FdtPinBiasNone },
        { "bias-pull-up", FdtPinBiasPullUp },
        { "bias-pull-down", FdtPinBiasPullDown }
    };
    enum FdtPinBias bias = FdtPinBiasUnchanged;
    uint32_t        length;

    for (size_t i = 0; i < sizeof(properties) / sizeof(properties[0]); i++) {
        if (FdtProperty(&entry->View, properties[i].Name, &length) == NULL) {
            continue;
        }
        if (bias != FdtPinBiasUnchanged) {
            WARNING("__DecodeBias: pin entry %u names more than one bias property", entry->NodeOffset);
            return OS_EINVALPARAMS;
        }
        bias = properties[i].Bias;
    }

    *biasOut = bias;
    return OS_EOK;
}

static oserr_t
__DecodeEntry(
    _InOut_ struct __PinStateWalk*     walk,
    _In_    const struct FdtResources* entry)
{
    const char*     pins;
    const char*     function;
    uint32_t        pinsLength;
    uint32_t        functionLength = 0;
    uint32_t        offset = 0;
    enum FdtPinBias bias;
    oserr_t         status;

    for (size_t i = 0; i < entry->View.PropertyCount; i++) {
        const char* name = entry->View.Properties[i].Name;

        if (!__IsSupportedEntryProperty(name)) {
            WARNING("__DecodeEntry: pin entry %u has unsupported property \"%s\"",
                    entry->NodeOffset, name);
            return OS_ENOTSUPPORTED;
        }
    }

    pins = (const char*)FdtProperty(&entry->View, "pins", &pinsLength);
    if (pins == NULL || pinsLength == 0 || pins[pinsLength - 1] != '\0') {
        WARNING("__DecodeEntry: pin entry %u has no valid \"pins\" list", entry->NodeOffset);
        return OS_EINVALPARAMS;
    }

    function = (const char*)FdtProperty(&entry->View, "function", &functionLength);
    if (function != NULL) {
        if (functionLength == 0 || function[functionLength - 1] != '\0') {
            WARNING("__DecodeEntry: pin entry %u has an invalid \"function\" property", entry->NodeOffset);
            return OS_EINVALPARAMS;
        }
        if (strlen(function) + 1U != functionLength || functionLength > FDT_PIN_NAME_MAX) {
            WARNING("__DecodeEntry: pin entry %u has an oversized or multi-string \"function\"", entry->NodeOffset);
            return OS_EINVALPARAMS;
        }
    }

    status = __DecodeBias(entry, &bias);
    if (status != OS_EOK) {
        return status;
    }

    while (offset < pinsLength) {
        const char*           pinName = pins + offset;
        size_t                pinLength = strlen(pinName);
        struct FdtPinSetting* setting;

        if (pinLength == 0 || pinLength >= FDT_PIN_NAME_MAX) {
            WARNING("__DecodeEntry: pin entry %u has an invalid pin name length %zu",
                    entry->NodeOffset, pinLength);
            return OS_EINVALPARAMS;
        }

        for (uint32_t i = 0; i < walk->State->Count; i++) {
            if (strcmp(walk->State->Pins[i].Pin, pinName) == 0) {
                WARNING("__DecodeEntry: pin state %u names pin \"%s\" twice",
                        walk->GroupNode, pinName);
                return OS_EINVALPARAMS;
            }
        }

        if (walk->State->Count == FDT_PIN_STATE_MAX_PINS) {
            WARNING("__DecodeEntry: pin state %u exceeds %u pins",
                    walk->GroupNode, FDT_PIN_STATE_MAX_PINS);
            return OS_ENOTSUPPORTED;
        }

        setting = &walk->State->Pins[walk->State->Count];
        memcpy(setting->Pin, pinName, pinLength + 1U);
        if (function != NULL) {
            memcpy(setting->Function, function, functionLength);
        } else {
            setting->Function[0] = '\0';
        }
        setting->Bias = bias;
        walk->State->Count++;
        offset += (uint32_t)pinLength + 1U;
    }
    return OS_EOK;
}

static void
__VisitPinGroup(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ void*                      context)
{
    struct __PinStateWalk*     walk = context;
    const struct FdtResources* node = &nodes[depth];
    uint32_t                   length;

    if (walk->Status != OS_EOK) {
        return;
    }

    if (node->NodeOffset == walk->GroupNode) {
        walk->GroupDepth = depth;
        if (FdtProperty(&node->View, "pins", &length) != NULL) {
            walk->Status = __DecodeEntry(walk, node);
        } else {
            walk->Status = __CheckGroupProperties(node);
        }
        return;
    }

    if (depth != walk->GroupDepth + 1) {
        WARNING("__VisitPinGroup: pin state %u has nested node %u, which is not supported",
                walk->GroupNode, node->NodeOffset);
        walk->Status = OS_ENOTSUPPORTED;
        return;
    }

    walk->Status = __DecodeEntry(walk, node);
}

oserr_t
FdtPinStateDecode(
    _In_  const struct FdtTree* tree,
    _In_  uint32_t              stateNode,
    _Out_ struct FdtPinState*   stateOut)
{
    struct FdtPinState    decoded;
    struct __PinStateWalk walk;
    oserr_t               status;

    if (tree == NULL || stateOut == NULL) {
        return OS_EINVALPARAMS;
    }

    memset(&decoded, 0, sizeof(decoded));
    memset(&walk, 0, sizeof(walk));
    walk.GroupNode = stateNode;
    walk.State = &decoded;
    walk.Status = OS_EOK;

    status = FdtVisitSubtree(tree, stateNode, __VisitPinGroup, &walk);
    if (status != OS_EOK) {
        ERROR("FdtPinStateDecode: pin state %u could not be read (%u)", stateNode, status);
        return status;
    }

    if (walk.Status != OS_EOK) {
        return walk.Status;
    }

    if (decoded.Count == 0) {
        WARNING("FdtPinStateDecode: pin state %u names no pins", stateNode);
        return OS_EINVALPARAMS;
    }

    *stateOut = decoded;
    return OS_EOK;
}

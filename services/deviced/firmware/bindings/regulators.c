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
 * Decoder for "regulator-fixed" and "regulator-gpio" nodes, following Linux's
 * fixed-regulator.yaml and gpio-regulator.yaml bindings. See regulators.h for
 * what is supported.
 */

#include <ddk/utils.h>
#include <firmware/bindings/regulators.h>
#include <string.h>

#include <firmware/tree/decode-log.h>

// Properties every supported regulator may carry without changing behaviour.
static const char* const g_commonProperties[] = {
    "compatible", "status", "phandle", "regulator-name",
    "regulator-min-microvolt", "regulator-max-microvolt",
    "regulator-always-on", "regulator-boot-on", "enable-active-high",
    "startup-delay-us"
};

static const char* const g_fixedProperties[] = {
    "gpio", "gpios", "off-on-delay-us"
};

static const char* const g_gpioProperties[] = {
    "gpios", "states", "gpios-states", "enable-gpios", "regulator-settling-time-us"
};

static int
__RegulatorInList(
    _In_ const char*        name,
    _In_ const char* const* list,
    _In_ size_t             count)
{
    for (size_t i = 0; i < count; i++) {
        if (!strcmp(name, list[i])) {
            return 1;
        }
    }
    return 0;
}

int
FdtRegulatorIsKnown(
    _In_ const struct FdtResources* node)
{
    return FdtCompatible(&node->View, "regulator-fixed") || FdtCompatible(&node->View, "regulator-gpio");
}

static oserr_t
__RegulatorProperties(
    _In_ const struct FdtResources* node,
    _In_ enum FdtRegulatorType      type)
{
    const char* const* own = type == FdtRegulatorFixed ? g_fixedProperties : g_gpioProperties;
    size_t             ownCount = type == FdtRegulatorFixed ?
        sizeof(g_fixedProperties) / sizeof(g_fixedProperties[0]) :
        sizeof(g_gpioProperties) / sizeof(g_gpioProperties[0]);

    // Refuse what is not understood, such as vin-supply, pin settings or
    // ramp delays. A regulator driven without them could damage the board.
    for (size_t i = 0; i < node->View.PropertyCount; i++) {
        const char* name = node->View.Properties[i].Name;

        if (__RegulatorInList(name, g_commonProperties, sizeof(g_commonProperties) / sizeof(g_commonProperties[0])) ||
            __RegulatorInList(name, own, ownCount)) {
            continue;
        }

        FDT_DECODE_ERROR("__RegulatorProperties: regulator %s does not support property %s",
                         node->Name, name);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

static oserr_t
__RegulatorFlag(
    _In_  const struct FdtResources* node,
    _In_  const char*                property,
    _Out_ int*                       flag)
{
    uint32_t length;

    if (FdtProperty(&node->View, property, &length) == NULL) {
        *flag = 0;
        return OS_EOK;
    }

    if (length != 0) {
        FDT_DECODE_ERROR("__RegulatorFlag: regulator %s property %s has length %u, expected 0",
                         node->Name, property, length);
        return OS_EINVALPARAMS;
    }
    *flag = 1;
    return OS_EOK;
}

static oserr_t
__RegulatorOptionalScalar(
    _In_  const struct FdtResources* node,
    _In_  const char*                property,
    _Out_ uint32_t*                  value)
{
    oserr_t status;

    status = FdtScalar(&node->View, property, value);
    if (status == OS_ENOENT) {
        *value = 0;
        return OS_EOK;
    }

    if (status != OS_EOK) {
        FDT_DECODE_ERROR("__RegulatorOptionalScalar: regulator %s property %s is malformed (%u)",
                         node->Name, property, status);
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

static oserr_t
__RegulatorLine(
    _In_  const struct FdtTree*      tree,
    _In_  const struct FdtResources* node,
    _In_  const char*                property,
    _Out_ struct FdtRegulatorLine*   result)
{
    struct FdtGpioLine extra;
    uint32_t           length;
    oserr_t            status;

    memset(result, 0, sizeof(struct FdtRegulatorLine));
    if (FdtProperty(&node->View, property, &length) == NULL) {
        return OS_EOK;
    }

    status = FdtGpioReference(tree, node->NodeOffset, property, 0, &result->Line);
    if (status != OS_EOK) {
        FDT_DECODE_ERROR("__RegulatorLine: regulator %s property %s has no usable line (%u)",
                         node->Name, property, status);
        return status == OS_ENOENT ? OS_EINVALPARAMS : status;
    }

    // One line per property. More selector lines would need a wider states
    // table, and more enable lines are not in the bindings.
    status = FdtGpioReference(tree, node->NodeOffset, property, 1, &extra);
    if (status != OS_ENOENT) {
        FDT_DECODE_ERROR("__RegulatorLine: regulator %s property %s names more than one line (%u)",
                         node->Name, property, status);
        return status == OS_EOK ? OS_ENOTSUPPORTED : status;
    }

    result->Present = 1;
    result->ActiveLow = (result->Line.Flags & FDT_GPIO_ACTIVE_LOW) ? 1 : 0;
    return OS_EOK;
}

static oserr_t
__RegulatorVoltageRange(
    _In_    const struct FdtResources* node,
    _InOut_ struct FdtRegulator*       regulator)
{
    uint32_t length;
    int      hasMinimum = FdtProperty(&node->View, "regulator-min-microvolt", &length) != NULL;
    int      hasMaximum = FdtProperty(&node->View, "regulator-max-microvolt", &length) != NULL;
    oserr_t  status;

    if (hasMinimum != hasMaximum) {
        FDT_DECODE_ERROR("__RegulatorVoltageRange: regulator %s names only one voltage limit", node->Name);
        return OS_EINVALPARAMS;
    }

    status = __RegulatorOptionalScalar(node, "regulator-min-microvolt", &regulator->MinimumMicrovolts);
    if (status != OS_EOK) {
        return status;
    }

    status = __RegulatorOptionalScalar(node, "regulator-max-microvolt", &regulator->MaximumMicrovolts);
    if (status != OS_EOK) {
        return status;
    }

    if (hasMinimum && (regulator->MinimumMicrovolts == 0 ||
                       regulator->MinimumMicrovolts > regulator->MaximumMicrovolts)) {
        FDT_DECODE_ERROR("__RegulatorVoltageRange: regulator %s has voltage limits %u to %u",
                         node->Name, regulator->MinimumMicrovolts, regulator->MaximumMicrovolts);
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

static oserr_t
__RegulatorFixed(
    _In_    const struct FdtTree*      tree,
    _In_    const struct FdtResources* node,
    _InOut_ struct FdtRegulator*       regulator)
{
    uint32_t length;
    int      activeHigh;
    oserr_t  status;

    // A fixed regulator has one voltage, so the two limits must agree.
    if (regulator->MinimumMicrovolts != regulator->MaximumMicrovolts) {
        FDT_DECODE_ERROR("__RegulatorFixed: regulator %s has voltage limits %u to %u, expected one voltage",
                         node->Name, regulator->MinimumMicrovolts, regulator->MaximumMicrovolts);
        return OS_EINVALPARAMS;
    }

    // "gpio" is the older spelling of "gpios". The binding forbids both.
    if (FdtProperty(&node->View, "gpio", &length) != NULL &&
        FdtProperty(&node->View, "gpios", &length) != NULL) {
        FDT_DECODE_ERROR("__RegulatorFixed: regulator %s has both gpio and gpios", node->Name);
        return OS_EINVALPARAMS;
    }

    status = __RegulatorLine(tree, node, "gpio", &regulator->Enable);
    if (status != OS_EOK) {
        return status;
    }

    if (!regulator->Enable.Present) {
        status = __RegulatorLine(tree, node, "gpios", &regulator->Enable);
        if (status != OS_EOK) {
            return status;
        }
    }

    status = __RegulatorFlag(node, "enable-active-high", &activeHigh);
    if (status != OS_EOK) {
        return status;
    }

    // Linux's GPIO library applies this rule to fixed regulators for
    // compatibility with old trees: the property alone decides the polarity,
    // and the flags cell of the reference is ignored.
    regulator->Enable.ActiveLow = activeHigh ? 0 : 1;

    return __RegulatorOptionalScalar(node, "off-on-delay-us", &regulator->OffOnDelayUs);
}

static oserr_t
__RegulatorStates(
    _In_    const struct FdtResources* node,
    _InOut_ struct FdtRegulator*       regulator)
{
    const uint8_t* states;
    uint32_t       length;

    states = FdtProperty(&node->View, "states", &length);
    if (states == NULL || length == 0 || length % 8 != 0) {
        FDT_DECODE_ERROR("__RegulatorStates: regulator %s has a missing or malformed states table (%u bytes)",
                         node->Name, length);
        return OS_EINVALPARAMS;
    }

    if (length / 8 > FDT_REGULATOR_MAX_STATES) {
        FDT_DECODE_ERROR("__RegulatorStates: regulator %s has %u states, limit is %u",
                         node->Name, length / 8, (uint32_t)FDT_REGULATOR_MAX_STATES);
        return OS_ENOTSUPPORTED;
    }

    regulator->StateCount = length / 8;
    for (uint32_t i = 0; i < regulator->StateCount; i++) {
        struct FdtRegulatorState* state = &regulator->States[i];

        state->Microvolts = FdtReadBe32(states + i * 8);
        state->Value = FdtReadBe32(states + i * 8 + 4);

        // With one selector line, a state value is 0 or 1.
        if (state->Microvolts == 0 || state->Value > 1) {
            FDT_DECODE_ERROR("__RegulatorStates: regulator %s state %u has voltage %u and value %u",
                             node->Name, i, state->Microvolts, state->Value);
            return OS_EINVALPARAMS;
        }

        if (regulator->MaximumMicrovolts != 0 &&
            (state->Microvolts < regulator->MinimumMicrovolts ||
             state->Microvolts > regulator->MaximumMicrovolts)) {
            FDT_DECODE_ERROR("__RegulatorStates: regulator %s state %u voltage %u is outside %u to %u",
                             node->Name, i, state->Microvolts,
                             regulator->MinimumMicrovolts, regulator->MaximumMicrovolts);
            return OS_EINVALPARAMS;
        }

        // Two entries for the same voltage or the same line value would make
        // the selection ambiguous.
        for (uint32_t j = 0; j < i; j++) {
            if (regulator->States[j].Microvolts == state->Microvolts ||
                regulator->States[j].Value == state->Value) {
                FDT_DECODE_ERROR("__RegulatorStates: regulator %s states %u and %u collide",
                                 node->Name, j, i);
                return OS_EINVALPARAMS;
            }
        }
    }
    return OS_EOK;
}

static oserr_t
__RegulatorGpio(
    _In_    const struct FdtTree*      tree,
    _In_    const struct FdtResources* node,
    _InOut_ struct FdtRegulator*       regulator)
{
    uint32_t hint;
    int      activeHigh;
    oserr_t  status;

    status = __RegulatorLine(tree, node, "gpios", &regulator->Selector);
    if (status != OS_EOK) {
        return status;
    }

    if (!regulator->Selector.Present) {
        FDT_DECODE_ERROR("__RegulatorGpio: regulator %s has no gpios selector line", node->Name);
        return OS_EINVALPARAMS;
    }

    status = __RegulatorStates(node, regulator);
    if (status != OS_EOK) {
        return status;
    }

    // "gpios-states" only says which value a line had when it was requested.
    // The binding lets systems ignore it. Check its shape and ignore it.
    status = __RegulatorOptionalScalar(node, "gpios-states", &hint);
    if (status != OS_EOK) {
        return status;
    }

    if (hint > 1) {
        FDT_DECODE_ERROR("__RegulatorGpio: regulator %s has gpios-states value %u", node->Name, hint);
        return OS_EINVALPARAMS;
    }

    status = __RegulatorLine(tree, node, "enable-gpios", &regulator->Enable);
    if (status != OS_EOK) {
        return status;
    }

    status = __RegulatorFlag(node, "enable-active-high", &activeHigh);
    if (status != OS_EOK) {
        return status;
    }

    // As for fixed regulators, "enable-active-high" alone decides the polarity
    // of the enable line. The selector line keeps its own flags.
    regulator->Enable.ActiveLow = activeHigh ? 0 : 1;

    return __RegulatorOptionalScalar(node, "regulator-settling-time-us", &regulator->SettlingTimeUs);
}

oserr_t
FdtRegulatorDescribe(
    _In_  const struct FdtTree* tree,
    _In_  uint32_t              node,
    _Out_ struct FdtRegulator*  regulator)
{
    const struct FdtResources* resource = FdtTreeNode(tree, node);
    struct FdtRegulator        result = { 0 };
    oserr_t                    status;

    if (resource == NULL || resource->Disabled || resource->ParentDisabled) {
        TRACE("FdtRegulatorDescribe: node %u is unknown or disabled", node);
        return OS_ENOENT;
    }

    if (resource->Malformed || resource->ParentMalformed) {
        FDT_DECODE_ERROR("FdtRegulatorDescribe: node %u or its parent is malformed", node);
        return OS_EINVALPARAMS;
    }

    if (FdtCompatible(&resource->View, "regulator-fixed")) {
        result.Type = FdtRegulatorFixed;
    } else if (FdtCompatible(&resource->View, "regulator-gpio")) {
        result.Type = FdtRegulatorGpio;
    } else {
        TRACE("FdtRegulatorDescribe: node %u has another binding", node);
        return OS_ENOENT;
    }

    status = __RegulatorProperties(resource, result.Type);
    if (status != OS_EOK) {
        return status;
    }

    status = __RegulatorVoltageRange(resource, &result);
    if (status != OS_EOK) {
        return status;
    }

    status = __RegulatorFlag(resource, "regulator-always-on", &result.AlwaysOn);
    if (status != OS_EOK) {
        return status;
    }

    status = __RegulatorFlag(resource, "regulator-boot-on", &result.BootOn);
    if (status != OS_EOK) {
        return status;
    }

    status = __RegulatorOptionalScalar(resource, "startup-delay-us", &result.StartupDelayUs);
    if (status != OS_EOK) {
        return status;
    }

    if (result.Type == FdtRegulatorFixed) {
        status = __RegulatorFixed(tree, resource, &result);
    } else {
        status = __RegulatorGpio(tree, resource, &result);
    }
    if (status != OS_EOK) {
        return status;
    }

    *regulator = result;
    return OS_EOK;
}

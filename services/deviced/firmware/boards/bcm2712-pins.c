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
 * BCM2712 pin states that deviced keeps as the boot firmware left them.
 *
 * Vali has no driver for the BCM2712 pin controllers. On a Compute Module 5
 * the eMMC host (mmc@fff000) names two pin states in "pinctrl-0":
 *
 *   emmc_cmddat_pulls: pins = "emmc_cmd", "emmc_dat0" ... "emmc_dat7"; bias-pull-up
 *   emmc_ds_pull:      pins = "emmc_ds"; bias-pull-down
 *
 * The Pi 5 SD host names the same kind of state (emmc_sd_pulls). These pads
 * belong to the SD/eMMC interface alone. Linux's pinctrl-bcm2712.c gives them
 * no function select, so the only setting a state can make is the pull. The
 * boot firmware runs this interface before Vali starts, to read the boot
 * partition or to look for one, and leaves the pads set up. So deviced
 * leaves them alone and counts such a state as met.
 *
 * Anything more is refused, and the device keeps waiting for a real pin
 * controller driver: a "function", a GPIO pin, grouping subnodes, or any
 * other configuration such as drive strength. The Pi 5 SD host is one such
 * device. Its card detect state (emmc_aon_cd_pins) selects the "sd_card_g"
 * function on aon_gpio5.
 */

//#define __TRACE

#include <ddk/utils.h>
#include <string.h>

#include <firmware/boards/bcm2712-pins.h>

// The prefix of the dedicated SD/eMMC pads in the pin names of Linux's
// pinctrl-bcm2712.c, for example "emmc_cmd", "emmc_dat0" and "emmc_ds".
#define __BCM2712_EMMC_PAD_PREFIX "emmc_"

// Compatibles of Linux's pinctrl-bcm2712.c. The unsuffixed names are the
// first stepping (C0). The bundled bcm2712-d-rpi-5-b tree names its main
// controller "brcm,bcm2712c0-aon-pinctrl", so every name is matched and the
// pad names decide what a state may touch.
static const char* const g_bcm2712PinControllers[] = {
    "brcm,bcm2712-pinctrl",
    "brcm,bcm2712-aon-pinctrl",
    "brcm,bcm2712c0-pinctrl",
    "brcm,bcm2712c0-aon-pinctrl",
    "brcm,bcm2712d0-pinctrl",
    "brcm,bcm2712d0-aon-pinctrl"
};

// Properties a kept state may carry besides "pins" and its bias. They name
// the node and change no pin.
static const char* const g_bcm2712IgnoredProperties[] = {
    "phandle",
    "linux,phandle",
    "name"
};

// The bias properties of the generic pin configuration binding. A kept
// state has exactly one of them, and it carries no value.
static const char* const g_bcm2712BiasProperties[] = {
    "bias-pull-up",
    "bias-pull-down",
    "bias-disable"
};

#define __ARRAY_COUNT(array) (sizeof(array) / sizeof((array)[0]))

int
FdtBcm2712IsPinController(
    _In_ const struct FdtResources* node)
{
    for (size_t i = 0; i < __ARRAY_COUNT(g_bcm2712PinControllers); i++) {
        if (FdtCompatible(&node->View, g_bcm2712PinControllers[i])) {
            return 1;
        }
    }
    return 0;
}

static int
__InList(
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

// Counts the nodes of a subtree, the subtree root included.
static void
__CountNode(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ void*                      context)
{
    uint32_t* count = context;

    _CRT_UNUSED(nodes);
    _CRT_UNUSED(depth);
    (*count)++;
}

// Checks every entry of the "pins" string list. Each entry must end inside
// the property, must not be empty, and must name a dedicated eMMC pad.
static oserr_t
__CheckPins(
    _In_ const struct FdtResources* state,
    _In_ const uint8_t*             pins,
    _In_ uint32_t                   length)
{
    uint32_t offset = 0;

    if (length == 0) {
        TRACE("__CheckPins: pin state %s has an empty pins list", state->Name);
        return OS_EINVALPARAMS;
    }

    while (offset < length) {
        const char* pin = (const char*)(pins + offset);
        size_t      pinLength = strnlen(pin, length - offset);

        if (pinLength == length - offset || pinLength == 0) {
            TRACE("__CheckPins: pin state %s has a malformed pins list at byte %u", state->Name, offset);
            return OS_EINVALPARAMS;
        }

        if (strncmp(pin, __BCM2712_EMMC_PAD_PREFIX, strlen(__BCM2712_EMMC_PAD_PREFIX)) != 0) {
            TRACE("__CheckPins: pin state %s sets %s, which is not an eMMC pad", state->Name, pin);
            return OS_ENOTSUPPORTED;
        }
        offset += (uint32_t)pinLength + 1;
    }
    return OS_EOK;
}

oserr_t
FdtBcm2712CheckKeptPinState(
    _In_ const struct FdtTree* tree,
    _In_ uint32_t              stateNode)
{
    const struct FdtResources* state = FdtTreeNode(tree, stateNode);
    const uint8_t*             pins = NULL;
    uint32_t                   pinsLength = 0;
    uint32_t                   biasCount = 0;
    uint32_t                   nodeCount = 0;
    oserr_t                    status;

    if (state == NULL) {
        TRACE("FdtBcm2712CheckKeptPinState: offset %u is not a node", stateNode);
        return OS_ENOENT;
    }

    if (state->Malformed || state->ParentMalformed) {
        TRACE("FdtBcm2712CheckKeptPinState: pin state %s is malformed", state->Name);
        return OS_EINVALPARAMS;
    }

    // Look at every property, so nothing unknown is ignored by accident.
    for (size_t i = 0; i < state->View.PropertyCount; i++) {
        const struct FdtProperty* property = &state->View.Properties[i];

        if (__InList(property->Name, g_bcm2712IgnoredProperties, __ARRAY_COUNT(g_bcm2712IgnoredProperties))) {
            continue;
        }

        if (!strcmp(property->Name, "pins")) {
            pins = property->Value;
            pinsLength = property->Length;
            continue;
        }

        if (__InList(property->Name, g_bcm2712BiasProperties, __ARRAY_COUNT(g_bcm2712BiasProperties))) {
            if (property->Length != 0) {
                TRACE("FdtBcm2712CheckKeptPinState: pin state %s has a value in %s",
                      state->Name, property->Name);
                return OS_EINVALPARAMS;
            }
            biasCount++;
            continue;
        }

        // "function", "groups", "drive-strength" and any other setting need
        // a pin controller driver.
        TRACE("FdtBcm2712CheckKeptPinState: pin state %s sets %s, which needs a pin controller driver",
              state->Name, property->Name);
        return OS_ENOTSUPPORTED;
    }

    // A state without "pins" groups its settings in subnodes. Linux's
    // generic pin configuration code reads the subnodes of a state as well,
    // so a state with any subnode is left to a pin controller driver.
    if (pins == NULL) {
        TRACE("FdtBcm2712CheckKeptPinState: pin state %s has no pins of its own", state->Name);
        return OS_ENOTSUPPORTED;
    }

    status = FdtVisitSubtree(tree, stateNode, __CountNode, &nodeCount);
    if (status != OS_EOK) {
        ERROR("FdtBcm2712CheckKeptPinState: pin state %s subtree could not be walked (%u)", state->Name, status);
        return status;
    }

    if (nodeCount != 1) {
        TRACE("FdtBcm2712CheckKeptPinState: pin state %s has %u subnodes", state->Name, nodeCount - 1);
        return OS_ENOTSUPPORTED;
    }

    if (biasCount != 1) {
        TRACE("FdtBcm2712CheckKeptPinState: pin state %s has %u bias settings, expected 1",
              state->Name, biasCount);
        return OS_EINVALPARAMS;
    }
    return __CheckPins(state, pins, pinsLength);
}

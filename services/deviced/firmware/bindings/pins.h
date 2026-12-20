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
 * Generic device-tree pin-state decoder. Reads only device-tree properties
 * and leaves pin-to-register mapping to the controller driver.
 */

#ifndef __FIRMWARE_BINDINGS_PINS_H__
#define __FIRMWARE_BINDINGS_PINS_H__

#include <firmware/tree/tree.h>

#define FDT_PIN_STATE_MAX_PINS 16U
#define FDT_PIN_NAME_MAX       32U

/**
 * @brief Bias resistor setting decoded from a pin-state entry.
 */
enum FdtPinBias {
    FdtPinBiasUnchanged = 0,
    FdtPinBiasNone,
    FdtPinBiasPullUp,
    FdtPinBiasPullDown
};

/**
 * @brief One decoded pin setting. Function is empty when the entry omits
 * "function".
 */
struct FdtPinSetting {
    char            Pin[FDT_PIN_NAME_MAX];
    char            Function[FDT_PIN_NAME_MAX];
    enum FdtPinBias Bias;
};

/**
 * @brief All pin settings decoded from one pin-state node.
 */
struct FdtPinState {
    uint32_t             Count;
    struct FdtPinSetting Pins[FDT_PIN_STATE_MAX_PINS];
};

/**
 * @brief Decode a generic pin-state node from the device tree.
 *
 * Accepts a state node that holds "pins" itself or direct child entries.
 * Nested nodes deeper than one level are rejected. Supported entry properties
 * are "pins", "function", "bias-disable", "bias-pull-up", "bias-pull-down",
 * "input-enable", "phandle", "linux,phandle" and "name". Any other property
 * returns OS_ENOTSUPPORTED.
 *
 * @param tree      Parsed device tree with a reference held by the caller.
 * @param stateNode Structure offset of the pin-state node.
 * @param stateOut  Receives decoded settings on success.
 * @return OS_EOK, OS_EINVALPARAMS for malformed/empty/duplicate entries,
 *         OS_ENOENT if stateNode does not exist, or OS_ENOTSUPPORTED for
 *         unsupported properties, nested subnodes or too many pins.
 */
__EXTERN oserr_t
FdtPinStateDecode(
    _In_  const struct FdtTree* tree,
    _In_  uint32_t              stateNode,
    _Out_ struct FdtPinState*   stateOut);

#endif //!__FIRMWARE_BINDINGS_PINS_H__

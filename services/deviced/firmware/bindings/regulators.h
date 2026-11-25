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
 * Firmware decoding of "regulator-fixed" and "regulator-gpio" nodes.
 * Everything here reads the device tree only. No hardware is touched.
 */

#ifndef __FIRMWARE_REGULATORS_H__
#define __FIRMWARE_REGULATORS_H__

#include <firmware/bindings/gpio.h>

// Entries a "states" table may have. The bundled trees use two.
#define FDT_REGULATOR_MAX_STATES 8

enum FdtRegulatorType {
    // "regulator-fixed": one voltage, optionally switched by an enable line.
    FdtRegulatorFixed = 1,

    // "regulator-gpio": a selector line picks one voltage from "states".
    FdtRegulatorGpio
};

/**
 * @brief One GPIO line of a regulator.
 * Present is zero when the regulator has no such line. ActiveLow is the
 * polarity deviced applies. For an enable line it comes from
 * "enable-active-high" only, see FdtRegulatorDescribe.
 */
struct FdtRegulatorLine {
    int                Present;
    struct FdtGpioLine Line;
    int                ActiveLow;
};

/**
 * @brief One entry of a "states" table: the voltage, and the logical value
 * of the selector line that produces it.
 */
struct FdtRegulatorState {
    uint32_t Microvolts;
    uint32_t Value;
};

/**
 * @brief Validated description of one regulator.
 *
 * MinimumMicrovolts and MaximumMicrovolts come from "regulator-min-microvolt"
 * and "regulator-max-microvolt". Both are zero for a fixed regulator that
 * names no voltage. AlwaysOn and BootOn mirror "regulator-always-on" and
 * "regulator-boot-on". Enable is "gpio" or "gpios" of a fixed regulator, or
 * "enable-gpios" of a GPIO regulator. Selector and States are used by GPIO
 * regulators only. All delays are in microseconds and zero when absent.
 */
struct FdtRegulator {
    enum FdtRegulatorType    Type;
    uint32_t                 MinimumMicrovolts;
    uint32_t                 MaximumMicrovolts;
    int                      AlwaysOn;
    int                      BootOn;
    struct FdtRegulatorLine  Enable;
    uint32_t                 StartupDelayUs;
    uint32_t                 OffOnDelayUs;
    uint32_t                 SettlingTimeUs;
    struct FdtRegulatorLine  Selector;
    uint32_t                 StateCount;
    struct FdtRegulatorState States[FDT_REGULATOR_MAX_STATES];
};

/**
 * @brief Check whether a node has a regulator binding this file decodes.
 *
 * @param node Node to check.
 * @return Nonzero for "regulator-fixed" and "regulator-gpio".
 */
__EXTERN int
FdtRegulatorIsKnown(
    _In_ const struct FdtResources* node);

/**
 * @brief Decode and validate one "regulator-fixed" or "regulator-gpio" node.
 *
 * Supported for "regulator-fixed": "regulator-min-microvolt" equal to
 * "regulator-max-microvolt" (or both absent), one enable line in "gpio" or
 * "gpios" (not both), "enable-active-high", "startup-delay-us",
 * "off-on-delay-us", "regulator-always-on" and "regulator-boot-on".
 * As in Linux's GPIO library, the polarity of the enable line comes only from
 * "enable-active-high": the line is active high with the property and active
 * low without it. The flags cell of the GPIO reference is ignored for the
 * polarity.
 *
 * Supported for "regulator-gpio": one selector line in "gpios", a "states"
 * table of voltage and line value pairs, "gpios-states" (an initial value
 * hint that the binding lets systems ignore, and deviced ignores),
 * "regulator-min-microvolt", "regulator-max-microvolt",
 * "regulator-settling-time-us", "startup-delay-us", one "enable-gpios" line
 * with "enable-active-high" deciding its polarity as above,
 * "regulator-always-on" and "regulator-boot-on". The selector line keeps the
 * active-low flag of its GPIO reference.
 *
 * Both accept "compatible", "status", "phandle" and "regulator-name". Any
 * other property, "vin-supply" included, makes the node unsupported, so it is
 * never half supported. Every line must be on a controller with two GPIO
 * cells.
 *
 * The caller must hold a tree reference during this call.
 *
 * @param tree Parsed firmware tree.
 * @param node Node offset of the regulator.
 * @param regulator Receives the description on success. Unchanged on failure.
 * @return OS_EOK on success.
 *         OS_ENOENT for an unknown or disabled node, or one with another binding.
 *         OS_ENOTSUPPORTED for a property or a line count this decoder does not
 *         handle, such as "vin-supply" or two selector lines.
 *         OS_EINVALPARAMS for a malformed property or contradicting values.
 */
__EXTERN oserr_t
FdtRegulatorDescribe(
    _In_  const struct FdtTree* tree,
    _In_  uint32_t              node,
    _Out_ struct FdtRegulator*  regulator);

#endif //!__FIRMWARE_REGULATORS_H__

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
 * RP1 GPIO and pin-state block ("raspberrypi,rp1-gpio").
 * Serves GPIO direction/level requests (contracts/gpio.gr) and pin-state
 * apply/restore requests (contracts/pins.gr) on the block's three register
 * ranges: CTRL, RIO and pads.
 */

#ifndef __RP1_GPIO_H__
#define __RP1_GPIO_H__

#include <ddk/devices/resources.h>
#include <os/osdefs.h>

#include "registers.h"
#include "steps.h"

#define RP1_PIN_MAX_STEPS 2U

/**
 * @brief Bias resistor setting matching ctt_pin_bias in contracts/pins.gr.
 */
enum Rp1PinBias {
    Rp1PinBiasUnchanged = 0,
    Rp1PinBiasNone,
    Rp1PinBiasPullUp,
    Rp1PinBiasPullDown
};

/**
 * @brief Saved register state for one pin configured through contracts/pins.gr.
 */
enum Rp1PinState {
    Rp1PinIdle = 0,
    Rp1PinApplied,
    Rp1PinRestorePending
};

typedef struct Rp1PinEntry {
    enum Rp1PinState  State;
    Rp1RegisterStep_t Steps[RP1_PIN_MAX_STEPS];
    uint32_t          StepCount;
    uint32_t          Changed;
} Rp1PinEntry_t;

typedef struct Rp1GpioBlock {
    uuid_t        DeviceId;
    DeviceIo_t*   Control;
    DeviceIo_t*   Rio;
    DeviceIo_t*   Pads;
    Rp1PinEntry_t Pins[RP1_GPIO_COUNT];
    uint32_t      ApplyOrder[RP1_GPIO_COUNT];
    uint32_t      ApplyOrderCount;
} Rp1GpioBlock_t;

__EXTERN void
Rp1GpioInitialize(
    _Out_ Rp1GpioBlock_t* block,
    _In_  uuid_t          deviceId);

__EXTERN oserr_t
Rp1GpioCheckRanges(
    _In_ const Rp1GpioBlock_t*         block,
    _In_ const struct DeviceResources* resources);

__EXTERN void
Rp1GpioAttach(
    _InOut_ Rp1GpioBlock_t* block,
    _In_    DeviceIo_t*     control,
    _In_    DeviceIo_t*     rio,
    _In_    DeviceIo_t*     pads);

__EXTERN oserr_t
Rp1GpioSetDirection(
    _In_ Rp1GpioBlock_t* block,
    _In_ uint32_t        line,
    _In_ int             isOutput,
    _In_ uint32_t        value);

__EXTERN oserr_t
Rp1GpioSetValue(
    _In_ Rp1GpioBlock_t* block,
    _In_ uint32_t        line,
    _In_ uint32_t        value);

__EXTERN oserr_t
Rp1GpioGetValue(
    _In_  Rp1GpioBlock_t* block,
    _In_  uint32_t        line,
    _Out_ uint32_t*       valueOut);

__EXTERN oserr_t
Rp1PinsApply(
    _InOut_ Rp1GpioBlock_t* block,
    _In_    const char*     pinName,
    _In_    const char*     functionName,
    _In_    enum Rp1PinBias bias);

__EXTERN oserr_t
Rp1PinsRestore(
    _InOut_ Rp1GpioBlock_t* block,
    _In_    const char*     pinName);

__EXTERN oserr_t
Rp1GpioRestoreAll(
    _InOut_ Rp1GpioBlock_t* block);

#endif //!__RP1_GPIO_H__

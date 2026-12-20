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
 * RP1 GPIO and pin-state block ("raspberrypi,rp1-gpio"). See gpio.h.
 */

#include <ddk/utils.h>
#include <string.h>

#include "gpio.h"

#define RP1_PIN_PREFIX "gpio"

static void
__LineToBank(
    _In_  uint32_t  gpio,
    _Out_ uint32_t* bankOut,
    _Out_ uint32_t* pinOut)
{
    if (gpio >= RP1_GPIO_BANK2_FIRST) {
        *bankOut = 2U;
        *pinOut = gpio - RP1_GPIO_BANK2_FIRST;
    } else if (gpio >= RP1_GPIO_BANK1_FIRST) {
        *bankOut = 1U;
        *pinOut = gpio - RP1_GPIO_BANK1_FIRST;
    } else {
        *bankOut = 0U;
        *pinOut = gpio;
    }
}

static oserr_t
__CheckMemoryRange(
    _In_ const Rp1GpioBlock_t* block,
    _In_ const DeviceIo_t*     range,
    _In_ uint32_t              index,
    _In_ uint64_t              minimumLength)
{
    if (range->Type != DeviceIoMemoryBased || range->Access.Memory.Length < minimumLength) {
        ERROR("RP1 %u: GPIO range %u needs memory of at least 0x%llx bytes",
              block->DeviceId, index, (unsigned long long)minimumLength);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

static oserr_t
__ParsePinName(
    _In_  const Rp1GpioBlock_t* block,
    _In_  const char*           pinName,
    _Out_ uint32_t*             lineOut)
{
    size_t   prefix = strlen(RP1_PIN_PREFIX);
    uint32_t number = 0;

    if (pinName == NULL || strncmp(pinName, RP1_PIN_PREFIX, prefix) != 0 || pinName[prefix] == '\0') {
        WARNING("RP1 %u: pin name \"%s\" is not supported",
                block->DeviceId, pinName != NULL ? pinName : "");
        return OS_ENOTSUPPORTED;
    }

    for (size_t i = prefix; pinName[i] != '\0'; i++) {
        if (pinName[i] < '0' || pinName[i] > '9' || i - prefix >= 2U) {
            WARNING("RP1 %u: pin name \"%s\" is not supported", block->DeviceId, pinName);
            return OS_ENOTSUPPORTED;
        }
        number = number * 10U + (uint32_t)(pinName[i] - '0');
    }

    if (number >= RP1_GPIO_COUNT) {
        WARNING("RP1 %u: GPIO %u is out of range (0 to %u)",
                block->DeviceId, number, RP1_GPIO_COUNT - 1U);
        return OS_ENOTSUPPORTED;
    }

    *lineOut = number;
    return OS_EOK;
}

static oserr_t
__ResolveFunction(
    _In_  const Rp1GpioBlock_t* block,
    _In_  uint32_t              line,
    _In_  const char*           functionName,
    _Out_ int*                  setFunctionOut,
    _Out_ uint32_t*             funcselOut)
{
    if (functionName == NULL || functionName[0] == '\0') {
        *setFunctionOut = 0;
        *funcselOut = 0;
        return OS_EOK;
    }

    if (strcmp(functionName, "gpio") == 0) {
        *setFunctionOut = 1;
        *funcselOut = RP1_GPIO_CTRL_FUNCSEL_GPIO;
        return OS_EOK;
    }

    if (strcmp(functionName, "uart0") == 0) {
        if (line < RP1_GPIO_UART0_FIRST || line > RP1_GPIO_UART0_LAST) {
            WARNING("RP1 %u: GPIO %u does not support function \"uart0\"", block->DeviceId, line);
            return OS_ENOTSUPPORTED;
        }
        *setFunctionOut = 1;
        *funcselOut = RP1_GPIO_CTRL_FUNCSEL_UART0;
        return OS_EOK;
    }

    if (strcmp(functionName, "vbus1") == 0) {
        if (line < RP1_GPIO_VBUS1_FIRST || line > RP1_GPIO_VBUS1_LAST) {
            WARNING("RP1 %u: GPIO %u does not support function \"vbus1\"", block->DeviceId, line);
            return OS_ENOTSUPPORTED;
        }
        *setFunctionOut = 1;
        *funcselOut = RP1_GPIO_CTRL_FUNCSEL_VBUS1;
        return OS_EOK;
    }

    WARNING("RP1 %u: pin function \"%s\" on GPIO %u is not supported",
            block->DeviceId, functionName, line);
    return OS_ENOTSUPPORTED;
}

static oserr_t
__WriteModifyVerified(
    _In_ const Rp1GpioBlock_t* block,
    _In_ DeviceIo_t*           io,
    _In_ uint32_t              offset,
    _In_ uint32_t              clear,
    _In_ uint32_t              set)
{
    uint32_t owned = clear | set;
    uint32_t original;
    uint32_t target;
    uint32_t readback;
    oserr_t  oserr;

    original = (uint32_t)DeviceIoRead(io, offset, RP1_REGISTER_WIDTH);
    target = (original & ~clear) | set;
    oserr = DeviceIoWrite(io, offset, target, RP1_REGISTER_WIDTH);
    if (oserr != OS_EOK) {
        ERROR("RP1 %u: write to GPIO offset 0x%x failed: %u", block->DeviceId, offset, oserr);
        return oserr;
    }

    readback = (uint32_t)DeviceIoRead(io, offset, RP1_REGISTER_WIDTH);
    if ((readback & owned) != (target & owned)) {
        ERROR("RP1 %u: GPIO offset 0x%x read back 0x%x, expected 0x%x (mask 0x%x)",
              block->DeviceId, offset, readback, target, owned);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

static int
__OrderContains(
    _In_ const Rp1GpioBlock_t* block,
    _In_ uint32_t              line)
{
    for (uint32_t i = 0; i < block->ApplyOrderCount; i++) {
        if (block->ApplyOrder[i] == line) {
            return 1;
        }
    }
    return 0;
}

static void
__OrderAdd(
    _InOut_ Rp1GpioBlock_t* block,
    _In_    uint32_t        line)
{
    if (!__OrderContains(block, line) && block->ApplyOrderCount < RP1_GPIO_COUNT) {
        block->ApplyOrder[block->ApplyOrderCount] = line;
        block->ApplyOrderCount++;
    }
}

static void
__OrderRemove(
    _InOut_ Rp1GpioBlock_t* block,
    _In_    uint32_t        line)
{
    for (uint32_t i = 0; i < block->ApplyOrderCount; i++) {
        if (block->ApplyOrder[i] != line) {
            continue;
        }
        for (uint32_t j = i + 1U; j < block->ApplyOrderCount; j++) {
            block->ApplyOrder[j - 1U] = block->ApplyOrder[j];
        }
        block->ApplyOrderCount--;
        return;
    }
}

void
Rp1GpioInitialize(
    _Out_ Rp1GpioBlock_t* block,
    _In_  uuid_t          deviceId)
{
    memset(block, 0, sizeof(*block));
    block->DeviceId = deviceId;
}

oserr_t
Rp1GpioCheckRanges(
    _In_ const Rp1GpioBlock_t*         block,
    _In_ const struct DeviceResources* resources)
{
    oserr_t oserr;

    if (resources->Count < RP1_GPIO_RANGE_COUNT) {
        ERROR("RP1 %u: GPIO block needs %u register ranges, got %u",
              block->DeviceId, RP1_GPIO_RANGE_COUNT, resources->Count);
        return OS_ENOTSUPPORTED;
    }

    oserr = __CheckMemoryRange(block, &resources->Registers[RP1_GPIO_CONTROL_RANGE],
                               RP1_GPIO_CONTROL_RANGE, RP1_GPIO_CONTROL_MINIMUM_LENGTH);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = __CheckMemoryRange(block, &resources->Registers[RP1_GPIO_RIO_RANGE],
                               RP1_GPIO_RIO_RANGE, RP1_GPIO_RIO_MINIMUM_LENGTH);
    if (oserr != OS_EOK) {
        return oserr;
    }

    return __CheckMemoryRange(block, &resources->Registers[RP1_GPIO_PADS_RANGE],
                              RP1_GPIO_PADS_RANGE, RP1_GPIO_PADS_MINIMUM_LENGTH);
}

void
Rp1GpioAttach(
    _InOut_ Rp1GpioBlock_t* block,
    _In_    DeviceIo_t*     control,
    _In_    DeviceIo_t*     rio,
    _In_    DeviceIo_t*     pads)
{
    block->Control = control;
    block->Rio = rio;
    block->Pads = pads;
}

oserr_t
Rp1GpioSetDirection(
    _In_ Rp1GpioBlock_t* block,
    _In_ uint32_t        line,
    _In_ int             isOutput,
    _In_ uint32_t        value)
{
    uint32_t bank;
    uint32_t pin;
    uint32_t bit;
    uint32_t ctrlClear;
    oserr_t  oserr;

    if (line >= RP1_GPIO_COUNT || (isOutput && value > 1U)) {
        return OS_EINVALPARAMS;
    }

    __LineToBank(line, &bank, &pin);
    bit = 1U << pin;
    ctrlClear = RP1_GPIO_CTRL_FUNCSEL_MASK | RP1_GPIO_CTRL_OUTOVER_MASK | RP1_GPIO_CTRL_OEOVER_MASK;

    if (isOutput) {
        uint32_t outOffset = value ? RP1_RIO_REG(bank, RP1_RIO_SET_OFFSET + RP1_RIO_OUT)
                                   : RP1_RIO_REG(bank, RP1_RIO_CLR_OFFSET + RP1_RIO_OUT);

        oserr = DeviceIoWrite(block->Rio, outOffset, bit, RP1_REGISTER_WIDTH);
        if (oserr != OS_EOK) {
            ERROR("RP1 %u: setting initial output level for GPIO %u failed: %u",
                  block->DeviceId, line, oserr);
            return oserr;
        }

        oserr = __WriteModifyVerified(block, block->Control, RP1_GPIO_CTRL(bank, pin),
                                      ctrlClear, RP1_GPIO_CTRL_FUNCSEL_GPIO);
        if (oserr != OS_EOK) {
            return oserr;
        }

        oserr = DeviceIoWrite(block->Rio, RP1_RIO_REG(bank, RP1_RIO_SET_OFFSET + RP1_RIO_OE),
                              bit, RP1_REGISTER_WIDTH);
        if (oserr != OS_EOK) {
            ERROR("RP1 %u: enabling output driver for GPIO %u failed: %u",
                  block->DeviceId, line, oserr);
            return oserr;
        }

        return __WriteModifyVerified(block, block->Pads, RP1_PADS_GPIO(bank, pin),
                                     RP1_PADS_OUTPUT_DISABLE, RP1_PADS_INPUT_ENABLE);
    }

    oserr = DeviceIoWrite(block->Rio, RP1_RIO_REG(bank, RP1_RIO_CLR_OFFSET + RP1_RIO_OE),
                          bit, RP1_REGISTER_WIDTH);
    if (oserr != OS_EOK) {
        ERROR("RP1 %u: disabling output driver for GPIO %u failed: %u",
              block->DeviceId, line, oserr);
        return oserr;
    }

    oserr = __WriteModifyVerified(block, block->Control, RP1_GPIO_CTRL(bank, pin),
                                  ctrlClear, RP1_GPIO_CTRL_FUNCSEL_GPIO);
    if (oserr != OS_EOK) {
        return oserr;
    }

    return __WriteModifyVerified(block, block->Pads, RP1_PADS_GPIO(bank, pin),
                                 0U, RP1_PADS_INPUT_ENABLE);
}

oserr_t
Rp1GpioSetValue(
    _In_ Rp1GpioBlock_t* block,
    _In_ uint32_t        line,
    _In_ uint32_t        value)
{
    uint32_t bank;
    uint32_t pin;
    uint32_t bit;
    uint32_t oe;
    uint32_t outOffset;

    if (line >= RP1_GPIO_COUNT || value > 1U) {
        return OS_EINVALPARAMS;
    }

    __LineToBank(line, &bank, &pin);
    bit = 1U << pin;
    oe = (uint32_t)DeviceIoRead(block->Rio, RP1_RIO_REG(bank, RP1_RIO_OE), RP1_REGISTER_WIDTH);
    if ((oe & bit) == 0U) {
        return OS_EPERMISSIONS;
    }

    outOffset = value ? RP1_RIO_REG(bank, RP1_RIO_SET_OFFSET + RP1_RIO_OUT)
                      : RP1_RIO_REG(bank, RP1_RIO_CLR_OFFSET + RP1_RIO_OUT);
    return DeviceIoWrite(block->Rio, outOffset, bit, RP1_REGISTER_WIDTH);
}

oserr_t
Rp1GpioGetValue(
    _In_  Rp1GpioBlock_t* block,
    _In_  uint32_t        line,
    _Out_ uint32_t*       valueOut)
{
    uint32_t bank;
    uint32_t pin;
    uint32_t in;

    if (line >= RP1_GPIO_COUNT || valueOut == NULL) {
        return OS_EINVALPARAMS;
    }

    __LineToBank(line, &bank, &pin);
    in = (uint32_t)DeviceIoRead(block->Rio, RP1_RIO_REG(bank, RP1_RIO_IN), RP1_REGISTER_WIDTH);
    *valueOut = (in >> pin) & 1U;
    return OS_EOK;
}

oserr_t
Rp1PinsApply(
    _InOut_ Rp1GpioBlock_t* block,
    _In_    const char*     pinName,
    _In_    const char*     functionName,
    _In_    enum Rp1PinBias bias)
{
    static const uint32_t pulls[] = {
        [Rp1PinBiasNone] = RP1_PADS_PULL_NONE,
        [Rp1PinBiasPullUp] = RP1_PADS_PULL_UP,
        [Rp1PinBiasPullDown] = RP1_PADS_PULL_DOWN
    };
    Rp1PinEntry_t* entry;
    uint32_t       line;
    uint32_t       bank;
    uint32_t       pin;
    uint32_t       padClear = RP1_PADS_OUTPUT_DISABLE;
    uint32_t       padSet = RP1_PADS_INPUT_ENABLE;
    int            setFunction = 0;
    uint32_t       funcsel = 0;
    oserr_t        oserr;
    oserr_t        cleanup;

    if (bias < Rp1PinBiasUnchanged || bias > Rp1PinBiasPullDown) {
        return OS_EINVALPARAMS;
    }

    oserr = __ParsePinName(block, pinName, &line);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = __ResolveFunction(block, line, functionName, &setFunction, &funcsel);
    if (oserr != OS_EOK) {
        return oserr;
    }

    entry = &block->Pins[line];
    if (entry->State == Rp1PinApplied) {
        WARNING("RP1 %u: GPIO %u is already applied", block->DeviceId, line);
        return OS_EBUSY;
    }

    if (entry->State == Rp1PinRestorePending) {
        oserr = Rp1StepsRestore(&entry->Steps[0], &entry->Changed);
        if (oserr != OS_EOK) {
            ERROR("RP1 %u: pending restore of GPIO %u failed: %u", block->DeviceId, line, oserr);
            return oserr;
        }
        entry->State = Rp1PinIdle;
        __OrderRemove(block, line);
    }

    __LineToBank(line, &bank, &pin);
    if (bias != Rp1PinBiasUnchanged) {
        padClear |= RP1_PADS_PULL_MASK;
        padSet |= pulls[bias];
    }

    memset(entry, 0, sizeof(*entry));
    entry->Steps[entry->StepCount++] = (Rp1RegisterStep_t) {
        .Io = block->Pads,
        .Offset = RP1_PADS_GPIO(bank, pin),
        .Clear = padClear,
        .Set = padSet
    };
    if (setFunction) {
        entry->Steps[entry->StepCount++] = (Rp1RegisterStep_t) {
            .Io = block->Control,
            .Offset = RP1_GPIO_CTRL(bank, pin),
            .Clear = RP1_GPIO_CTRL_FUNCSEL_MASK | RP1_GPIO_CTRL_OUTOVER_MASK | RP1_GPIO_CTRL_OEOVER_MASK,
            .Set = funcsel
        };
    }

    oserr = Rp1StepsApply(&entry->Steps[0], entry->StepCount, &entry->Changed);
    if (oserr != OS_EOK) {
        cleanup = Rp1StepsRestore(&entry->Steps[0], &entry->Changed);
        if (cleanup != OS_EOK) {
            ERROR("RP1 %u: applying GPIO %u failed (%u) and restore failed (%u)",
                  block->DeviceId, line, oserr, cleanup);
            entry->State = Rp1PinRestorePending;
            __OrderAdd(block, line);
            return cleanup;
        }
        memset(entry, 0, sizeof(*entry));
        return oserr;
    }

    entry->State = Rp1PinApplied;
    __OrderAdd(block, line);
    return OS_EOK;
}

oserr_t
Rp1PinsRestore(
    _InOut_ Rp1GpioBlock_t* block,
    _In_    const char*     pinName)
{
    Rp1PinEntry_t* entry;
    uint32_t       line;
    oserr_t        oserr;

    oserr = __ParsePinName(block, pinName, &line);
    if (oserr != OS_EOK) {
        return oserr;
    }

    entry = &block->Pins[line];
    if (entry->State == Rp1PinIdle) {
        return OS_ENOENT;
    }

    oserr = Rp1StepsRestore(&entry->Steps[0], &entry->Changed);
    if (oserr != OS_EOK) {
        ERROR("RP1 %u: restoring GPIO %u failed: %u", block->DeviceId, line, oserr);
        entry->State = Rp1PinRestorePending;
        return oserr;
    }

    memset(entry, 0, sizeof(*entry));
    __OrderRemove(block, line);
    return OS_EOK;
}

oserr_t
Rp1GpioRestoreAll(
    _InOut_ Rp1GpioBlock_t* block)
{
    oserr_t oserr;

    while (block->ApplyOrderCount != 0) {
        uint32_t       line = block->ApplyOrder[block->ApplyOrderCount - 1U];
        Rp1PinEntry_t* entry = &block->Pins[line];

        oserr = Rp1StepsRestore(&entry->Steps[0], &entry->Changed);
        if (oserr != OS_EOK) {
            ERROR("RP1 %u: restoring GPIO %u during teardown failed: %u",
                  block->DeviceId, line, oserr);
            entry->State = Rp1PinRestorePending;
            return oserr;
        }
        memset(entry, 0, sizeof(*entry));
        block->ApplyOrderCount--;
    }
    return OS_EOK;
}

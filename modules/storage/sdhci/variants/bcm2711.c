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
 * BCM2711 EMMC2 controller variant. The access rules, the shadows and the
 * write delay are described in bcm2711.h.
 *
 * Logging: a hook that fails because of the variant logs the reason here,
 * with the device ID. A failed register write is logged by the engine's
 * SDHCIWrite functions, which know the offset and value.
 */

#define __TRACE
#include <ddk/time.h>
#include <ddk/utils.h>

#include "../controller.h"
#include "../registers.h"
#include "bcm2711.h"
#include "standard.h"

#define __US_PER_SECOND  1000000U
#define __BITS_PER_BYTE  8U
// Offset bits that select a byte inside a 32-bit register word.
#define __WORD_BYTE_MASK 0x3U
#define __BYTE_MASK      0xFFU
#define __HALF_MASK      0xFFFFU

// The SDHCI_SOFTWARE_RESET byte in its 32-bit word, the word at
// SDHCI_CLOCK_CONTROL.
#define __RESET_BYTE_IN_WORD (__BYTE_MASK << ((SDHCI_SOFTWARE_RESET & __WORD_BYTE_MASK) * __BITS_PER_BYTE))

// Software reset bits. A write that sets any of them ends the request that
// the shadows were collected for.
#define __RESET_BITS (SDHCI_RESET_ALL | SDHCI_RESET_COMMAND | SDHCI_RESET_DATA)

static uint32_t
__WordOffset(
    _In_ uint32_t offset)
{
    return offset & ~__WORD_BYTE_MASK;
}

static uint32_t
__FieldShift(
    _In_ uint32_t offset)
{
    return (offset & __WORD_BYTE_MASK) * __BITS_PER_BYTE;
}

static uint32_t
__Merge(
    _In_ uint32_t word,
    _In_ uint32_t offset,
    _In_ uint32_t fieldMask,
    _In_ uint32_t value)
{
    uint32_t shift = __FieldShift(offset);

    return (word & ~(fieldMask << shift)) | ((value & fieldMask) << shift);
}

static SDHCIBcm2711Context_t*
__Context(
    _In_ SDHCIController_t* controller)
{
    return (SDHCIBcm2711Context_t*)controller->VariantContext;
}

uint32_t
SDHCIBcm2711WriteDelayUs(
    _In_ uint32_t cardClockHz)
{
    if (cardClockHz == 0) {
        return SDHCI_BCM2711_STOPPED_DELAY_US;
    }
    if (cardClockHz > SDHCI_BCM2711_DELAY_CLOCK_LIMIT_HZ) {
        return 0;
    }

    // Four card clock periods in microseconds, rounded up. At 400 kHz one
    // period is 2.5 us, so the wait is 10 us. At 200 kHz it is 20 us.
    return (SDHCI_BCM2711_DELAY_CLOCK_PERIODS * __US_PER_SECOND + cardClockHz - 1U) / cardClockHz;
}

static oserr_t
__WriteWord(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           wordOffset,
    _In_ uint32_t           value)
{
    uint32_t delayUs;
    oserr_t  status;

    status = DeviceIoWrite(&controller->Registers, wordOffset, value, sizeof(uint32_t));
    if (status != OS_EOK) {
        return status;
    }

    // At low card clock rates the next write could be lost if it came too
    // soon, so every write waits here before the hook returns. The rate is
    // the one in effect now: CardClockHz is zero from the moment the engine
    // stops the clock until the new rate runs.
    delayUs = SDHCIBcm2711WriteDelayUs(controller->Bus.CardClockHz);
    if (delayUs == 0) {
        return OS_EOK;
    }
    status = DDKStallUs(delayUs);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: waiting %u us after the write to register 0x%02x failed: %u",
            controller->Device->Id, delayUs, wordOffset, status);
    }
    return status;
}

static uint32_t
__ReadWord(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           wordOffset)
{
    return (uint32_t)DeviceIoRead(&controller->Registers, wordOffset, sizeof(uint32_t));
}

static uint32_t
__ReadWordOfField(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           offset)
{
    SDHCIBcm2711Context_t* context = __Context(controller);
    uint32_t               wordOffset = __WordOffset(offset);

    // A register collected in a shadow reads back the value the engine
    // wrote, which the host does not have yet. The command half of the
    // transfer word is never collected, so it is read from the host.
    if (wordOffset == SDHCI_BLOCK_SIZE_COUNT && context->Block.Pending) {
        return context->Block.Value;
    }
    if (wordOffset == SDHCI_TRANSFER_MODE_COMMAND && offset < SDHCI_COMMAND && context->Transfer.Pending) {
        return context->Transfer.Value;
    }
    return __ReadWord(controller, wordOffset);
}

static uint32_t
__ReadWordForUpdate(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           wordOffset)
{
    uint32_t word;

    // Interrupt status is write-one-to-clear. Writing back what was read
    // would clear every bit that is set, so the other bytes are written as
    // zero, which leaves them alone.
    if (wordOffset == SDHCI_INTERRUPT_STATUS) {
        return 0;
    }

    // The software reset bits stay set until the reset is done. Writing a
    // set bit back while changing clock or timeout control would start a new
    // reset, so the reset byte is written as zero. Writing zero has no
    // effect on it.
    word = __ReadWord(controller, wordOffset);
    if (wordOffset == SDHCI_CLOCK_CONTROL) {
        word &= ~__RESET_BYTE_IN_WORD;
    }
    return word;
}

static oserr_t
__UpdateField(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           offset,
    _In_ uint32_t           fieldMask,
    _In_ uint32_t           value)
{
    uint32_t wordOffset = __WordOffset(offset);
    uint32_t word;

    word = __ReadWordForUpdate(controller, wordOffset);
    return __WriteWord(controller, wordOffset, __Merge(word, offset, fieldMask, value));
}

static void
__DropShadows(
    _In_ SDHCIController_t* controller,
    _In_ const char*        reason)
{
    SDHCIBcm2711Context_t* context = __Context(controller);

    // The engine writes these registers with 32-bit writes, so a pending
    // shadow means a 16-bit command was left half built.
    if (context->Block.Pending) {
        WARNING("SDHCI %u: %s dropped the unwritten block size and count 0x%08x",
            controller->Device->Id, reason, context->Block.Value);
    }
    if (context->Transfer.Pending) {
        WARNING("SDHCI %u: %s dropped the unwritten transfer mode 0x%04x",
            controller->Device->Id, reason, context->Transfer.Value & __HALF_MASK);
    }
    context->Block.Pending = false;
    context->Transfer.Pending = false;
}

static oserr_t
__FlushBlock(
    _In_ SDHCIController_t* controller)
{
    SDHCIBcm2711Context_t* context = __Context(controller);

    if (!context->Block.Pending) {
        return OS_EOK;
    }

    // The shadow is used up even when the write fails. The request it
    // belongs to fails with the write.
    context->Block.Pending = false;
    return __WriteWord(controller, SDHCI_BLOCK_SIZE_COUNT, context->Block.Value);
}

static void
__CollectHalf(
    _In_ SDHCIController_t*    controller,
    _In_ SDHCIBcm2711Shadow_t* shadow,
    _In_ uint32_t              offset,
    _In_ uint16_t              value)
{
    // The first half collected starts from the register as it is, so the
    // other half keeps its value when the word is written.
    if (!shadow->Pending) {
        shadow->Value = __ReadWord(controller, __WordOffset(offset));
        shadow->Pending = true;
    }
    shadow->Value = __Merge(shadow->Value, offset, __HALF_MASK, value);
}

static oserr_t
__WriteCommand16(
    _In_ SDHCIController_t* controller,
    _In_ uint16_t           value)
{
    SDHCIBcm2711Context_t* context = __Context(controller);
    uint32_t               word;
    oserr_t                status;

    // The command write starts the command, so block size and count must be
    // in the host first. Then transfer mode and command go in one write.
    status = __FlushBlock(controller);
    if (status != OS_EOK) {
        return status;
    }

    if (context->Transfer.Pending) {
        word = context->Transfer.Value;
    } else {
        word = __ReadWord(controller, SDHCI_TRANSFER_MODE_COMMAND);
    }
    context->Transfer.Pending = false;
    return __WriteWord(controller, SDHCI_TRANSFER_MODE_COMMAND, __Merge(word, SDHCI_COMMAND, __HALF_MASK, value));
}

static bool
__IsShadowedWord(
    _In_ uint32_t offset)
{
    uint32_t wordOffset = __WordOffset(offset);

    return wordOffset == SDHCI_BLOCK_SIZE_COUNT || wordOffset == SDHCI_TRANSFER_MODE_COMMAND;
}

static uint8_t
__Read8(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           offset)
{
    return (uint8_t)((__ReadWordOfField(controller, offset) >> __FieldShift(offset)) & __BYTE_MASK);
}

static uint16_t
__Read16(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           offset)
{
    return (uint16_t)((__ReadWordOfField(controller, offset) >> __FieldShift(offset)) & __HALF_MASK);
}

static uint32_t
__Read32(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           offset)
{
    return __ReadWord(controller, offset);
}

static oserr_t
__Write8(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           offset,
    _In_ uint8_t            value)
{
    // Block size, block count, transfer mode and command are 16-bit
    // registers. A byte write there would bypass the shadows.
    if (__IsShadowedWord(offset)) {
        ERROR("SDHCI %u: 8-bit write to the 16-bit register at 0x%02x refused",
            controller->Device->Id, offset);
        return OS_EINVALPARAMS;
    }

    // A reset ends the request the shadows were collected for. They are
    // dropped before the write, so even a failed reset write leaves none.
    if (offset == SDHCI_SOFTWARE_RESET && (value & __RESET_BITS) != 0) {
        __DropShadows(controller, (value & SDHCI_RESET_ALL) != 0 ? "full reset" : "line reset");
    }
    return __UpdateField(controller, offset, __BYTE_MASK, value);
}

static oserr_t
__Write16(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           offset,
    _In_ uint16_t           value)
{
    SDHCIBcm2711Context_t* context = __Context(controller);

    if ((offset & 1U) != 0) {
        ERROR("SDHCI %u: 16-bit write to the odd offset 0x%02x refused", controller->Device->Id, offset);
        return OS_EINVALPARAMS;
    }

    switch (offset) {
        case SDHCI_BLOCK_SIZE:
        case SDHCI_BLOCK_COUNT:
            __CollectHalf(controller, &context->Block, offset, value);
            return OS_EOK;
        case SDHCI_TRANSFER_MODE:
            __CollectHalf(controller, &context->Transfer, offset, value);
            return OS_EOK;
        case SDHCI_COMMAND:
            return __WriteCommand16(controller, value);
        default:
            return __UpdateField(controller, offset, __HALF_MASK, value);
    }
}

static oserr_t
__Write32(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           offset,
    _In_ uint32_t           value)
{
    SDHCIBcm2711Context_t* context = __Context(controller);
    oserr_t                status;

    if ((offset & __WORD_BYTE_MASK) != 0) {
        ERROR("SDHCI %u: 32-bit write to the unaligned offset 0x%02x refused",
            controller->Device->Id, offset);
        return OS_EINVALPARAMS;
    }

    // A full word replaces what a shadow collected for the same word. A
    // write of transfer mode and command starts a command just like a 16-bit
    // command write, so collected block values go to the host first.
    if (offset == SDHCI_BLOCK_SIZE_COUNT) {
        context->Block.Pending = false;
    } else if (offset == SDHCI_TRANSFER_MODE_COMMAND) {
        status = __FlushBlock(controller);
        if (status != OS_EOK) {
            return status;
        }
        context->Transfer.Pending = false;
    }
    return __WriteWord(controller, offset, value);
}

static uint32_t
__WriteDelayUs(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           cardClockHz)
{
    (void)controller;
    return SDHCIBcm2711WriteDelayUs(cardClockHz);
}

static oserr_t
__InterpretCapabilities(
    _In_  SDHCIController_t*            controller,
    _In_  const SDHCIRawCapabilities_t* raw,
    _Out_ SDHCICapabilities_t*          capabilitiesOut)
{
    oserr_t status;

    status = SDHCIStandardDecodeCapabilities(controller, raw, capabilitiesOut);
    if (status != OS_EOK) {
        return status;
    }

    // The controller hangs when the card clock is far below its input clock
    // (see SDHCI_BCM2711_MINIMUM_CLOCK_HZ). The divider alone would allow
    // about 49 kHz from a 100 MHz base clock.
    if (capabilitiesOut->MinimumClockHz < SDHCI_BCM2711_MINIMUM_CLOCK_HZ) {
        capabilitiesOut->MinimumClockHz = SDHCI_BCM2711_MINIMUM_CLOCK_HZ;
    }

    // Multiple-block transfers must end with Auto CMD12. Linux sets the
    // same rule for this host (SDHCI_QUIRK_MULTIBLOCK_READ_ACMD12).
    capabilitiesOut->HostFlags |= SD_HOST_FLAG_AUTO_CMD12_REQUIRED;
    return OS_EOK;
}

static oserr_t
__RestoreConfiguration(
    _In_ SDHCIController_t* controller)
{
    // The reset write already dropped the shadows. This covers a reset that
    // did not go through the 8-bit write hook.
    __DropShadows(controller, "full reset restore");
    return OS_EOK;
}

const SDHCIVariant_t g_sdhciBcm2711Variant = {
    .Name = "bcm2711",
    .Flags = 0,
    .ContextSize = sizeof(SDHCIBcm2711Context_t),
    .RegisterWindowSize = SDHCI_REGISTER_WINDOW_SIZE,
    .ConfigWindowSize = 0,
    .Read8 = __Read8,
    .Read16 = __Read16,
    .Read32 = __Read32,
    .Write8 = __Write8,
    .Write16 = __Write16,
    .Write32 = __Write32,
    .WriteDelayUs = __WriteDelayUs,
    .InterpretCapabilities = __InterpretCapabilities,
    .RestoreConfiguration = __RestoreConfiguration,
    // The EMMC2 host has no pin or clock selection outside the standard
    // registers.
    .ConfigureBus = SDHCIStandardConfigureBus
};

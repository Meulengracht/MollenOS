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
 * The read-only check of an MMU-500 that Vali does not start
 * (docs/acpi-device-bus-design.md, D20). See fwstate.h for the rule.
 * Every register access goes through the read macros of registers.h, so the
 * host tests run this file against a register model that counts writes.
 * This file has no write.
 */

#include <arm64/smmu500-fwstate.h>
#include "registers.h"
#include <string.h>

// sIDR0 fields (Arm IHI 0062D.c, section 9.6.1).
#define __IDR0_SLOT_COUNT(idr0)   ((idr0) & 0xFFU)         // NUMSMRG [7:0]
#define __IDR0_EXIDS              (1U << 8)                // 16-bit stream IDs
#define __IDR0_SID_BITS(idr0)     (((idr0) >> 9) & 0xFU)   // NUMSIDB [12:9]

// sIDR1 fields (section 9.6.2).
#define __IDR1_PAGE_64K           (1U << 31)               // PAGESIZE
#define __IDR1_PAGE_INDEX(idr1)   (((idr1) >> 28) & 7U)    // NUMPAGENDXB [30:28]
#define __IDR1_BANK_COUNT(idr1)   ((idr1) & 0xFFU)         // NUMCB [7:0]

// sCR0.USFCFG: a stream no slot matches faults when set, passes when clear.
#define __CR0_UNMATCHED_FAULT     SMMU500_CR0_UNMATCHED_FAULT

// SMR fields (section 9.6.29). In extended mode, ID is [15:0] and MASK is
// [31:16], and slot validity lives in S2CR.EXIDVALID (bit 10).
#define __SMR_ID(smr)             ((smr) & SMMU500_SMR_ID_MASK)
#define __SMR_MASK(smr)           (((smr) >> SMMU500_SMR_MASK_SHIFT) & SMMU500_SMR_ID_MASK)
#define __SMR_EXID_ID(smr)        ((smr) & SMMU500_SMR_EXID_ID_MASK)
#define __SMR_EXID_MASK(smr)      (((smr) >> SMMU500_SMR_MASK_SHIFT) & SMMU500_SMR_EXID_ID_MASK)

// S2CR fields (section 9.6.30).
#define __S2CR_TYPE(s2cr)         (((s2cr) >> 16) & 3U)    // TYPE [17:16]
#define __S2CR_BANK(s2cr)         ((s2cr) & 0xFFU)         // CBNDX [7:0]
#define __S2CR_TYPE_TRANSLATE     0U
#define __S2CR_TYPE_BYPASS        1U
#define __S2CR_TYPE_FAULT         2U

static bool
__SlotIsValid(
    _In_ const SMMU500FirmwareState_t* state,
    _In_ uint32_t                      slot)
{
    if (state->StreamIdFormat == SMMU500StreamIdExtended) {
        return (state->Routes[slot] & SMMU500_S2CR_EXIDVALID) != 0;
    }
    return (state->Matches[slot] & SMMU500_SMR_VALID) != 0;
}

// CBAR.TYPE [17:16] (section 10.6.1).
#define __CBAR_TYPE(cbar)         (((cbar) >> 16) & 3U)
#define __CBAR_TYPE_STAGE1_STAGE2_FAULT 2U

// SCTLR.M: the bank translates.
#define __SCTLR_TRANSLATES        SMMU500_SCTLR_ENABLE

static const char* const g_verdictTexts[] = {
    [SMMU500StreamBypass]            = "bypasses the unit",
    [SMMU500StreamUntranslatedBank]  = "goes to a bank with translation off",
    [SMMU500StreamUnitUnreadable]    = "the unit can't be judged",
    [SMMU500StreamIdTooWide]         = "has more ID bits than the unit",
    [SMMU500StreamFaults]            = "faults",
    [SMMU500StreamConflict]          = "matches two slots",
    [SMMU500StreamNotInSlotsRead]    = "matches no slot of the first 128",
    [SMMU500StreamReservedType]      = "goes to a slot of reserved type",
    [SMMU500StreamBankOutOfRange]    = "goes to a bank past the last bank",
    [SMMU500StreamBankOutsideWindow] = "goes to a bank outside the register window",
    [SMMU500StreamBankFaults]        = "goes to a bank whose stage 2 faults",
    [SMMU500StreamTranslates]        = "goes to a bank with translation on"
};

const char*
SMMU500StreamVerdictText(
    _In_ enum SMMU500StreamVerdict verdict)
{
    if ((unsigned int)verdict >= sizeof(g_verdictTexts) / sizeof(g_verdictTexts[0])) {
        return "unknown";
    }
    return g_verdictTexts[verdict];
}

bool
SMMU500StreamVerdictIsDirect(
    _In_ enum SMMU500StreamVerdict verdict)
{
    return verdict == SMMU500StreamBypass || verdict == SMMU500StreamUntranslatedBank;
}

static void
__Unreadable(
    _InOut_ SMMU500FirmwareState_t* state,
    _In_    const char*             failure)
{
    state->Kind = SMMU500FirmwareUnitUnreadable;
    state->Failure = failure;
}

// Reads CBAR and SCTLR of every bank a valid translate slot names. A bank is
// read once, however many slots name it. The bank's page starts at
// ContextBase (the global space, 2^(NUMPAGENDXB + 1) pages) plus the bank
// index in pages, and its CBAR is in global register page 1.
static void
__ReadNamedBanks(
    _In_    uintptr_t               registers,
    _In_    uint64_t                windowLength,
    _InOut_ SMMU500FirmwareState_t* state)
{
    uint32_t pageShift = (state->Id1 & __IDR1_PAGE_64K) != 0 ? 16U : 12U;
    uint32_t pageCount = 1U << (__IDR1_PAGE_INDEX(state->Id1) + 1U);
    uint64_t contextBase = (uint64_t)pageCount << pageShift;
    uint64_t attributes;
    uint64_t control;
    uint32_t bank;

    for (uint32_t slot = 0; slot < state->SlotsRead; slot++) {
        if (!__SlotIsValid(state, slot) ||
            __S2CR_TYPE(state->Routes[slot]) != __S2CR_TYPE_TRANSLATE) {
            continue;
        }

        bank = __S2CR_BANK(state->Routes[slot]);
        if (bank >= state->BankCount || state->Banks[bank].Kind != SMMU500FirmwareBankNotNamed) {
            continue;
        }

        // The context space holds one page per bank, as many pages as the
        // global space. Both registers must lie inside the window.
        attributes = (1ULL << pageShift) + SMMU500_CBAR(bank);
        control = contextBase + ((uint64_t)bank << pageShift) + SMMU500_CB_SCTLR;
        if (bank >= pageCount || attributes + 4U > windowLength || control + 4U > windowLength) {
            state->Banks[bank].Kind = SMMU500FirmwareBankOutsideWindow;
            continue;
        }

        state->Banks[bank].Attributes = __SMMU500Read32(registers, (unsigned int)attributes);
        state->Banks[bank].Control = __SMMU500Read32(registers, (unsigned int)control);
        state->Banks[bank].Kind = SMMU500FirmwareBankRead;
    }
}

void
SMMU500FirmwareStateRead(
    _In_  uintptr_t               registers,
    _In_  uint64_t                windowLength,
    _Out_ SMMU500FirmwareState_t* stateOut)
{
    memset(stateOut, 0, sizeof(*stateOut));

    // The global register page 0 holds the ID registers, sCR0 and the 128
    // SMR and S2CR slots read (up to offset 0xDFC). Its first 4 KiB must be in
    // the window before anything is read.
    if (registers == 0 || windowLength < 0x1000U) {
        __Unreadable(stateOut, "the register window is shorter than one page");
        return;
    }

    stateOut->Id0 = __SMMU500Read32(registers, SMMU500_IDR0);
    stateOut->Id1 = __SMMU500Read32(registers, SMMU500_IDR1);
    stateOut->Id7 = __SMMU500Read32(registers, SMMU500_IDR7);

    // A block without its clock or a missing unit reads 0 or all ones.
    if (stateOut->Id0 == 0 || stateOut->Id0 == UINT32_MAX || stateOut->Id1 == UINT32_MAX) {
        __Unreadable(stateOut, "sIDR0 or sIDR1 reads 0 or all ones");
        return;
    }
    if ((stateOut->Id0 & SMMU500_IDR0_MATCHING) == 0) {
        __Unreadable(stateOut, "the unit has no stream matching");
        return;
    }
    stateOut->Control = __SMMU500Read32(registers, SMMU500_CR0);
    if ((stateOut->Control & SMMU500_CR0_EXIDENABLE) != 0) {
        if ((stateOut->Id0 & __IDR0_EXIDS) == 0) {
            __Unreadable(stateOut, "sCR0.EXIDENABLE is set without sIDR0.EXIDS");
            return;
        }
        stateOut->StreamIdFormat = SMMU500StreamIdExtended;
        stateOut->StreamIdMask = SMMU500_SMR_EXID_ID_MASK;
    } else {
        stateOut->StreamIdFormat = SMMU500StreamIdStandard;
        stateOut->StreamIdMask = (1U << __IDR0_SID_BITS(stateOut->Id0)) - 1U;
    }

    stateOut->SlotCount = __IDR0_SLOT_COUNT(stateOut->Id0);
    stateOut->BankCount = __IDR1_BANK_COUNT(stateOut->Id1);
    if (stateOut->SlotCount == 0) {
        __Unreadable(stateOut, "the unit has no stream match slots");
        return;
    }
    stateOut->SlotsRead = stateOut->SlotCount < SMMU500_FIRMWARE_MAX_SLOTS ?
        stateOut->SlotCount : SMMU500_FIRMWARE_MAX_SLOTS;

    for (uint32_t slot = 0; slot < stateOut->SlotsRead; slot++) {
        stateOut->Matches[slot] = __SMMU500Read32(registers, SMMU500_SMR(slot));
        stateOut->Routes[slot] = __SMMU500Read32(registers, SMMU500_S2CR(slot));
    }

    __ReadNamedBanks(registers, windowLength, stateOut);
    stateOut->Kind = SMMU500FirmwareUnitRead;
}

// Tells what a translate slot does: the bank must exist, lie in the window,
// not fault at stage 2 and not translate.
static enum SMMU500StreamVerdict
__CheckBank(
    _In_ const SMMU500FirmwareState_t* state,
    _In_ uint32_t                      bank)
{
    if (bank >= state->BankCount) {
        return SMMU500StreamBankOutOfRange;
    }
    if (state->Banks[bank].Kind != SMMU500FirmwareBankRead) {
        return SMMU500StreamBankOutsideWindow;
    }
    if (__CBAR_TYPE(state->Banks[bank].Attributes) == __CBAR_TYPE_STAGE1_STAGE2_FAULT) {
        return SMMU500StreamBankFaults;
    }
    if ((state->Banks[bank].Control & __SCTLR_TRANSLATES) != 0) {
        return SMMU500StreamTranslates;
    }
    return SMMU500StreamUntranslatedBank;
}

enum SMMU500StreamVerdict
SMMU500FirmwareStreamCheck(
    _In_  const SMMU500FirmwareState_t* state,
    _In_  uint32_t                      streamId,
    _Out_ uint32_t*                     slotOut,
    _Out_ uint32_t*                     bankOut)
{
    uint32_t matched = UINT32_MAX;
    uint32_t matches = 0;
    uint32_t route;

    *slotOut = UINT32_MAX;
    *bankOut = UINT32_MAX;
    if (state->Kind != SMMU500FirmwareUnitRead) {
        return SMMU500StreamUnitUnreadable;
    }
    if ((streamId & ~state->StreamIdMask) != 0) {
        return SMMU500StreamIdTooWide;
    }

    // With CLIENTPD set the unit takes part in no access.
    if ((state->Control & SMMU500_CR0_CLIENTPD) != 0) {
        return SMMU500StreamBypass;
    }

    // A slot matches when every ID bit its mask does not ignore is equal.
    for (uint32_t slot = 0; slot < state->SlotsRead; slot++) {
        uint32_t match = state->Matches[slot];
        uint32_t slotId;
        uint32_t slotMask;

        if (!__SlotIsValid(state, slot)) {
            continue;
        }
        if (state->StreamIdFormat == SMMU500StreamIdExtended) {
            slotId = __SMR_EXID_ID(match);
            slotMask = __SMR_EXID_MASK(match);
        } else {
            slotId = __SMR_ID(match);
            slotMask = __SMR_MASK(match);
        }
        if (((streamId ^ slotId) & ~slotMask & state->StreamIdMask) == 0) {
            matched = slot;
            matches++;
        }
    }

    if (matches > 1) {
        return SMMU500StreamConflict;
    }
    if (matches == 0) {
        if (state->SlotsRead < state->SlotCount) {
            return SMMU500StreamNotInSlotsRead;
        }
        return (state->Control & __CR0_UNMATCHED_FAULT) != 0 ? SMMU500StreamFaults : SMMU500StreamBypass;
    }

    *slotOut = matched;
    route = state->Routes[matched];
    switch (__S2CR_TYPE(route)) {
        case __S2CR_TYPE_BYPASS:
            return SMMU500StreamBypass;
        case __S2CR_TYPE_FAULT:
            return SMMU500StreamFaults;
        case __S2CR_TYPE_TRANSLATE:
            *bankOut = __S2CR_BANK(route);
            return __CheckBank(state, *bankOut);
        default:
            return SMMU500StreamReservedType;
    }
}

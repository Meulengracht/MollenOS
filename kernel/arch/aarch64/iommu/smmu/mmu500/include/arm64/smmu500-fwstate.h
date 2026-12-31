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
 * The state firmware left in an MMU-500 that Vali does not start, read once
 * and without writing any register (docs/acpi-device-bus-design.md, D20).
 *
 * Normal boots never start an MMU-500 (__SkipReason in ../units.c). Firmware
 * may still route a device's streams through it. A device behind such a unit
 * may use direct DMA only when every one of its stream IDs passes the unit
 * untranslated:
 *   - sCR0.CLIENTPD is set (the unit lets every access through), or
 *   - one stream match slot (SMR) matches the stream, and its S2CR is of type
 *     bypass, or of type translate into a context bank whose SCTLR.M is 0
 *     and whose CBAR type is 0 (stage 2 only), 1 (stage 1, stage 2 bypass)
 *     or 3 (stage 1 then stage 2), or
 *   - no slot matches and sCR0.USFCFG is 0.
 * The stage 2 of a nested bank belongs to the hypervisor and is not judged.
 * Everything else gives the stream no route: a fault type, a bank with M 1,
 * a bank of CBAR type 2 (stage 2 faults), an unmatched stream with USFCFG 1,
 * two matching slots, a reserved S2CR type, a bank index past the last
 * bank, a bank outside the register window, or a unit that can't be read.
 *
 * Only slots 0 to 127 are read. Qualcomm's hypervisor does not trap and
 * emulate the slots above the architected 128 correctly (the comment in
 * qcom_smmu_cfg_probe, drivers/iommu/arm/arm-smmu/arm-smmu-qcom.c in Linux).
 * A stream that matches none of the slots read, on a unit that has more,
 * gets no route, as a slot above 127 could fault or translate it.
 */

#ifndef __ARM_SMMU500_FIRMWARE_STATE_H__
#define __ARM_SMMU500_FIRMWARE_STATE_H__

#include <os/osdefs.h>

// Most stream match slots read, see above.
#define SMMU500_FIRMWARE_MAX_SLOTS 128U

// Most context banks a unit can have: sIDR1.NUMCB is 8 bits wide.
#define SMMU500_FIRMWARE_MAX_BANKS 256U

/**
 * Stream ID encoding used by the unit's SMR and S2CR registers.
 */
enum SMMU500StreamIdFormat {
    // 15-bit ID in SMR[14:0], 15-bit mask in SMR[30:16], valid bit in SMR[31].
    SMMU500StreamIdStandard = 0,
    // 16-bit ID in SMR[15:0], 16-bit mask in SMR[31:16], valid bit in S2CR[10].
    SMMU500StreamIdExtended
};

/**
 * Whether the unit was read.
 */
enum SMMU500FirmwareStateKind {
    // Not read yet. The zero value.
    SMMU500FirmwareUnitNotRead = 0,
    // Read. The fields below describe the unit.
    SMMU500FirmwareUnitRead,
    // The unit can't be judged. Failure says why. Never read again.
    SMMU500FirmwareUnitUnreadable
};

/**
 * What was read of one context bank.
 */
enum SMMU500FirmwareBankKind {
    // No slot read routes a stream into the bank, so it was not read.
    SMMU500FirmwareBankNotNamed = 0,
    // Attributes and Control hold CBAR and SCTLR of the bank.
    SMMU500FirmwareBankRead,
    // The bank's registers lie outside the register window of the IORT.
    SMMU500FirmwareBankOutsideWindow
};

/**
 * @brief The state of one MMU-500 as firmware left it.
 *
 * Control is sCR0. Id0, Id1 and Id7 are sIDR0, sIDR1 and sIDR7. SlotCount is
 * the number of stream match slots the unit has (sIDR0.NUMSMRG), SlotsRead
 * the number read (at most SMMU500_FIRMWARE_MAX_SLOTS). Matches and Routes
 * hold SMR and S2CR of each slot read. BankCount is sIDR1.NUMCB. Banks has
 * one entry per bank, with CBAR and SCTLR of the banks a slot read routes
 * into. StreamIdMask has one bit for each stream ID bit (sIDR0.NUMSIDB).
 */
typedef struct SMMU500FirmwareState {
    enum SMMU500FirmwareStateKind Kind;
    const char*                   Failure;
    uint32_t                      Control;
    uint32_t                      Id0;
    uint32_t                      Id1;
    uint32_t                      Id7;
    uint32_t                      SlotCount;
    uint32_t                      SlotsRead;
    uint32_t                      BankCount;
    uint32_t                      StreamIdMask;
    enum SMMU500StreamIdFormat    StreamIdFormat;
    uint32_t                      Matches[SMMU500_FIRMWARE_MAX_SLOTS];
    uint32_t                      Routes[SMMU500_FIRMWARE_MAX_SLOTS];
    struct {
        enum SMMU500FirmwareBankKind Kind;
        uint32_t                     Attributes;
        uint32_t                     Control;
    } Banks[SMMU500_FIRMWARE_MAX_BANKS];
} SMMU500FirmwareState_t;

/**
 * What the unit does with one stream ID.
 */
enum SMMU500StreamVerdict {
    // Passes untranslated: CLIENTPD, a bypass slot, or unmatched with
    // USFCFG 0. Direct DMA.
    SMMU500StreamBypass,
    // A translate slot into a bank with SCTLR.M 0. Direct DMA.
    SMMU500StreamUntranslatedBank,
    // Every value below means no route.
    // The unit can't be judged (Failure of the state).
    SMMU500StreamUnitUnreadable,
    // The stream ID has bits the unit does not have (sIDR0.NUMSIDB).
    SMMU500StreamIdTooWide,
    // A slot of type fault, or unmatched with USFCFG 1.
    SMMU500StreamFaults,
    // Two slots read match the stream. The unit refuses the access.
    SMMU500StreamConflict,
    // No slot read matches, and the unit has slots that were not read.
    SMMU500StreamNotInSlotsRead,
    // The S2CR type is 3, which is reserved.
    SMMU500StreamReservedType,
    // The S2CR names a bank past the last bank.
    SMMU500StreamBankOutOfRange,
    // The bank lies outside the register window.
    SMMU500StreamBankOutsideWindow,
    // The bank is of CBAR type 2: stage 2 faults every access.
    SMMU500StreamBankFaults,
    // The bank translates (SCTLR.M 1).
    SMMU500StreamTranslates
};

/**
 * @brief Reads the state of a unit once, without writing any register.
 *
 * Reads sIDR0, sIDR1, sIDR7 and sCR0, then SMR and S2CR of slots 0 to
 * SlotsRead - 1, then CBAR and SCTLR of each bank that a valid translate
 * slot names. Each register is read once. The caller logs before and after.
 *
 * @param registers    Kernel address of the unit's register window, mapped
 *                     as device memory.
 * @param windowLength Bytes in the window (the IORT's span of the unit).
 * @param stateOut     Receives the state. Always written: Kind is
 *                     SMMU500FirmwareUnitRead, or
 *                     SMMU500FirmwareUnitUnreadable with Failure set.
 */
KERNELABI void KERNELAPI
SMMU500FirmwareStateRead(
    _In_  uintptr_t               registers,
    _In_  uint64_t                windowLength,
    _Out_ SMMU500FirmwareState_t* stateOut);

/**
 * @brief Tells what the unit does with one stream ID, from a state that
 * SMMU500FirmwareStateRead filled. Reads no register.
 *
 * @param state    The state of the unit.
 * @param streamId The stream ID, as the IORT maps the device to the unit.
 * @param slotOut  Receives the matching slot, or UINT32_MAX when none.
 * @param bankOut  Receives the bank of a translate slot, or UINT32_MAX.
 * @return The verdict.
 */
KERNELABI enum SMMU500StreamVerdict KERNELAPI
SMMU500FirmwareStreamCheck(
    _In_  const SMMU500FirmwareState_t* state,
    _In_  uint32_t                      streamId,
    _Out_ uint32_t*                     slotOut,
    _Out_ uint32_t*                     bankOut);

/**
 * @brief Tells whether a verdict lets the stream use direct DMA.
 *
 * @param verdict A verdict of SMMU500FirmwareStreamCheck.
 * @return true for SMMU500StreamBypass and SMMU500StreamUntranslatedBank.
 */
KERNELABI bool KERNELAPI
SMMU500StreamVerdictIsDirect(
    _In_ enum SMMU500StreamVerdict verdict);

/**
 * @brief The text the log uses for a verdict.
 *
 * @param verdict A verdict of SMMU500FirmwareStreamCheck.
 * @return Static text, "unknown" for a value outside the enum.
 */
KERNELABI KERNELAPI const char*
SMMU500StreamVerdictText(
    _In_ enum SMMU500StreamVerdict verdict);

#endif //!__ARM_SMMU500_FIRMWARE_STATE_H__

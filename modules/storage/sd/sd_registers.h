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
 * Decoding of the SD card registers CID, CSD and SCR (SD Physical Layer
 * Simplified Specification, sections 5.2, 5.3 and 5.6), and of the two
 * status blocks the card sends as data: the SD status (4.10.2) and the
 * switch status of CMD6 (4.3.10).
 *
 * CID and CSD are 128-bit registers that arrive in an R2 response. The host
 * delivers them normalized (see SDResult_t.Response), and fields are read
 * with SDResponseBits using the bit numbers of the specification tables. SCR
 * is a 64-bit register that ACMD51 sends as 8 data bytes, most significant
 * byte first. The SD status and the switch status are 512 bits each, sent as
 * 64 data bytes, also most significant byte first.
 *
 * The functions only decode memory. They make no I/O and do not log, so the
 * caller decides how to report a rejected register.
 */

#ifndef __SD_REGISTERS_H__
#define __SD_REGISTERS_H__

#include <os/osdefs.h>
#include "sd_commands.h"

/**
 * @brief Decoded card identification register (CID).
 *
 * The text fields hold the raw bytes from the card with a terminating zero
 * added. Cards may put any byte there, so a caller that prints or stores them
 * must replace characters it cannot use.
 */
typedef struct SDCid {
    // MID: manufacturer ID, assigned by the SD Association.
    uint8_t  ManufacturerId;
    // OID: two ASCII characters naming the OEM or application.
    char     OemId[3];
    // PNM: five ASCII characters naming the product.
    char     ProductName[6];
    // PRV: product revision as two BCD digits, major in bits 7:4, minor in 3:0.
    uint8_t  ProductRevision;
    // PSN: 32-bit serial number. Some cards report zero.
    uint32_t SerialNumber;
    // MDT: year (2000 to 2255) and month (1 to 12 on a valid card) of manufacture.
    uint16_t ManufactureYear;
    uint8_t  ManufactureMonth;
} SDCid_t;

// CSD_STRUCTURE values the decoder accepts. Version 3 (value 2) is used by
// SDUC cards, which are out of scope, and value 3 is reserved.
#define SD_CSD_VERSION_1 0U
#define SD_CSD_VERSION_2 1U

// Bit of SDCsd_t.CommandClasses for command class 10 (switch), which holds
// CMD6 SWITCH_FUNC. Only a card in this class can switch to high speed.
#define SD_CSD_CLASS_SWITCH (1U << 10)

/**
 * @brief Decoded card specific data register (CSD), version 1 or 2.
 *
 * Version 1 is used by standard capacity cards (SDSC, up to 2 GiB, or 4 GiB
 * with 2048-byte blocks). Version 2 is used by high capacity cards (SDHC and
 * SDXC) and fixes most fields to constant values.
 */
typedef struct SDCsd {
    // CSD_STRUCTURE: SD_CSD_VERSION_1 or SD_CSD_VERSION_2.
    uint8_t  Structure;
    // TAAC: raw read access time code. Bits 2:0 select the time unit (1 ns
    // times a power of ten) and bits 6:3 the factor (see SDCsdReadAccessNs).
    // Version 2 fixes it to 0x0E, which means 1 ms.
    uint8_t  ReadAccessTime;
    // NSAC: the part of the read access time that depends on the clock, in
    // units of 100 clock cycles. Version 2 fixes it to zero.
    uint8_t  ReadAccessClocks;
    // R2W_FACTOR: log2 of how much longer a write takes than a read, 0 to 5.
    // Version 2 fixes it to 2 (four times).
    uint8_t  WriteSpeedFactor;
    // TRAN_SPEED: raw maximum transfer rate code. 0x32 means 25 MHz.
    uint8_t  TransferSpeed;
    // CCC: bit mask of the command classes the card supports.
    uint16_t CommandClasses;
    // READ_BL_LEN: log2 of the read block length in bytes. Always 9 in
    // version 2. Version 1 allows 9, 10 and 11 (512 to 2048 bytes).
    uint8_t  ReadBlockLengthLog2;
    // C_SIZE: 12 bits in version 1, 22 bits in version 2.
    uint32_t DeviceSize;
    // C_SIZE_MULT: 3-bit size multiplier. Version 1 only, zero for version 2.
    uint8_t  DeviceSizeMultiplier;
    // PERM_WRITE_PROTECT: the card is write protected for good.
    bool     PermanentWriteProtect;
    // TMP_WRITE_PROTECT: the card is write protected until the bit is cleared.
    bool     TemporaryWriteProtect;
    // Capacity in 512-byte sectors, computed from the fields above.
    uint64_t SectorCount;
} SDCsd_t;

// SCR_STRUCTURE value the decoder accepts (SCR version 1.0).
#define SD_SCR_VERSION_1 0U

// SD_SPEC value of a card that follows version 1.10 of the specification.
// CMD6 SWITCH_FUNC, and with it high speed, came with version 1.10, so a
// smaller SDScr_t.SpecVersion means a card without CMD6.
#define SD_SCR_SPEC_VERSION_1_10 1U

// Bits of SDScr_t.BusWidths (SD_BUS_WIDTHS).
#define SD_SCR_BUS_WIDTH_1 0x1U
#define SD_SCR_BUS_WIDTH_4 0x4U

// Bits of SDScr_t.CommandSupport (CMD_SUPPORT).
// CMD20 SPEED_CLASS_CONTROL.
#define SD_SCR_COMMAND_SPEED_CLASS     0x1U
// CMD23 SET_BLOCK_COUNT.
#define SD_SCR_COMMAND_SET_BLOCK_COUNT 0x2U
// CMD48 and CMD49, extension register single block commands.
#define SD_SCR_COMMAND_EXTENSION       0x4U
// CMD58 and CMD59, extension register multi-block commands.
#define SD_SCR_COMMAND_EXTENSION_MULTI 0x8U

/**
 * @brief Decoded SD configuration register (SCR), structure version 1.0.
 *
 * The specification version the card follows is spread over four fields.
 * SD_SPEC 0 is version 1.0 and 1.01, 1 is 1.10, and 2 is 2.00. With SD_SPEC 2,
 * SD_SPEC3 set means 3.0x, SD_SPEC4 set means 4.xx, and a nonzero SD_SPECX
 * means 5.xx and later.
 */
typedef struct SDScr {
    // SCR_STRUCTURE: always SD_SCR_VERSION_1 after a successful decode.
    uint8_t Structure;
    // SD_SPEC, SD_SPEC3, SD_SPEC4 and SD_SPECX, see above.
    uint8_t SpecVersion;
    bool    SpecVersion3;
    bool    SpecVersion4;
    uint8_t SpecVersionX;
    // DATA_STAT_AFTER_ERASE: the value erased bits read back as.
    bool    DataAfterErase;
    // SD_SECURITY: the security version the card supports. Zero means none.
    uint8_t Security;
    // SD_BUS_WIDTHS: SD_SCR_BUS_WIDTH_* bits for the bus widths the card supports.
    uint8_t BusWidths;
    // CMD_SUPPORT: SD_SCR_COMMAND_* bits for optional commands the card supports.
    uint8_t CommandSupport;
} SDScr_t;

// Values of SDSsr_t.BusWidth (DAT_BUS_WIDTH). 1 and 3 are reserved.
#define SD_SSR_BUS_WIDTH_1 0U
#define SD_SSR_BUS_WIDTH_4 2U

/**
 * @brief Decoded SD Status register (SSR), the fields setup checks.
 *
 * The SD status is a 512-bit block of card state that ACMD13 sends as a data
 * read. Unlike the 32-bit card status in an R1 answer, it describes the bus
 * and the card's features. Setup reads it after the switch to four data lines
 * to see that the card agrees about the number of lines.
 */
typedef struct SDSsr {
    // DAT_BUS_WIDTH: number of data lines the card uses, SD_SSR_BUS_WIDTH_*.
    uint8_t  BusWidth;
    // SECURED_MODE: the card is in secured mode.
    bool     SecuredMode;
    // SD_CARD_TYPE: 0 for a normal card that can be written, 1 for a read
    // only card (SD ROM).
    uint16_t CardType;
} SDSsr_t;

// Values of the access mode group (function group 1) in the switch status.
// Default speed and high speed are the functions at 3.3 V. At 1.8 V the same
// numbers name SD UHS timings: 0 is SDR12 and 1 is SDR25, and 2 to 4 exist
// only there (UHS_*_BUS_SPEED in Linux include/linux/mmc/card.h).
#define SD_SWITCH_ACCESS_DEFAULT    0U
#define SD_SWITCH_ACCESS_HIGH_SPEED 1U
#define SD_SWITCH_ACCESS_SDR12      0U
#define SD_SWITCH_ACCESS_SDR25      1U
#define SD_SWITCH_ACCESS_SDR50      2U
#define SD_SWITCH_ACCESS_SDR104     3U
#define SD_SWITCH_ACCESS_DDR50      4U
// Function number the card reports when the asked function cannot be
// selected (or, after switch mode, was not selected).
#define SD_SWITCH_FUNCTION_ERROR    0xFU

// Data structure versions of the switch status the decoder accepts. Version
// 0 defines bits 511:376, version 1 adds the busy status in bits 375:272.
#define SD_SWITCH_STATUS_VERSION_0 0U
#define SD_SWITCH_STATUS_VERSION_1 1U

/**
 * @brief Decoded switch status of CMD6, the fields of function group 1.
 *
 * The card groups its optional features in six function groups, and each
 * group has up to 16 functions. Group 1 is the access mode, where function 0
 * is default speed and function 1 is high speed. CMD6 sends this 512-bit
 * status as a data read, in check mode and in switch mode.
 */
typedef struct SDSwitchStatus {
    // Maximum current the card draws with the asked functions, in mA. Zero
    // when one of the asked functions is wrong.
    uint16_t MaximumCurrentMa;
    // Functions of group 1 the card supports, one bit per function (bit 1
    // is high speed, or SDR25 at 1.8 V). Bit 0, default speed, is always set.
    uint16_t Group1Support;
    // Function of group 1 that the card would select (check mode) or has
    // selected (switch mode). SD_SWITCH_FUNCTION_ERROR when it cannot.
    uint8_t  Group1Selection;
    // Data structure version, SD_SWITCH_STATUS_VERSION_*.
    uint8_t  StructureVersion;
} SDSwitchStatus_t;

/**
 * @brief Decode a CID register from an R2 response.
 *
 * @param response Normalized R2 response, SDResult_t.Response of CMD2.
 * @param cidOut Receives the decoded register.
 * @return OS_EOK on success. OS_EINVALPARAMS for a NULL pointer.
 */
__EXTERN oserr_t
SDCidDecode(
    _In_  const uint32_t response[4],
    _Out_ SDCid_t*       cidOut);

/**
 * @brief Decode a CSD register from an R2 response and compute the capacity.
 *
 * Version 2: sectors = (C_SIZE + 1) * 1024.
 * Version 1: bytes = (C_SIZE + 1) * 2^(C_SIZE_MULT + 2) * 2^READ_BL_LEN, and
 * sectors = bytes / 512.
 * Both use checked 64-bit arithmetic. The field widths keep the result far
 * below the 64-bit limit, so OS_EOVERFLOW only guards against a future change
 * of the fields. 32 bits would not be enough: the largest version 2 value
 * (C_SIZE 0x3FFFFF) is 2^32 sectors.
 *
 * @param response Normalized R2 response, SDResult_t.Response of CMD9.
 * @param csdOut Receives the decoded register. Unchanged on failure.
 * @return OS_EOK on success.
 *         OS_EINVALPARAMS for a NULL pointer.
 *         OS_ENOTSUPPORTED for a CSD_STRUCTURE other than version 1 or 2,
 *         which includes SDUC cards (version 3).
 *         OS_EPROTOCOL for inconsistent geometry: a version 1 READ_BL_LEN
 *         outside 9 to 11, or a version 2 READ_BL_LEN other than 9.
 *         OS_EOVERFLOW if the capacity does not fit in 64 bits.
 */
__EXTERN oserr_t
SDCsdDecode(
    _In_  const uint32_t response[4],
    _Out_ SDCsd_t*       csdOut);

/**
 * @brief Decode the TAAC read access time code of a CSD into nanoseconds.
 *
 * TAAC = factor * unit. Bits 2:0 select the unit, from 1 ns (0) to 10 ms (7),
 * each one ten times the one before. Bits 6:3 select the factor from the
 * table 1.0, 1.2, 1.3, 1.5, 2.0, 2.5, 3.0, 3.5, 4.0, 4.5, 5.0, 5.5, 6.0, 7.0,
 * 8.0 for the values 1 to 15. The value 0 is reserved (SD 5.3.2).
 *
 * @param readAccessTime The raw TAAC byte, SDCsd_t.ReadAccessTime.
 * @return The access time in nanoseconds, at most 80 ms. Zero for the
 *         reserved factor 0, which the caller must treat as unknown.
 */
__EXTERN uint32_t
SDCsdReadAccessNs(
    _In_ uint8_t readAccessTime);

/**
 * @brief Decode an SCR register from the 8 bytes that ACMD51 returned.
 *
 * @param data The SCR, most significant byte first (data[0] holds bits 63:56).
 * @param scrOut Receives the decoded register. Unchanged on failure.
 * @return OS_EOK on success.
 *         OS_EINVALPARAMS for a NULL pointer.
 *         OS_ENOTSUPPORTED for a SCR_STRUCTURE other than version 1.0.
 *         OS_EPROTOCOL when SD_BUS_WIDTHS lacks one data line, which every
 *         card must support.
 */
__EXTERN oserr_t
SDScrDecode(
    _In_  const uint8_t data[SD_SCR_SIZE],
    _Out_ SDScr_t*      scrOut);

/**
 * @brief Decode the SD status from the 64 bytes that ACMD13 returned.
 *
 * @param data The SD status, most significant byte first (data[0] holds bits
 *             511:504).
 * @param statusOut Receives the decoded fields. Unchanged on failure.
 * @return OS_EOK on success.
 *         OS_EINVALPARAMS for a NULL pointer.
 *         OS_EPROTOCOL for a reserved DAT_BUS_WIDTH value.
 */
__EXTERN oserr_t
SDSsrDecode(
    _In_  const uint8_t data[SD_SSR_SIZE],
    _Out_ SDSsr_t*      statusOut);

/**
 * @brief Decode the switch status from the 64 bytes that CMD6 returned.
 *
 * @param data The switch status, most significant byte first (data[0] holds
 *             bits 511:504).
 * @param statusOut Receives the decoded fields. Unchanged on failure.
 * @return OS_EOK on success.
 *         OS_EINVALPARAMS for a NULL pointer.
 *         OS_ENOTSUPPORTED for a data structure version other than 0 or 1.
 *         OS_EPROTOCOL when group 1 does not list default speed, which every
 *         card supports.
 */
__EXTERN oserr_t
SDSwitchStatusDecode(
    _In_  const uint8_t     data[SD_SWITCH_STATUS_SIZE],
    _Out_ SDSwitchStatus_t* statusOut);

#endif //!__SD_REGISTERS_H__

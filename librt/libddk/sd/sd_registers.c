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
 * Decoding of the CID, CSD and SCR registers and of the SD status and switch
 * status. See sd_registers.h.
 *
 * Field positions below are the lowest bit number of each field, and widths
 * are given where a field is not 8 bits wide. Both come from the register
 * tables of the SD Physical Layer Simplified Specification: CID in 5.2, CSD
 * version 1 in 5.3.2, CSD version 2 in 5.3.3, SCR in 5.6, the SD status in
 * 4.10.2 (table 4-44) and the switch status in 4.3.10.4 (table 4-13).
 */

#include "csd_layout.h"
#include <ddk/sd/sd_registers.h>

// CID fields, as the lowest bit number of each field. MID, PRV and the MDT
// year are 8 bits wide, PSN 32 bits and the MDT month 4 bits.
#define __CID_MID_START       120U
#define __CID_OID_START       104U
#define __CID_PNM_START       64U
#define __CID_PRV_START       56U
#define __CID_PSN_START       24U
#define __CID_MDT_YEAR_START  12U
#define __CID_MDT_MONTH_START 8U
// Characters in OID and PNM.
#define __CID_OID_LENGTH      2U
#define __CID_PNM_LENGTH      5U
// MDT counts years from 2000.
#define __CID_YEAR_BASE       2000U

// The CSD fields that version 1 and 2 share, and the version 1 size fields,
// are in csd_layout.h, because the MMC CSD has them at the same bits.

// TAAC (SD 5.3.2): bits 2:0 select the time unit, bits 6:3 the factor. The
// factors are stored ten times larger, so 12 means 1.2. Factor 0 is reserved.
#define __TAAC_UNIT_MASK    0x7U
#define __TAAC_FACTOR_SHIFT 3U
#define __TAAC_FACTOR_MASK  0xFU
static const uint32_t g_taacFactorTenths[16] = {
    0, 10, 12, 13, 15, 20, 25, 30, 35, 40, 45, 50, 55, 60, 70, 80
};
// Time unit of each unit code in nanoseconds: 1 ns, 10 ns, ... 10 ms.
static const uint32_t g_taacUnitNs[8] = {
    1U, 10U, 100U, 1000U, 10000U, 100000U, 1000000U, 10000000U
};

// CSD version 2 size field and its unit: one C_SIZE step is 512 KiB, which
// is 1024 sectors.
#define __CSD2_C_SIZE_START      48U
#define __CSD2_C_SIZE_WIDTH      22U
#define __CSD2_READ_BL_LEN       9U
#define __CSD2_SECTORS_PER_UNIT  1024U

// SCR fields, as the lowest bit number of each field in the 64-bit register.
#define __SCR_STRUCTURE_START   60U
#define __SCR_SD_SPEC_START     56U
#define __SCR_DATA_ERASE_BIT    55U
#define __SCR_SECURITY_START    52U
#define __SCR_BUS_WIDTHS_START  48U
#define __SCR_SD_SPEC3_BIT      47U
#define __SCR_SD_SPEC4_BIT      42U
#define __SCR_SD_SPECX_START    38U
#define __SCR_CMD_SUPPORT_START 32U

// SD status fields, as the lowest bit number in the 512-bit block.
#define __SD_SSR_BUS_WIDTH_START    510U
#define __SD_SSR_BUS_WIDTH_WIDTH    2U
#define __SD_SSR_SECURED_MODE_BIT   509U
#define __SD_SSR_CARD_TYPE_START    480U
#define __SD_SSR_CARD_TYPE_WIDTH    16U

// Switch status fields, as the lowest bit number in the 512-bit block.
#define __SWITCH_MAXIMUM_CURRENT_START 496U
#define __SWITCH_GROUP1_SUPPORT_START  400U
#define __SWITCH_GROUP1_SELECTED_START 376U
#define __SWITCH_GROUP1_SELECTED_WIDTH 4U
#define __SWITCH_VERSION_START         368U

// Size in bits of the SD status and of the switch status, which have the
// same size.
#define __STATUS_BLOCK_BITS (SD_SSR_SIZE * 8U)

_Static_assert(SD_SSR_SIZE == SD_SWITCH_STATUS_SIZE,
               "__StatusBits reads both status blocks with one size");

static uint32_t
__ScrBits(
    _In_ uint64_t     scr,
    _In_ unsigned int start,
    _In_ unsigned int width)
{
    return (uint32_t)((scr >> start) & ((1ULL << width) - 1ULL));
}

// Reads a field of a 512-bit status block, sent most significant byte
// first. start is the lowest bit number of the field, as in the tables, and
// width is at most 16.
static uint32_t
__StatusBits(
    _In_ const uint8_t data[SD_SSR_SIZE],
    _In_ unsigned int  start,
    _In_ unsigned int  width)
{
    uint32_t     value = 0;
    unsigned int i;

    // Bit b sits in byte (511 - b) / 8, at position b % 8 of that byte.
    // Collect the bits from the highest down.
    for (i = 0; i < width; i++) {
        unsigned int bit = start + width - 1U - i;
        unsigned int byte = (__STATUS_BLOCK_BITS - 1U - bit) / 8U;

        value = (value << 1) | ((data[byte] >> (bit % 8U)) & 1U);
    }
    return value;
}

// Copies count characters of 8 bits each, stored from the highest bit
// downwards, and ends the text with a zero.
static void
__ReadText(
    _In_  const uint32_t response[4],
    _In_  unsigned int   lowestBit,
    _In_  unsigned int   count,
    _Out_ char*          text)
{
    unsigned int i;

    for (i = 0; i < count; i++) {
        unsigned int start = lowestBit + (count - 1U - i) * 8U;
        text[i] = (char)SDResponseBits(response, start, 8U);
    }
    text[count] = '\0';
}

oserr_t
SDCidDecode(
    _In_  const uint32_t response[4],
    _Out_ SDCid_t*       cidOut)
{
    if (response == NULL || cidOut == NULL) {
        return OS_EINVALPARAMS;
    }

    cidOut->ManufacturerId = (uint8_t)SDResponseBits(response, __CID_MID_START, 8U);
    __ReadText(response, __CID_OID_START, __CID_OID_LENGTH, cidOut->OemId);
    __ReadText(response, __CID_PNM_START, __CID_PNM_LENGTH, cidOut->ProductName);
    cidOut->ProductRevision = (uint8_t)SDResponseBits(response, __CID_PRV_START, 8U);
    cidOut->SerialNumber = SDResponseBits(response, __CID_PSN_START, 32U);
    cidOut->ManufactureYear = (uint16_t)(__CID_YEAR_BASE +
        SDResponseBits(response, __CID_MDT_YEAR_START, 8U));
    cidOut->ManufactureMonth = (uint8_t)SDResponseBits(response, __CID_MDT_MONTH_START, 4U);
    return OS_EOK;
}

// Version 1 capacity, the byte addressed formula of csd_layout.h. A block
// length outside 512 to 2048 bytes is a corrupt register here, so it fails
// with OS_EPROTOCOL.
static oserr_t
__CsdVersion1Sectors(
    _InOut_ SDCsd_t* csd)
{
    if (!SDCsdReadBlockLengthValid(csd->ReadBlockLengthLog2)) {
        return OS_EPROTOCOL;
    }
    return SDCsdByteAddressedSectors(
        csd->DeviceSize,
        csd->DeviceSizeMultiplier,
        csd->ReadBlockLengthLog2,
        &csd->SectorCount
    );
}

// Version 2 capacity: (C_SIZE + 1) units of 512 KiB, 1024 sectors each.
static oserr_t
__CsdVersion2Sectors(
    _InOut_ SDCsd_t* csd)
{
    if (csd->ReadBlockLengthLog2 != __CSD2_READ_BL_LEN) {
        return OS_EPROTOCOL;
    }
    return SDCsdMultiplyChecked(
        (uint64_t)csd->DeviceSize + 1U,
        __CSD2_SECTORS_PER_UNIT,
        &csd->SectorCount
    );
}

oserr_t
SDCsdDecode(
    _In_  const uint32_t response[4],
    _Out_ SDCsd_t*       csdOut)
{
    SDCsd_t csd = { 0 };
    oserr_t oserr;

    if (response == NULL || csdOut == NULL) {
        return OS_EINVALPARAMS;
    }

    csd.Structure = (uint8_t)SDResponseBits(response, SD_CSD_STRUCTURE_START, SD_CSD_STRUCTURE_WIDTH);
    csd.ReadAccessTime = (uint8_t)SDResponseBits(response, SD_CSD_TAAC_START, 8U);
    csd.ReadAccessClocks = (uint8_t)SDResponseBits(response, SD_CSD_NSAC_START, 8U);
    csd.WriteSpeedFactor = (uint8_t)SDResponseBits(response, SD_CSD_R2W_FACTOR_START, SD_CSD_R2W_FACTOR_WIDTH);
    csd.TransferSpeed = (uint8_t)SDResponseBits(response, SD_CSD_TRAN_SPEED_START, 8U);
    csd.CommandClasses = (uint16_t)SDResponseBits(response, SD_CSD_CCC_START, SD_CSD_CCC_WIDTH);
    csd.ReadBlockLengthLog2 = (uint8_t)SDResponseBits(response, SD_CSD_READ_BL_LEN_START, SD_CSD_READ_BL_LEN_WIDTH);
    csd.PermanentWriteProtect = SDCsdBit(response, SD_CSD_PERM_WP_BIT) != 0;
    csd.TemporaryWriteProtect = SDCsdBit(response, SD_CSD_TMP_WP_BIT) != 0;

    // The size fields sit in different places in the two versions, so read
    // them only once the version is known.
    if (csd.Structure == SD_CSD_VERSION_1) {
        csd.DeviceSize = SDResponseBits(response, SD_CSD_C_SIZE_START, SD_CSD_C_SIZE_WIDTH);
        csd.DeviceSizeMultiplier = (uint8_t)SDResponseBits(
            response,
            SD_CSD_C_SIZE_MULT_START,
            SD_CSD_C_SIZE_MULT_WIDTH
        );
        oserr = __CsdVersion1Sectors(&csd);
    } else if (csd.Structure == SD_CSD_VERSION_2) {
        csd.DeviceSize = SDResponseBits(response, __CSD2_C_SIZE_START, __CSD2_C_SIZE_WIDTH);
        oserr = __CsdVersion2Sectors(&csd);
    } else {
        // Version 3 belongs to SDUC cards, and value 3 is reserved.
        oserr = OS_ENOTSUPPORTED;
    }
    if (oserr != OS_EOK) {
        return oserr;
    }

    *csdOut = csd;
    return OS_EOK;
}

uint32_t
SDCsdReadAccessNs(
    _In_ uint8_t readAccessTime)
{
    uint32_t factorTenths = g_taacFactorTenths[(readAccessTime >> __TAAC_FACTOR_SHIFT) & __TAAC_FACTOR_MASK];
    uint32_t unitNs = g_taacUnitNs[readAccessTime & __TAAC_UNIT_MASK];

    // The largest result is 80 * 10 ms / 10 = 80 ms, which fits in 32 bits.
    // Multiply before dividing, so 1.2 ns stays 1 ns instead of 0.
    return (uint32_t)(((uint64_t)factorTenths * unitNs) / 10U);
}

oserr_t
SDScrDecode(
    _In_  const uint8_t data[SD_SCR_SIZE],
    _Out_ SDScr_t*      scrOut)
{
    SDScr_t      scr;
    uint64_t     value = 0;
    unsigned int i;

    if (data == NULL || scrOut == NULL) {
        return OS_EINVALPARAMS;
    }

    // The card sends the most significant byte first.
    for (i = 0; i < SD_SCR_SIZE; i++) {
        value = (value << 8) | data[i];
    }

    scr.Structure = (uint8_t)__ScrBits(value, __SCR_STRUCTURE_START, 4U);
    if (scr.Structure != SD_SCR_VERSION_1) {
        return OS_ENOTSUPPORTED;
    }
    scr.SpecVersion = (uint8_t)__ScrBits(value, __SCR_SD_SPEC_START, 4U);
    scr.DataAfterErase = __ScrBits(value, __SCR_DATA_ERASE_BIT, 1U) != 0;
    scr.Security = (uint8_t)__ScrBits(value, __SCR_SECURITY_START, 3U);
    scr.BusWidths = (uint8_t)__ScrBits(value, __SCR_BUS_WIDTHS_START, 4U);
    scr.SpecVersion3 = __ScrBits(value, __SCR_SD_SPEC3_BIT, 1U) != 0;
    scr.SpecVersion4 = __ScrBits(value, __SCR_SD_SPEC4_BIT, 1U) != 0;
    scr.SpecVersionX = (uint8_t)__ScrBits(value, __SCR_SD_SPECX_START, 4U);
    scr.CommandSupport = (uint8_t)__ScrBits(value, __SCR_CMD_SUPPORT_START, 4U);

    // Every SD card supports one data line. A register without it is corrupt.
    if ((scr.BusWidths & SD_SCR_BUS_WIDTH_1) == 0) {
        return OS_EPROTOCOL;
    }

    *scrOut = scr;
    return OS_EOK;
}

oserr_t
SDSsrDecode(
    _In_  const uint8_t data[SD_SSR_SIZE],
    _Out_ SDSsr_t*      statusOut)
{
    SDSsr_t status;

    if (data == NULL || statusOut == NULL) {
        return OS_EINVALPARAMS;
    }

    status.BusWidth = (uint8_t)__StatusBits(data, __SD_SSR_BUS_WIDTH_START, __SD_SSR_BUS_WIDTH_WIDTH);
    status.SecuredMode = __StatusBits(data, __SD_SSR_SECURED_MODE_BIT, 1U) != 0;
    status.CardType = (uint16_t)__StatusBits(data, __SD_SSR_CARD_TYPE_START, __SD_SSR_CARD_TYPE_WIDTH);

    // Only one line and four lines are defined. Anything else is a corrupt
    // block.
    if (status.BusWidth != SD_SSR_BUS_WIDTH_1 && status.BusWidth != SD_SSR_BUS_WIDTH_4) {
        return OS_EPROTOCOL;
    }

    *statusOut = status;
    return OS_EOK;
}

oserr_t
SDSwitchStatusDecode(
    _In_  const uint8_t     data[SD_SWITCH_STATUS_SIZE],
    _Out_ SDSwitchStatus_t* statusOut)
{
    SDSwitchStatus_t status;

    if (data == NULL || statusOut == NULL) {
        return OS_EINVALPARAMS;
    }

    status.StructureVersion = (uint8_t)__StatusBits(data, __SWITCH_VERSION_START, 8U);
    if (status.StructureVersion != SD_SWITCH_STATUS_VERSION_0 &&
        status.StructureVersion != SD_SWITCH_STATUS_VERSION_1) {
        return OS_ENOTSUPPORTED;
    }
    status.MaximumCurrentMa = (uint16_t)__StatusBits(data, __SWITCH_MAXIMUM_CURRENT_START, 16U);
    status.Group1Support = (uint16_t)__StatusBits(data, __SWITCH_GROUP1_SUPPORT_START, 16U);
    status.Group1Selection = (uint8_t)__StatusBits(
        data,
        __SWITCH_GROUP1_SELECTED_START,
        __SWITCH_GROUP1_SELECTED_WIDTH
    );

    // Every card supports default speed. A block without it is corrupt.
    if ((status.Group1Support & (1U << SD_SWITCH_ACCESS_DEFAULT)) == 0) {
        return OS_EPROTOCOL;
    }

    *statusOut = status;
    return OS_EOK;
}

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
 * Decoding of the MMC CID, CSD and EXT_CSD. See mmc_registers.h.
 *
 * Field positions of CID and CSD are the lowest bit number of each field,
 * and widths are given where a field is not 8 bits wide. EXT_CSD positions
 * are byte indices. All of them come from the register tables of JEDEC
 * JESD84-B51 (CID in 7.2, CSD in 7.3, EXT_CSD in 7.4) and were checked
 * against mmc_decode_cid, mmc_decode_csd and mmc_decode_ext_csd in Linux
 * drivers/mmc/core/mmc.c (v6.18) and the EXT_CSD_* indices in
 * include/linux/mmc/mmc.h.
 */

#include "csd_layout.h"
#include <ddk/sd/mmc_registers.h>

// CID fields. MID, OID and PRV are 8 bits wide, CBX 2 bits, PSN 32 bits
// and the MDT month and year 4 bits each. PNM is six characters from bit 103
// down to bit 56.
#define __CID_MID_START       120U
#define __CID_CBX_START       112U
#define __CID_CBX_WIDTH       2U
#define __CID_OID_START       104U
#define __CID_PNM_START       56U
#define __CID_PNM_LENGTH      6U
#define __CID_PRV_START       48U
#define __CID_PSN_START       16U
#define __CID_MDT_MONTH_START 12U
#define __CID_MDT_YEAR_START  8U
#define __CID_MDT_WIDTH       4U
// MDT counts years from 1997. From EXT_CSD revision 5 on, the years before
// 2010 are moved on by 16, so the field covers 2013 to 2025 there.
#define __CID_YEAR_BASE       1997U
#define __CID_YEAR_MOVED_FROM 2010U
#define __CID_YEAR_MOVE       16U

// CSD fields of MMC only. The fields that the SD CSD has at the same bits
// are in csd_layout.h.
#define __CSD_SPEC_VERS_START   122U
#define __CSD_SPEC_VERS_WIDTH   4U

// EXT_CSD byte indices of the fields the decoder reads, and of the other
// fields MMCExtCsdSameProperties compares.
#define __EXT_CSD_CACHE_CTRL            33U
#define __EXT_CSD_PARTITION_SUPPORT     160U
#define __EXT_CSD_PARTITION_CONFIG      179U
#define __EXT_CSD_ERASED_MEM_CONT       181U
#define __EXT_CSD_STROBE_SUPPORT        184U
#define __EXT_CSD_HS_TIMING             185U
#define __EXT_CSD_REV                   192U
#define __EXT_CSD_STRUCTURE             194U
#define __EXT_CSD_DEVICE_TYPE           196U
#define __EXT_CSD_PARTITION_SWITCH_TIME 199U
#define __EXT_CSD_PWR_CL_52_195         200U
#define __EXT_CSD_PWR_CL_26_195         201U
#define __EXT_CSD_PWR_CL_52_360         202U
#define __EXT_CSD_PWR_CL_26_360         203U
#define __EXT_CSD_SEC_COUNT             212U
#define __EXT_CSD_S_A_TIMEOUT           217U
#define __EXT_CSD_HC_WP_GRP_SIZE        221U
#define __EXT_CSD_ERASE_TIMEOUT_MULT    223U
#define __EXT_CSD_HC_ERASE_GRP_SIZE     224U
#define __EXT_CSD_SEC_TRIM_MULT         229U
#define __EXT_CSD_SEC_ERASE_MULT        230U
#define __EXT_CSD_SEC_FEATURE_SUPPORT   231U
#define __EXT_CSD_TRIM_MULT             232U
#define __EXT_CSD_PWR_CL_200_195        236U
#define __EXT_CSD_PWR_CL_200_360        237U
#define __EXT_CSD_PWR_CL_DDR_52_195     238U
#define __EXT_CSD_PWR_CL_DDR_52_360     239U
#define __EXT_CSD_GENERIC_CMD6_TIME     248U
#define __EXT_CSD_CACHE_SIZE            249U
#define __EXT_CSD_PWR_CL_DDR_200_360    253U
// GENERIC_CMD6_TIME and PARTITION_SWITCH_TIME count in units of 10 ms.
#define __EXT_CSD_TIME_UNIT_MS          10U

// EXT_CSD bytes that MMCExtCsdSameProperties compares: the read only fields
// of Linux's mmc_compare_ext_csds, by byte index.
static const uint16_t g_propertyBytes[] = {
    __EXT_CSD_PARTITION_SUPPORT,
    __EXT_CSD_ERASED_MEM_CONT,
    __EXT_CSD_REV,
    __EXT_CSD_STRUCTURE,
    // DEVICE_TYPE.
    __EXT_CSD_DEVICE_TYPE,
    __EXT_CSD_PWR_CL_52_195,
    __EXT_CSD_PWR_CL_26_195,
    __EXT_CSD_PWR_CL_52_360,
    __EXT_CSD_PWR_CL_26_360,
    // SEC_COUNT, four bytes from the lowest.
    __EXT_CSD_SEC_COUNT,
    __EXT_CSD_SEC_COUNT + 1U,
    __EXT_CSD_SEC_COUNT + 2U,
    __EXT_CSD_SEC_COUNT + 3U,
    __EXT_CSD_S_A_TIMEOUT,
    __EXT_CSD_HC_WP_GRP_SIZE,
    __EXT_CSD_ERASE_TIMEOUT_MULT,
    __EXT_CSD_HC_ERASE_GRP_SIZE,
    __EXT_CSD_SEC_TRIM_MULT,
    __EXT_CSD_SEC_ERASE_MULT,
    __EXT_CSD_SEC_FEATURE_SUPPORT,
    __EXT_CSD_TRIM_MULT,
    __EXT_CSD_PWR_CL_200_195,
    __EXT_CSD_PWR_CL_200_360,
    __EXT_CSD_PWR_CL_DDR_52_195,
    __EXT_CSD_PWR_CL_DDR_52_360,
    __EXT_CSD_PWR_CL_DDR_200_360,
};

// Reads a field of four bytes, stored with its lowest byte first.
static uint32_t
__ExtCsdWord(
    _In_ const uint8_t data[MMC_EXT_CSD_SIZE],
    _In_ unsigned int  index)
{
    return (uint32_t)data[index] | ((uint32_t)data[index + 1U] << 8) |
           ((uint32_t)data[index + 2U] << 16) | ((uint32_t)data[index + 3U] << 24);
}

oserr_t
MMCCidDecode(
    _In_  const uint32_t response[4],
    _Out_ MMCCid_t*      cidOut)
{
    unsigned int i;

    if (response == NULL || cidOut == NULL) {
        return OS_EINVALPARAMS;
    }

    cidOut->ManufacturerId = (uint8_t)SDResponseBits(response, __CID_MID_START, 8U);
    cidOut->Cbx = (uint8_t)SDResponseBits(response, __CID_CBX_START, __CID_CBX_WIDTH);
    cidOut->OemId = (uint8_t)SDResponseBits(response, __CID_OID_START, 8U);
    // The first character sits in the highest bits.
    for (i = 0; i < __CID_PNM_LENGTH; i++) {
        unsigned int start = __CID_PNM_START + (__CID_PNM_LENGTH - 1U - i) * 8U;
        cidOut->ProductName[i] = (char)SDResponseBits(response, start, 8U);
    }
    cidOut->ProductName[__CID_PNM_LENGTH] = '\0';
    cidOut->ProductRevision = (uint8_t)SDResponseBits(response, __CID_PRV_START, 8U);
    cidOut->SerialNumber = SDResponseBits(response, __CID_PSN_START, 32U);
    cidOut->ManufactureMonth = (uint8_t)SDResponseBits(response, __CID_MDT_MONTH_START, __CID_MDT_WIDTH);
    cidOut->ManufactureYear = (uint16_t)(__CID_YEAR_BASE +
        SDResponseBits(response, __CID_MDT_YEAR_START, __CID_MDT_WIDTH));
    return OS_EOK;
}

void
MMCCidYearForRevision(
    _InOut_ MMCCid_t* cid,
    _In_    uint8_t   revision)
{
    if (cid == NULL) {
        return;
    }
    if (revision >= MMC_EXT_CSD_REVISION_YEAR_2013 && cid->ManufactureYear < __CID_YEAR_MOVED_FROM) {
        cid->ManufactureYear += __CID_YEAR_MOVE;
    }
}

// Capacity of a byte addressed device, the formula of csd_layout.h. Only a
// byte addressed device takes its capacity from the CSD. A sector addressed
// device gives it in the EXT_CSD. So a block length outside 512 to 2048
// bytes is no decoding error here, and the capacity is left at zero. MMC
// setup rejects a byte addressed device without capacity.
static oserr_t
__CsdSectors(
    _InOut_ MMCCsd_t* csd)
{
    csd->SectorCount = 0;
    if (!SDCsdReadBlockLengthValid(csd->ReadBlockLengthLog2)) {
        return OS_EOK;
    }
    return SDCsdByteAddressedSectors(
        csd->DeviceSize,
        csd->DeviceSizeMultiplier,
        csd->ReadBlockLengthLog2,
        &csd->SectorCount
    );
}

oserr_t
MMCCsdDecode(
    _In_  const uint32_t response[4],
    _Out_ MMCCsd_t*      csdOut)
{
    MMCCsd_t csd = { 0 };
    oserr_t  oserr;

    if (response == NULL || csdOut == NULL) {
        return OS_EINVALPARAMS;
    }

    csd.Structure = (uint8_t)SDResponseBits(response, SD_CSD_STRUCTURE_START, SD_CSD_STRUCTURE_WIDTH);
    if (csd.Structure == MMC_CSD_STRUCTURE_1_0) {
        return OS_ENOTSUPPORTED;
    }
    csd.SpecVersion = (uint8_t)SDResponseBits(response, __CSD_SPEC_VERS_START, __CSD_SPEC_VERS_WIDTH);
    csd.ReadAccessTime = (uint8_t)SDResponseBits(response, SD_CSD_TAAC_START, 8U);
    csd.ReadAccessClocks = (uint8_t)SDResponseBits(response, SD_CSD_NSAC_START, 8U);
    csd.TransferSpeed = (uint8_t)SDResponseBits(response, SD_CSD_TRAN_SPEED_START, 8U);
    csd.CommandClasses = (uint16_t)SDResponseBits(response, SD_CSD_CCC_START, SD_CSD_CCC_WIDTH);
    csd.ReadBlockLengthLog2 = (uint8_t)SDResponseBits(response, SD_CSD_READ_BL_LEN_START, SD_CSD_READ_BL_LEN_WIDTH);
    csd.DeviceSize = SDResponseBits(response, SD_CSD_C_SIZE_START, SD_CSD_C_SIZE_WIDTH);
    csd.DeviceSizeMultiplier = (uint8_t)SDResponseBits(response, SD_CSD_C_SIZE_MULT_START, SD_CSD_C_SIZE_MULT_WIDTH);
    csd.WriteSpeedFactor = (uint8_t)SDResponseBits(response, SD_CSD_R2W_FACTOR_START, SD_CSD_R2W_FACTOR_WIDTH);
    csd.PermanentWriteProtect = SDCsdBit(response, SD_CSD_PERM_WP_BIT) != 0;
    csd.TemporaryWriteProtect = SDCsdBit(response, SD_CSD_TMP_WP_BIT) != 0;

    oserr = __CsdSectors(&csd);
    if (oserr != OS_EOK) {
        return oserr;
    }
    *csdOut = csd;
    return OS_EOK;
}

oserr_t
MMCExtCsdDecode(
    _In_  const uint8_t data[MMC_EXT_CSD_SIZE],
    _Out_ MMCExtCsd_t*  extCsdOut)
{
    MMCExtCsd_t extCsd = { 0 };

    if (data == NULL || extCsdOut == NULL) {
        return OS_EINVALPARAMS;
    }

    extCsd.Structure = data[__EXT_CSD_STRUCTURE];
    if (extCsd.Structure > MMC_EXT_CSD_STRUCTURE_MAXIMUM) {
        return OS_ENOTSUPPORTED;
    }
    extCsd.Revision = data[__EXT_CSD_REV];
    extCsd.DeviceType = data[__EXT_CSD_DEVICE_TYPE];
    extCsd.PartitionConfig = data[__EXT_CSD_PARTITION_CONFIG];
    extCsd.CacheControl = data[__EXT_CSD_CACHE_CTRL];
    extCsd.HsTiming = data[__EXT_CSD_HS_TIMING];

    // Each field is read only from the revision that defines it. Before
    // that, the bytes are reserved and may hold anything.
    if (extCsd.Revision >= MMC_EXT_CSD_REVISION_SEC_COUNT) {
        extCsd.SectorCount = __ExtCsdWord(data, __EXT_CSD_SEC_COUNT);
    }
    if (extCsd.Revision >= MMC_EXT_CSD_REVISION_PARTITION_TIME) {
        extCsd.PartitionSwitchTimeMs = (uint32_t)data[__EXT_CSD_PARTITION_SWITCH_TIME] * __EXT_CSD_TIME_UNIT_MS;
    }
    if (extCsd.Revision >= MMC_EXT_CSD_REVISION_GENERIC_TIME) {
        extCsd.GenericSwitchTimeMs = (uint32_t)data[__EXT_CSD_GENERIC_CMD6_TIME] * __EXT_CSD_TIME_UNIT_MS;
        extCsd.CacheSizeKiB = __ExtCsdWord(data, __EXT_CSD_CACHE_SIZE);
    }
    if (extCsd.Revision >= MMC_EXT_CSD_REVISION_STROBE) {
        extCsd.StrobeSupport = data[__EXT_CSD_STROBE_SUPPORT];
    }

    *extCsdOut = extCsd;
    return OS_EOK;
}

bool
MMCExtCsdSameProperties(
    _In_ const uint8_t first[MMC_EXT_CSD_SIZE],
    _In_ const uint8_t second[MMC_EXT_CSD_SIZE])
{
    size_t i;

    if (first == NULL || second == NULL) {
        return false;
    }
    for (i = 0; i < sizeof(g_propertyBytes) / sizeof(g_propertyBytes[0]); i++) {
        if (first[g_propertyBytes[i]] != second[g_propertyBytes[i]]) {
            return false;
        }
    }
    return true;
}

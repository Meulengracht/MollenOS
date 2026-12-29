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
 * CSD layout that the SD decoder (sd_registers.c) and the MMC decoder
 * (mmc_registers.c) share. Internal to the card layer.
 *
 * The CSD of an MMC device and version 1 of the SD CSD put the fields below
 * at the same bits, and both give the capacity of a byte addressed card with
 * the same formula. The positions are the lowest bit number of each field,
 * and widths are given where a field is not 8 bits wide. They come from the
 * SD Physical Layer Simplified Specification (5.3.2) and JEDEC JESD84-B51
 * (7.3). Version 2 of the SD CSD has the first group of fields at the same
 * bits too, and a size field of its own.
 */

#ifndef __SD_CSD_LAYOUT_H__
#define __SD_CSD_LAYOUT_H__

#include <ddk/sd/host.h>

// CSD fields at the same bits in the SD CSD and the MMC CSD.
#define SD_CSD_STRUCTURE_START   126U
#define SD_CSD_STRUCTURE_WIDTH   2U
#define SD_CSD_TAAC_START        112U
#define SD_CSD_NSAC_START        104U
#define SD_CSD_TRAN_SPEED_START  96U
#define SD_CSD_CCC_START         84U
#define SD_CSD_CCC_WIDTH         12U
#define SD_CSD_READ_BL_LEN_START 80U
#define SD_CSD_READ_BL_LEN_WIDTH 4U
#define SD_CSD_R2W_FACTOR_START  26U
#define SD_CSD_R2W_FACTOR_WIDTH  3U
#define SD_CSD_PERM_WP_BIT       13U
#define SD_CSD_TMP_WP_BIT        12U

// Size fields of a byte addressed card: SD CSD version 1 and the MMC CSD.
#define SD_CSD_C_SIZE_START      62U
#define SD_CSD_C_SIZE_WIDTH      12U
#define SD_CSD_C_SIZE_MULT_START 47U
#define SD_CSD_C_SIZE_MULT_WIDTH 3U
// Read block lengths (log2 of the bytes) a byte addressed card may report:
// 512, 1024 and 2048 bytes. On SD the values from 12 up are reserved. A
// length below one sector would leave a capacity that is not a whole number
// of sectors, so the card could not be addressed in whole sectors.
#define SD_CSD_READ_BL_LEN_MINIMUM 9U
#define SD_CSD_READ_BL_LEN_MAXIMUM 11U

// log2 of the sector size.
#define SD_CSD_SECTOR_SIZE_LOG2 9U

/**
 * @brief Read one bit of a normalized 128-bit R2 response.
 *
 * @param response Normalized response from SDResult_t.Response.
 * @param bit Bit number, 0 to 127, as in the register tables.
 * @return 1 when the bit is set, 0 otherwise.
 */
static inline uint32_t
SDCsdBit(
    _In_ const uint32_t response[4],
    _In_ unsigned int   bit)
{
    return SDResponseBits(response, bit, 1U);
}

/**
 * @brief Multiply two values and report OS_EOVERFLOW instead of wrapping
 * around.
 *
 * @param left First factor.
 * @param right Second factor.
 * @param resultOut Receives the product. Unchanged on failure.
 * @return OS_EOK, or OS_EOVERFLOW when the product does not fit in 64 bits.
 */
static inline oserr_t
SDCsdMultiplyChecked(
    _In_  uint64_t  left,
    _In_  uint64_t  right,
    _Out_ uint64_t* resultOut)
{
    if (left != 0 && right > UINT64_MAX / left) {
        return OS_EOVERFLOW;
    }
    *resultOut = left * right;
    return OS_EOK;
}

/**
 * @brief Whether READ_BL_LEN is a block length a byte addressed card may
 * report (SD_CSD_READ_BL_LEN_MINIMUM to SD_CSD_READ_BL_LEN_MAXIMUM). Each
 * decoder decides what a length outside that range means.
 */
static inline bool
SDCsdReadBlockLengthValid(
    _In_ uint8_t readBlockLengthLog2)
{
    return readBlockLengthLog2 >= SD_CSD_READ_BL_LEN_MINIMUM &&
           readBlockLengthLog2 <= SD_CSD_READ_BL_LEN_MAXIMUM;
}

/**
 * @brief Capacity of a byte addressed card in 512-byte sectors: (C_SIZE + 1)
 * blocks times 2^(C_SIZE_MULT + 2), each block 2^READ_BL_LEN bytes.
 *
 * @param deviceSize C_SIZE.
 * @param deviceSizeMultiplier C_SIZE_MULT.
 * @param readBlockLengthLog2 READ_BL_LEN. Must pass SDCsdReadBlockLengthValid,
 *                            so the byte count is a whole number of sectors.
 * @param sectorsOut Receives the sector count. Unchanged on failure.
 * @return OS_EOK, or OS_EOVERFLOW when the size does not fit in 64 bits.
 */
static inline oserr_t
SDCsdByteAddressedSectors(
    _In_  uint32_t  deviceSize,
    _In_  uint8_t   deviceSizeMultiplier,
    _In_  uint8_t   readBlockLengthLog2,
    _Out_ uint64_t* sectorsOut)
{
    uint64_t blocks;
    uint64_t bytes;
    oserr_t  oserr;

    oserr = SDCsdMultiplyChecked(
        (uint64_t)deviceSize + 1U,
        1ULL << (deviceSizeMultiplier + 2U),
        &blocks
    );
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = SDCsdMultiplyChecked(blocks, 1ULL << readBlockLengthLog2, &bytes);
    if (oserr != OS_EOK) {
        return oserr;
    }
    *sectorsOut = bytes >> SD_CSD_SECTOR_SIZE_LOG2;
    return OS_EOK;
}

#endif //!__SD_CSD_LAYOUT_H__

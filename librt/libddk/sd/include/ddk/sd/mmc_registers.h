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
 * Decoding of the MMC and eMMC registers CID, CSD and EXT_CSD (JEDEC
 * JESD84-B51, sections 7.2, 7.3 and 7.4).
 *
 * CID and CSD are 128-bit registers that arrive in an R2 response, like
 * their SD namesakes, but several fields sit elsewhere or mean something
 * else. The host delivers them normalized (see SDResult_t.Response), and
 * fields are read with SDResponseBits using the bit numbers of the standard.
 * The EXT_CSD is a block of 512 bytes that CMD8 sends as a data read. Byte n
 * of the block is EXT_CSD byte n, and a field of several bytes is stored
 * with its lowest byte first.
 *
 * The functions only decode memory. They make no I/O and do not log, so the
 * caller decides how to report a rejected register.
 */

#ifndef __MMC_REGISTERS_H__
#define __MMC_REGISTERS_H__

#include <os/osdefs.h>
#include "mmc_commands.h"

/**
 * @brief Decoded MMC card identification register (CID), the layout of
 * system specification version 2 and later.
 *
 * ProductName holds the raw bytes from the device with a terminating zero
 * added. Devices may put any byte there, so a caller that prints or stores
 * it must replace characters it cannot use.
 */
typedef struct MMCCid {
    // MID: manufacturer ID, assigned by JEDEC.
    uint8_t  ManufacturerId;
    // CBX: 0 for a removable device, 1 for a BGA (soldered) device, 2 for
    // POP. Version 4.41 and later only. Older devices report zero.
    uint8_t  Cbx;
    // OID: OEM or application ID.
    uint8_t  OemId;
    // PNM: six ASCII characters naming the product.
    char     ProductName[7];
    // PRV: product revision as two BCD digits, major in bits 7:4, minor in 3:0.
    uint8_t  ProductRevision;
    // PSN: 32-bit serial number.
    uint32_t SerialNumber;
    // MDT: month (1 to 12 on a valid device) and year of manufacture. The
    // year field counts from 1997. Devices with EXT_CSD revision 5 or later
    // count from 2013 for the values that would give a year before 2010,
    // which MMCCidYearForRevision applies.
    uint8_t  ManufactureMonth;
    uint16_t ManufactureYear;
} MMCCid_t;

// CSD_STRUCTURE value 0 (CSD version 1.0) is rejected, as Linux does.
// Version 1.1, 1.2 and "version in EXT_CSD" (3) are accepted.
#define MMC_CSD_STRUCTURE_1_0 0U

// SPEC_VERS of a device that follows system specification 4.0 or later.
// Only such a device has an EXT_CSD, CMD6 SWITCH and more than one data
// line, so setup rejects smaller values.
#define MMC_CSD_SPEC_VERSION_4 4U

/**
 * @brief Decoded MMC card specific data register (CSD).
 *
 * TAAC, NSAC, READ_BL_LEN, C_SIZE, C_SIZE_MULT and R2W_FACTOR sit in the same
 * bits as in an SD CSD version 1, and TAAC uses the same code, so
 * SDCsdReadAccessNs decodes it.
 */
typedef struct MMCCsd {
    // CSD_STRUCTURE: 1 or 2 (CSD version 1.1 or 1.2), or 3 when the version
    // is in EXT_CSD_STRUCTURE.
    uint8_t  Structure;
    // SPEC_VERS: system specification version, MMC_CSD_SPEC_VERSION_4 for
    // 4.0 and later.
    uint8_t  SpecVersion;
    // TAAC: raw read access time code, see SDCsdReadAccessNs.
    uint8_t  ReadAccessTime;
    // NSAC: the part of the read access time that depends on the clock, in
    // units of 100 clock cycles.
    uint8_t  ReadAccessClocks;
    // TRAN_SPEED: raw maximum transfer rate code. 0x32 means 26 MHz.
    uint8_t  TransferSpeed;
    // CCC: bit mask of the command classes the device supports.
    uint16_t CommandClasses;
    // READ_BL_LEN: log2 of the read block length in bytes.
    uint8_t  ReadBlockLengthLog2;
    // C_SIZE (12 bits) and C_SIZE_MULT (3 bits). A sector addressed device
    // sets C_SIZE to 0xFFF and reports its size in EXT_CSD SEC_COUNT.
    uint32_t DeviceSize;
    uint8_t  DeviceSizeMultiplier;
    // R2W_FACTOR: log2 of how much longer a write takes than a read, 0 to 5.
    uint8_t  WriteSpeedFactor;
    // PERM_WRITE_PROTECT: the device is write protected for good.
    bool     PermanentWriteProtect;
    // TMP_WRITE_PROTECT: the device is write protected until the bit is cleared.
    bool     TemporaryWriteProtect;
    // Capacity in 512-byte sectors from C_SIZE, C_SIZE_MULT and READ_BL_LEN.
    // Only valid for a byte addressed device. Zero when READ_BL_LEN is
    // outside 9 to 11, which no byte addressed device may report.
    uint64_t SectorCount;
} MMCCsd_t;

// Highest EXT_CSD_STRUCTURE value the decoder accepts. 0, 1 and 2 are
// versions 1.0 to 1.2. Larger values are reserved, and Linux rejects them.
#define MMC_EXT_CSD_STRUCTURE_MAXIMUM 2U

// EXT_CSD_REV from which SEC_COUNT holds the capacity (version 4.2).
#define MMC_EXT_CSD_REVISION_SEC_COUNT 2U
// EXT_CSD_REV from which PARTITION_SWITCH_TIME is defined (version 4.3).
#define MMC_EXT_CSD_REVISION_PARTITION_TIME 3U
// EXT_CSD_REV from which the manufacture year counts from 2013 (version
// 4.41, revision 5).
#define MMC_EXT_CSD_REVISION_YEAR_2013 5U
// EXT_CSD_REV from which GENERIC_CMD6_TIME and CACHE_SIZE are defined
// (version 4.5).
#define MMC_EXT_CSD_REVISION_GENERIC_TIME 6U
// EXT_CSD_REV from which STROBE_SUPPORT is defined (version 5.1).
#define MMC_EXT_CSD_REVISION_STROBE 8U

// Bits of MMCExtCsd_t.DeviceType (DEVICE_TYPE) that setup uses. The other bits
// list DDR and the 1.2 V variants of HS200 and HS400, which are out of scope.
// High speed at up to 26 MHz.
#define MMC_DEVICE_TYPE_HS_26        0x1U
// High speed at up to 52 MHz.
#define MMC_DEVICE_TYPE_HS_52        0x2U
// HS200 at up to 200 MHz with the bus lines at 1.8 V. The 1.2 V variant (bit
// 5) is not defined here, because no host of this driver signals at 1.2 V.
#define MMC_DEVICE_TYPE_HS200_1_8V   0x10U
// HS400 at up to 200 MHz on both clock edges with the bus lines at 1.8 V
// (EXT_CSD revision 7 and later). Enhanced strobe also needs STROBE_SUPPORT.
// The 1.2 V variant (bit 7) is left out for the same reason as above.
#define MMC_DEVICE_TYPE_HS400_1_8V   0x40U

/**
 * @brief Decoded EXT_CSD, the fields setup uses.
 */
typedef struct MMCExtCsd {
    // EXT_CSD_REV [192]: revision of the field layout. 0 is version 4.0, 5
    // is 4.41, 6 is 4.5, 7 is 5.0 and 8 is 5.1.
    uint8_t  Revision;
    // CSD_STRUCTURE [194]: structure version, at most
    // MMC_EXT_CSD_STRUCTURE_MAXIMUM.
    uint8_t  Structure;
    // DEVICE_TYPE [196]: MMC_DEVICE_TYPE_* bits for the timings the device
    // supports.
    uint8_t  DeviceType;
    // PARTITION_CONFIG [179]: MMC_PARTITION_ACCESS_MASK holds the partition
    // that data commands reach.
    uint8_t  PartitionConfig;
    // CACHE_CTRL [33]: MMC_CACHE_CTRL_ON when the write cache is on.
    uint8_t  CacheControl;
    // HS_TIMING [185]: the timing the device uses.
    uint8_t  HsTiming;
    // STROBE_SUPPORT [184]: nonzero when the device supports HS400 with
    // enhanced strobe. Zero before revision 8, where the byte is reserved.
    uint8_t  StrobeSupport;
    // SEC_COUNT [215:212]: capacity in 512-byte sectors. Zero before
    // revision 2, where the field is not defined.
    uint32_t SectorCount;
    // CACHE_SIZE [252:249]: size of the write cache in KiB. Zero before
    // revision 6.
    uint32_t CacheSizeKiB;
    // GENERIC_CMD6_TIME [248], in milliseconds: the longest a CMD6 may keep
    // the device busy when no other time is given. Zero before revision 6
    // or when the device leaves the field at zero.
    uint32_t GenericSwitchTimeMs;
    // PARTITION_SWITCH_TIME [199], in milliseconds: the longest a CMD6 of
    // PARTITION_CONFIG may keep the device busy. Zero before revision 3 or
    // when the device leaves the field at zero.
    uint32_t PartitionSwitchTimeMs;
} MMCExtCsd_t;

/**
 * @brief Decode an MMC CID register from an R2 response.
 *
 * Uses the layout of system specification 2.0 and later, the only one a
 * device with an EXT_CSD can have. The year counts from 1997, see
 * MMCCidYearForRevision.
 *
 * @param response Normalized R2 response, SDResult_t.Response of CMD2.
 * @param cidOut Receives the decoded register.
 * @return OS_EOK on success. OS_EINVALPARAMS for a NULL pointer.
 */
__EXTERN oserr_t
MMCCidDecode(
    _In_  const uint32_t response[4],
    _Out_ MMCCid_t*      cidOut);

/**
 * @brief Correct the manufacture year of a CID once the EXT_CSD revision is
 * known.
 *
 * The 4-bit year field counts from 1997. From EXT_CSD revision 5 on, the
 * values that would give 1997 to 2009 mean 2013 to 2025 instead (JESD84-B51
 * 7.2.7, the same rule Linux applies).
 *
 * @param cid CID to correct. Changed in place.
 * @param revision EXT_CSD_REV of the device.
 */
__EXTERN void
MMCCidYearForRevision(
    _InOut_ MMCCid_t* cid,
    _In_    uint8_t   revision);

/**
 * @brief Decode an MMC CSD register from an R2 response.
 *
 * The capacity of a byte addressed device is
 * (C_SIZE + 1) * 2^(C_SIZE_MULT + 2) * 2^READ_BL_LEN bytes, computed with
 * checked 64-bit arithmetic and stored as sectors. It is left at zero when
 * READ_BL_LEN is outside 9 to 11.
 *
 * @param response Normalized R2 response, SDResult_t.Response of CMD9.
 * @param csdOut Receives the decoded register. Unchanged on failure.
 * @return OS_EOK on success.
 *         OS_EINVALPARAMS for a NULL pointer.
 *         OS_ENOTSUPPORTED for CSD_STRUCTURE 0 (version 1.0).
 *         OS_EOVERFLOW if the capacity does not fit in 64 bits.
 */
__EXTERN oserr_t
MMCCsdDecode(
    _In_  const uint32_t response[4],
    _Out_ MMCCsd_t*      csdOut);

/**
 * @brief Decode the EXT_CSD from the 512 bytes that CMD8 returned.
 *
 * Every EXT_CSD_REV is accepted. The standard keeps the layout forward
 * compatible as long as the structure version stays the same (JESD84-B50
 * B.8), and Linux accepts every revision for that reason. Fields that a
 * revision does not define are left at zero.
 *
 * @param data The EXT_CSD, byte 0 first.
 * @param extCsdOut Receives the decoded fields. Unchanged on failure.
 * @return OS_EOK on success.
 *         OS_EINVALPARAMS for a NULL pointer.
 *         OS_ENOTSUPPORTED for a CSD_STRUCTURE [194] above
 *         MMC_EXT_CSD_STRUCTURE_MAXIMUM.
 */
__EXTERN oserr_t
MMCExtCsdDecode(
    _In_  const uint8_t data[MMC_EXT_CSD_SIZE],
    _Out_ MMCExtCsd_t*  extCsdOut);

/**
 * @brief Whether two copies of the EXT_CSD hold the same read only fields.
 *
 * Setup reads the EXT_CSD on one data line and again after the switch to
 * more lines. A line that is not wired, or wired badly, corrupts the second
 * copy. Only fields that cannot change between the two reads are compared,
 * the same list Linux compares in mmc_compare_ext_csds: PARTITION_SUPPORT,
 * ERASED_MEM_CONT, EXT_CSD_REV, CSD_STRUCTURE, DEVICE_TYPE, S_A_TIMEOUT,
 * HC_WP_GRP_SIZE, ERASE_TIMEOUT_MULT, HC_ERASE_GRP_SIZE, SEC_TRIM_MULT,
 * SEC_ERASE_MULT, SEC_FEATURE_SUPPORT, TRIM_MULT, the four SEC_COUNT bytes and
 * the nine power class bytes. Fields such as BUS_WIDTH (write only) and
 * BKOPS_STATUS can differ and are left out.
 *
 * @param first The copy read on one data line.
 * @param second The copy read after the switch.
 * @return True when every compared byte is equal.
 */
__EXTERN bool
MMCExtCsdSameProperties(
    _In_ const uint8_t first[MMC_EXT_CSD_SIZE],
    _In_ const uint8_t second[MMC_EXT_CSD_SIZE]);

#endif //!__MMC_REGISTERS_H__

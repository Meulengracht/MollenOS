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
 * Decoder for the device tree description of an SD slot, following Linux's
 * mmc-controller binding. The input is the firmware description of the host's
 * own node, which the driver reads with DeviceFirmwareNodeRead
 * (ddk/devices/firmware-node.h). The output is a slot configuration that only this
 * module uses. Nothing here touches hardware.
 *
 * Properties read: "bus-width", "max-frequency", "non-removable",
 * "broken-cd", "cd-gpios", "cd-inverted", "wp-gpios", "wp-inverted",
 * "disable-wp", "no-1-8-v", the timing properties below, "vmmc-supply" and
 * "vqmmc-supply". An enabled child node with a "reg" property marks an SDIO
 * host. Other properties are left to their own users, such as "reg" and
 * "reg-names", whose entries depend on the host controller binding.
 *
 * Rejected as contradictions: "non-removable" with "cd-gpios" or
 * "broken-cd", "broken-cd" with "cd-gpios", and "disable-wp" with "wp-gpios".
 */

#ifndef __SD_FIRMWARE_H__
#define __SD_FIRMWARE_H__

#include <ddk/devices/firmware-node.h>
#include <os/osdefs.h>

enum SDFirmwareRole {
    // A slot for a memory card or a soldered eMMC device. The firmware
    // description cannot tell the two apart, so the driver probes.
    SDFirmwareRoleMemory = 1,

    // A host with a described SDIO function below it, such as a Wi-Fi chip.
    // A storage driver must leave this host alone and must not power it.
    SDFirmwareRoleSdio
};

enum SDFirmwareCardDetect {
    // Firmware describes nothing. The host's own card detect logic applies.
    SDFirmwareCardDetectHost = 1,

    // "broken-cd": no detect signal works. Find the card by probing.
    SDFirmwareCardDetectPolling,

    // "cd-gpios": a GPIO line reports the card. See CardDetectLine.
    SDFirmwareCardDetectGpio
};

enum SDFirmwareWriteProtect {
    // Firmware describes nothing. The host's own write protect signal applies.
    SDFirmwareWriteProtectHost = 1,

    // "disable-wp": the slot has no write protect switch. Never protected.
    SDFirmwareWriteProtectNone,

    // "wp-gpios": a GPIO line reports the switch. See WriteProtectLine.
    SDFirmwareWriteProtectGpio
};

// Signaling voltages the board allows. The host and card must allow them too.
#define SD_FIRMWARE_SIGNAL_3V3 0x1U
#define SD_FIRMWARE_SIGNAL_1V8 0x2U

// Timing hints from firmware, one bit per property. The decoder stores them
// in SDFirmwareConfiguration_t.Timings. Three bits are read, by the SDHCI
// board hooks of a device tree host (../sdhci/platform.c). They allow MMC
// HS200 for SD_FIRMWARE_TIMING_MMC_HS200_1V8, and MMC HS400 with enhanced
// strobe when both SD_FIRMWARE_TIMING_MMC_HS400_1V8 and
// SD_FIRMWARE_TIMING_MMC_HS400_STROBE are set. No code reads the others. A
// driver that uses them must still check what the host and card support.
#define SD_FIRMWARE_TIMING_SD_HIGHSPEED     0x0001U // cap-sd-highspeed
#define SD_FIRMWARE_TIMING_MMC_HIGHSPEED    0x0002U // cap-mmc-highspeed
#define SD_FIRMWARE_TIMING_UHS_SDR12        0x0004U // sd-uhs-sdr12
#define SD_FIRMWARE_TIMING_UHS_SDR25        0x0008U // sd-uhs-sdr25
#define SD_FIRMWARE_TIMING_UHS_SDR50        0x0010U // sd-uhs-sdr50
#define SD_FIRMWARE_TIMING_UHS_SDR104       0x0020U // sd-uhs-sdr104
#define SD_FIRMWARE_TIMING_UHS_DDR50        0x0040U // sd-uhs-ddr50
#define SD_FIRMWARE_TIMING_MMC_DDR_3V3      0x0080U // mmc-ddr-3_3v
#define SD_FIRMWARE_TIMING_MMC_DDR_1V8      0x0100U // mmc-ddr-1_8v
#define SD_FIRMWARE_TIMING_MMC_DDR_1V2      0x0200U // mmc-ddr-1_2v
#define SD_FIRMWARE_TIMING_MMC_HS200_1V8    0x0400U // mmc-hs200-1_8v
#define SD_FIRMWARE_TIMING_MMC_HS200_1V2    0x0800U // mmc-hs200-1_2v
#define SD_FIRMWARE_TIMING_MMC_HS400_1V8    0x1000U // mmc-hs400-1_8v
#define SD_FIRMWARE_TIMING_MMC_HS400_1V2    0x2000U // mmc-hs400-1_2v
#define SD_FIRMWARE_TIMING_MMC_HS400_STROBE 0x4000U // mmc-hs400-enhanced-strobe
#define SD_FIRMWARE_TIMING_KNOWN            0x7FFFU // every bit defined above

// Supplies the node names. Use the names "vmmc" and "vqmmc" with ddk/devices/supply.h.
#define SD_FIRMWARE_SUPPLY_VMMC  0x1U // card power, "vmmc-supply"
#define SD_FIRMWARE_SUPPLY_VQMMC 0x2U // I/O signaling voltage, "vqmmc-supply"

/**
 * @brief A GPIO line that reports card presence or write protection.
 *
 * Controller is the firmware handle (phandle) of the GPIO controller and Line
 * the line number local to it. They are for log lines only. ActiveLow is 1
 * when the GPIO flags of the reference mark the line active low.
 */
typedef struct SDGpioLine {
    uint32_t Controller;
    uint32_t Line;
    uint32_t ActiveLow;
} SDGpioLine_t;

/**
 * @brief Firmware configuration of one SD slot.
 *
 * Role tells a memory slot from an SDIO host. BusWidth is the number of wired
 * data lines from "bus-width", 1, 4 or 8, or 0 when firmware gives none. The
 * host driver decides what a missing "bus-width" means. MaxFrequency is the
 * card clock limit in Hz from "max-frequency", or 0 when firmware gives none.
 *
 * Removable is 0 for "non-removable" slots, such as soldered eMMC, and 1
 * otherwise. CardDetect and WriteProtect are the policies above. The inverted
 * fields are 1 when "cd-inverted" or "wp-inverted" is present. For a GPIO
 * line, the card is present (or protected) when the line's logical level,
 * after ActiveLow, differs from the inverted field. Without a GPIO line, the
 * inverted fields apply to the host's own signal. The lines are valid only for
 * the GPIO policies, and are zero otherwise.
 *
 * Voltages holds SD_FIRMWARE_SIGNAL_* bits. 3.3 V is always set. 1.8 V is set
 * unless "no-1-8-v" rules it out. Timings holds SD_FIRMWARE_TIMING_* bits.
 * Supplies holds SD_FIRMWARE_SUPPLY_* bits for the supplies the node names.
 */
typedef struct SDFirmwareConfiguration {
    enum SDFirmwareRole         Role;
    uint32_t                    BusWidth;
    uint32_t                    MaxFrequency;
    uint32_t                    Removable;

    enum SDFirmwareCardDetect   CardDetect;
    uint32_t                    CardDetectInverted;
    SDGpioLine_t                CardDetectLine;
    
    enum SDFirmwareWriteProtect WriteProtect;
    uint32_t                    WriteProtectInverted;
    SDGpioLine_t                WriteProtectLine;
    
    uint32_t                    Voltages;
    uint32_t                    Timings;
    uint32_t                    Supplies;
} SDFirmwareConfiguration_t;

/**
 * @brief Decode and check the SD slot description of one node.
 *
 * GPIO lines: deviced accepts "cd-gpios" and "wp-gpios" only when every entry
 * names a GPIO controller with two cells (line, flags), so an entry here is
 * three cells: handle, line and flags. A slot has one detect line and one
 * write protect switch, so a second entry is refused.
 *
 * @param node Checked description of the host's node.
 * @param configuration Receives the configuration. Unchanged on failure.
 * @return OS_EOK on success.
 *         OS_ENOTSUPPORTED for a GPIO line with flags other than active low,
 *         which this configuration cannot carry.
 *         OS_EINVALPARAMS for a missing pointer, a malformed property, an
 *         unsupported bus width or a contradiction. Each failure is logged.
 */
__EXTERN oserr_t
SDFirmwareDecode(
    _In_  const DeviceFirmwareNode_t* node,
    _Out_ SDFirmwareConfiguration_t*  configuration);

#endif //!__SD_FIRMWARE_H__

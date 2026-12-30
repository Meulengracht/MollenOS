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
 * Decoder for the SD slot description. See firmware.h for the properties it
 * reads and the rules it enforces.
 *
 * Logging: every refused property is logged here with its name. The caller
 * adds the device ID when it reports the failure.
 */

#include <ddk/byteorder.h>
#include <os/syslog.h>
#include <string.h>

#include <ddk/sd/firmware.h>

// Size of one GPIO reference: the controller handle, the line and the flags,
// one 4-byte cell each, at these byte offsets.
#define __GPIO_ENTRY_SIZE        12U
#define __GPIO_CONTROLLER_OFFSET 0U
#define __GPIO_LINE_OFFSET       4U
#define __GPIO_FLAGS_OFFSET      8U

// Bit 0 of a GPIO reference's flags cell: the line is active low.
#define __GPIO_ACTIVE_LOW  0x1U

// Size of a supply property: one node handle (phandle) of 4 bytes.
#define __SUPPLY_SIZE      4U

// Boolean properties of the slot, read into one mask of these bits before
// their combinations are checked (__ReadSlotFlags).
#define __SLOT_NON_REMOVABLE 0x01U
#define __SLOT_BROKEN_CD     0x02U
#define __SLOT_CD_INVERTED   0x04U
#define __SLOT_WP_INVERTED   0x08U
#define __SLOT_DISABLE_WP    0x10U
#define __SLOT_NO_1_8_V      0x20U

/**
 * @brief One boolean property and the bit it sets in a mask.
 */
typedef struct __FlagProperty {
    const char* Property;
    uint32_t    Bit;
} __FlagProperty_t;

static const __FlagProperty_t g_slotFlags[] = {
    { "non-removable", __SLOT_NON_REMOVABLE },
    { "broken-cd",     __SLOT_BROKEN_CD },
    { "cd-inverted",   __SLOT_CD_INVERTED },
    { "wp-inverted",   __SLOT_WP_INVERTED },
    { "disable-wp",    __SLOT_DISABLE_WP },
    { "no-1-8-v",      __SLOT_NO_1_8_V }
};

static const __FlagProperty_t g_timingFlags[] = {
    { "cap-sd-highspeed",          SD_FIRMWARE_TIMING_SD_HIGHSPEED },
    { "cap-mmc-highspeed",         SD_FIRMWARE_TIMING_MMC_HIGHSPEED },
    { "sd-uhs-sdr12",              SD_FIRMWARE_TIMING_UHS_SDR12 },
    { "sd-uhs-sdr25",              SD_FIRMWARE_TIMING_UHS_SDR25 },
    { "sd-uhs-sdr50",              SD_FIRMWARE_TIMING_UHS_SDR50 },
    { "sd-uhs-sdr104",             SD_FIRMWARE_TIMING_UHS_SDR104 },
    { "sd-uhs-ddr50",              SD_FIRMWARE_TIMING_UHS_DDR50 },
    { "mmc-ddr-3_3v",              SD_FIRMWARE_TIMING_MMC_DDR_3V3 },
    { "mmc-ddr-1_8v",              SD_FIRMWARE_TIMING_MMC_DDR_1V8 },
    { "mmc-ddr-1_2v",              SD_FIRMWARE_TIMING_MMC_DDR_1V2 },
    { "mmc-hs200-1_8v",            SD_FIRMWARE_TIMING_MMC_HS200_1V8 },
    { "mmc-hs200-1_2v",            SD_FIRMWARE_TIMING_MMC_HS200_1V2 },
    { "mmc-hs400-1_8v",            SD_FIRMWARE_TIMING_MMC_HS400_1V8 },
    { "mmc-hs400-1_2v",            SD_FIRMWARE_TIMING_MMC_HS400_1V2 },
    { "mmc-hs400-enhanced-strobe", SD_FIRMWARE_TIMING_MMC_HS400_STROBE }
};

static const __FlagProperty_t g_supplies[] = {
    { "vmmc-supply",  SD_FIRMWARE_SUPPLY_VMMC },
    { "vqmmc-supply", SD_FIRMWARE_SUPPLY_VQMMC }
};

// Reads boolean properties, in table order, into a mask of their bits.
static oserr_t
__ReadFlags(
    _In_  const DeviceFirmwareNode_t* node,
    _In_  const __FlagProperty_t*     properties,
    _In_  size_t                      count,
    _Out_ uint32_t*                   mask)
{
    bool     present;
    size_t   i;
    oserr_t  oserr;

    *mask = 0;
    for (i = 0; i < count; i++) {
        // A boolean property is present or absent. One that carries a value
        // is not what the firmware describes, so treat it as malformed.
        oserr = DeviceFirmwareNodeFlag(node, properties[i].Property, &present);
        if (oserr != OS_EOK) {
            ERROR("SD firmware: property %s carries a value, expected none (%u)", properties[i].Property, oserr);
            return OS_EINVALPARAMS;
        }
        if (present) {
            *mask |= properties[i].Bit;
        }
    }
    return OS_EOK;
}

// Reads one GPIO reference. present is 0 when the node has no such property.
static oserr_t
__ReadGpioLine(
    _In_  const DeviceFirmwareNode_t* node,
    _In_  const char*                 property,
    _Out_ uint32_t*                   present,
    _Out_ SDGpioLine_t*               line)
{
    const uint8_t* bytes;
    uint32_t       length;
    uint32_t       flags;

    *present = 0;
    bytes = DeviceFirmwareNodeProperty(node, property, &length);
    if (bytes == NULL) {
        return OS_EOK;
    }

    // deviced accepted the property only when every entry is three cells,
    // so anything that is not whole entries is malformed.
    if (length == 0 || length % __GPIO_ENTRY_SIZE != 0) {
        ERROR("SD firmware: property %s has length %u, expected whole %u-byte entries",
              property, length, __GPIO_ENTRY_SIZE);
        return OS_EINVALPARAMS;
    }

    // A slot has one detect line and one write protect switch.
    if (length != __GPIO_ENTRY_SIZE) {
        ERROR("SD firmware: property %s names %u lines, expected one", property, length / __GPIO_ENTRY_SIZE);
        return OS_EINVALPARAMS;
    }

    // Other flag bits ask for pull resistors or drive modes, which this
    // configuration cannot carry to the driver.
    flags = DDKReadBe32(bytes + __GPIO_FLAGS_OFFSET);
    if ((flags & ~__GPIO_ACTIVE_LOW) != 0) {
        ERROR("SD firmware: property %s has unsupported GPIO flags 0x%x", property, flags);
        return OS_ENOTSUPPORTED;
    }

    line->Controller = DDKReadBe32(bytes + __GPIO_CONTROLLER_OFFSET);
    line->Line = DDKReadBe32(bytes + __GPIO_LINE_OFFSET);
    line->ActiveLow = (flags & __GPIO_ACTIVE_LOW) ? 1 : 0;
    *present = 1;
    return OS_EOK;
}

// A described function below the host means an SDIO device is soldered to
// it. Only direct children can describe one, and they carry the function
// number in "reg".
static oserr_t
__ReadRole(
    _In_  const DeviceFirmwareNode_t* node,
    _Out_ enum SDFirmwareRole*         role)
{
    DeviceFirmwareNodeChild_t child;
    uint32_t                  i;
    oserr_t                   oserr;

    *role = SDFirmwareRoleMemory;
    for (i = 0; i < node->ChildCount; i++) {
        oserr = DeviceFirmwareNodeChild(node, i, &child);
        if (oserr != OS_EOK) {
            ERROR("SD firmware: child %u could not be read (%u)", i, oserr);
            return oserr;
        }

        if ((child.Flags & DEVICE_FIRMWARE_CHILD_ENABLED) && (child.Flags & DEVICE_FIRMWARE_CHILD_HAS_REG)) {
            *role = SDFirmwareRoleSdio;
            break;
        }
    }
    return OS_EOK;
}

static oserr_t
__ReadBusWidth(
    _In_  const DeviceFirmwareNode_t* node,
    _Out_ uint32_t*                   busWidth)
{
    oserr_t oserr;

    oserr = DeviceFirmwareNodeU32(node, "bus-width", busWidth);
    if (oserr == OS_ENOENT) {
        // The host driver knows how many lines its controller wires when
        // firmware does not say, so the absence is reported as it is.
        *busWidth = 0;
        return OS_EOK;
    }

    if (oserr != OS_EOK) {
        ERROR("SD firmware: bus-width is malformed (%u)", oserr);
        return OS_EINVALPARAMS;
    }

    if (*busWidth != 1 && *busWidth != 4 && *busWidth != 8) {
        ERROR("SD firmware: bus-width %u is not 1, 4 or 8", *busWidth);
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

// Zero when firmware gives no "max-frequency". A zero value is malformed.
static oserr_t
__ReadMaxFrequency(
    _In_  const DeviceFirmwareNode_t* node,
    _Out_ uint32_t*                   maxFrequency)
{
    oserr_t oserr;

    oserr = DeviceFirmwareNodeU32(node, "max-frequency", maxFrequency);
    if (oserr == OS_ENOENT) {
        *maxFrequency = 0;
        return OS_EOK;
    }
    if (oserr != OS_EOK || *maxFrequency == 0) {
        ERROR("SD firmware: max-frequency is malformed or zero (%u)", oserr);
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

// deviced resolves the regulators. Only report the names here, after
// checking that each holds one node handle.
static oserr_t
__ReadSupplies(
    _In_  const DeviceFirmwareNode_t* node,
    _Out_ uint32_t*                   supplies)
{
    uint32_t length;
    size_t   i;

    *supplies = 0;
    for (i = 0; i < sizeof(g_supplies) / sizeof(g_supplies[0]); i++) {
        if (DeviceFirmwareNodeProperty(node, g_supplies[i].Property, &length) == NULL) {
            continue;
        }

        if (length != __SUPPLY_SIZE) {
            ERROR("SD firmware: property %s has length %u, expected %u",
                  g_supplies[i].Property, length, __SUPPLY_SIZE);
            return OS_EINVALPARAMS;
        }
        *supplies |= g_supplies[i].Bit;
    }
    return OS_EOK;
}

// Reads the slot's boolean properties and its two GPIO lines, checks their
// combinations, and fills in removability, the card detect and write protect
// policies and the signaling voltages. Every boolean is read first, then the
// lines, then the combinations are judged.
static oserr_t
__ReadSlot(
    _In_  const DeviceFirmwareNode_t* node,
    _Out_ SDFirmwareConfiguration_t*  result)
{
    uint32_t flags;
    uint32_t cdPresent;
    uint32_t wpPresent;
    oserr_t  oserr;

    oserr = __ReadFlags(node, g_slotFlags, sizeof(g_slotFlags) / sizeof(g_slotFlags[0]), &flags);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = __ReadGpioLine(node, "cd-gpios", &cdPresent, &result->CardDetectLine);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = __ReadGpioLine(node, "wp-gpios", &wpPresent, &result->WriteProtectLine);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // A soldered device has nothing to detect, and a slot cannot be both
    // without a working detect signal and wired to a detect line.
    if (((flags & __SLOT_NON_REMOVABLE) && (cdPresent || (flags & __SLOT_BROKEN_CD))) ||
        ((flags & __SLOT_BROKEN_CD) && cdPresent)) {
        ERROR("SD firmware: combines non-removable %u, broken-cd %u and cd-gpios %u",
              (flags & __SLOT_NON_REMOVABLE) ? 1U : 0U, (flags & __SLOT_BROKEN_CD) ? 1U : 0U, cdPresent);
        return OS_EINVALPARAMS;
    }

    if ((flags & __SLOT_DISABLE_WP) && wpPresent) {
        ERROR("SD firmware: combines disable-wp with wp-gpios");
        return OS_EINVALPARAMS;
    }

    result->Removable = (flags & __SLOT_NON_REMOVABLE) ? 0 : 1;
    result->CardDetectInverted = (flags & __SLOT_CD_INVERTED) ? 1 : 0;
    result->WriteProtectInverted = (flags & __SLOT_WP_INVERTED) ? 1 : 0;
    if (cdPresent) {
        result->CardDetect = SDFirmwareCardDetectGpio;
    } else if (flags & __SLOT_BROKEN_CD) {
        result->CardDetect = SDFirmwareCardDetectPolling;
    } else {
        result->CardDetect = SDFirmwareCardDetectHost;
    }

    if (wpPresent) {
        result->WriteProtect = SDFirmwareWriteProtectGpio;
    } else if (flags & __SLOT_DISABLE_WP) {
        result->WriteProtect = SDFirmwareWriteProtectNone;
    } else {
        result->WriteProtect = SDFirmwareWriteProtectHost;
    }

    // 3.3 V signaling is always set, because none of the properties read
    // here can rule it out. 1.8 V stays allowed unless the board rules it
    // out with "no-1-8-v".
    result->Voltages = SD_FIRMWARE_SIGNAL_3V3 | ((flags & __SLOT_NO_1_8_V) ? 0 : SD_FIRMWARE_SIGNAL_1V8);
    return OS_EOK;
}

// Decodes into a local copy, so configuration stays unchanged on failure.
// The order of the reads decides which error a node with several problems
// reports.
oserr_t
SDFirmwareDecode(
    _In_  const DeviceFirmwareNode_t* node,
    _Out_ SDFirmwareConfiguration_t*  configuration)
{
    SDFirmwareConfiguration_t result = { 0 };
    oserr_t                   oserr;

    if (node == NULL || node->Data == NULL || configuration == NULL) {
        ERROR("SD firmware: missing node or configuration");
        return OS_EINVALPARAMS;
    }

    oserr = __ReadRole(node, &result.Role);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = __ReadBusWidth(node, &result.BusWidth);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = __ReadMaxFrequency(node, &result.MaxFrequency);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = __ReadSlot(node, &result);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = __ReadFlags(node, g_timingFlags, sizeof(g_timingFlags) / sizeof(g_timingFlags[0]), &result.Timings);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = __ReadSupplies(node, &result.Supplies);
    if (oserr != OS_EOK) {
        return oserr;
    }

    *configuration = result;
    return OS_EOK;
}

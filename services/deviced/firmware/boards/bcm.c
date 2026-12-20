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
 * Broadcom's part of the PCI host description, for the BCM2711 of the
 * Raspberry Pi 4 and the BCM2712 of the Raspberry Pi 5. The PCI decoder in
 * firmware/bindings/pci.c reaches this file through g_fdtPciBoardHooks: the
 * match of the two host types, their link settings, and the MIP, which is the
 * BCM2712's MSI controller. FdtResolvePciDependencies reads the reset controls
 * and the clock of a host for the host drivers in bus/pci/hosts/broadcom.
 * firmware/bindings/platform.c and dependencies.c reach it through
 * g_fdtPlatformBoardHooks for two facts about the Raspberry Pi 4 trees: a
 * register range they give too short, and the clocks of the pm node.
 */

//#define __TRACE

#include <ddk/utils.h>
#include <string.h>

#include <firmware/boards/bcm.h>
#include <firmware/bindings/dependencies.h>
#include <firmware/bindings/platform.h>
#include <firmware/tree/tree.h>

// The compatible name of the Broadcom MIP, the block of the BCM2712 that
// turns the MSI writes of PCI devices into GIC interrupts.
#define __BCM_MIP_COMPATIBLE "brcm,bcm2712-mip"

// The classic GIC shared interrupt (SPI) range, IDs 32 through 1019. The MIP
// sends its messages to a GIC without extended SPIs, so its parent lines must
// stay in this range.
#define __BCM_MIP_GIC_SPI_FIRST 32U
#define __BCM_MIP_GIC_SPI_LAST  1019U

static int
__BcmIsMip(
    _In_ const struct FdtNode* node)
{
    return FdtCompatible(node, __BCM_MIP_COMPATIBLE);
}

// Reads the doorbell range, the GIC interrupt lines and the message offset
// of a MIP controller. The caller has checked the first register range and
// has filled in the controller's identity.
static oserr_t
__BcmMipController(
    _In_    const struct FdtTree*      tree,
    _In_    const struct FdtResources* controller,
    _InOut_ struct FdtPciMsi*          msi)
{
    struct FdtResources parent;
    uint64_t            doorbellBase = 0;
    uint64_t            doorbellLength = 0;
    uint32_t            parentHandle;
    uint32_t            rangeType;
    uint32_t            msiOffset = 0;
    oserr_t             status;

    status = FdtScalar(&controller->View, "brcm,msi-offset", &msiOffset);
    if (status != OS_EOK && status != OS_ENOENT) {
        ERROR("__BcmMipController malformed brcm,msi-offset: %u", status);
        return OS_EINVALPARAMS;
    }

    if (controller->RegLength != (controller->ParentAddressCells + controller->ParentSizeCells) * 8) {
        ERROR("__BcmMipController MIP requires two register ranges");
        return OS_EINVALPARAMS;
    }

    status = FdtRawRegister(controller, 1, &doorbellBase, &doorbellLength);
    if (status != OS_EOK) {
        ERROR("__BcmMipController doorbell register lookup failed: %u", status);
        return OS_EINVALPARAMS;
    }

    if (controller->MsiRangesLength != 20 || controller->PhysicalLength < 0xc0) {
        ERROR("__BcmMipController MIP register range or msi-ranges is truncated");
        return OS_EINVALPARAMS;
    }

    if (doorbellLength == 0 || doorbellLength - 1 > UINT64_MAX - doorbellBase) {
        ERROR("__BcmMipController doorbell range is empty or wraps");
        return OS_EINVALPARAMS;
    }

    parentHandle = FdtReadBe32(controller->MsiRanges);
    status = FdtFindResources(tree, parentHandle, &parent);
    if (status != OS_EOK) {
        ERROR("__BcmMipController parent %u lookup failed: %u", parentHandle, status);
        return status;
    }

    status = FdtGicInterrupt(&parent, controller->MsiRanges + 4, &msi->Interrupt);
    if (status != OS_EOK) {
        ERROR("__BcmMipController GIC interrupt decoding failed: %u", status);
        return status;
    }

    msi->InterruptCount = FdtReadBe32(controller->MsiRanges + 16);
    msi->Offset = msiOffset;

    // The Broadcom MIP block turns a device's MSI message value into an
    // interrupt for the Arm system. Firmware supplies the first interrupt
    // number and a message offset, so check that every possible message fits.
    rangeType = FdtReadBe32(controller->MsiRanges + 12);
    if (rangeType != 1) {
        ERROR("__BcmMipController unsupported msi-ranges type %u", rangeType);
        return OS_EINVALPARAMS;
    }

    if (msi->InterruptCount == 0 || msi->Offset >= 64) {
        ERROR("__BcmMipController invalid interrupt count %u or offset %u",
            msi->InterruptCount, msi->Offset);
        return OS_EINVALPARAMS;
    }

    if (msi->InterruptCount > 64 - msi->Offset) {
        ERROR("__BcmMipController interrupt range exceeds MIP capacity");
        return OS_EINVALPARAMS;
    }

    // The GIC binding also accepts extended SPIs (IDs from 4096), which the
    // BCM2712's GIC does not have. Refuse a parent line outside the classic
    // range before the subtraction below, which would wrap for such a line.
    if (msi->Interrupt.Line < (int)__BCM_MIP_GIC_SPI_FIRST ||
        msi->Interrupt.Line > (int)__BCM_MIP_GIC_SPI_LAST) {
        ERROR("__BcmMipController parent interrupt %i is not a classic GIC SPI",
            msi->Interrupt.Line);
        return OS_EINVALPARAMS;
    }

    if (msi->InterruptCount - 1 + msi->Offset >
        __BCM_MIP_GIC_SPI_LAST - (uint32_t)msi->Interrupt.Line) {
        ERROR("__BcmMipController interrupt range exceeds GIC SPI limit");
        return OS_EINVALPARAMS;
    }

    msi->DoorbellBase = doorbellBase;
    msi->DoorbellLength = doorbellLength;
    return OS_EOK;
}

// Checks the RESCAL calibration block reference and records its registers.
// Nothing is recorded on failure.
static oserr_t
__ResolveRescal(
    _In_    const struct FdtResources*  resource,
    _InOut_ struct FdtPciDependencies* result)
{
    // The calibration block has no reset number and needs at
    // least three 32-bit registers.
    if (resource->RegisterStatus != OS_EOK) {
        ERROR("__ResolveRescal rescal registers invalid: %u", resource->RegisterStatus);
        return OS_ENOTSUPPORTED;
    }

    if (!FdtCompatible(&resource->View, "brcm,bcm7216-pcie-sata-rescal")) {
        WARNING("__ResolveRescal unsupported rescal controller %u", resource->Phandle);
        return OS_ENOTSUPPORTED;
    }

    if (resource->ResetCells != 0 || resource->PhysicalLength < 12) {
        ERROR("__ResolveRescal rescal cells or register length invalid");
        return OS_ENOTSUPPORTED;
    }
    result->ResetBase = resource->PhysicalBase;
    result->ResetLength = resource->PhysicalLength;
    return OS_EOK;
}

// Checks the bridge reset reference and records its controller, registers
// and reset number. The reset number may be recorded before a later check fails.
static oserr_t
__ResolveBridgeReset(
    _In_    const struct FdtResources*  resource,
    _In_    const uint8_t*              arguments,
    _InOut_ struct FdtPciDependencies* result)
{
    // Bridge reset entries carry one reset number. Its registers
    // are arranged in complete groups of 0x18 bytes.
    if (resource->RegisterStatus != OS_EOK) {
        ERROR("__ResolveBridgeReset bridge reset registers invalid: %u",
            resource->RegisterStatus);
        return OS_ENOTSUPPORTED;
    }

    if (!FdtCompatible(&resource->View, "brcm,brcmstb-reset")) {
        WARNING("__ResolveBridgeReset unsupported bridge reset controller %u",
            resource->Phandle);
        return OS_ENOTSUPPORTED;
    }

    if (resource->ResetCells != 1 || resource->PhysicalLength < 0x18) {
        ERROR("__ResolveBridgeReset invalid bridge reset cells or register length");
        return OS_ENOTSUPPORTED;
    }

    if (resource->PhysicalLength % 0x18) {
        ERROR("__ResolveBridgeReset bridge reset banks are truncated");
        return OS_ENOTSUPPORTED;
    }

    result->BridgeResetId = FdtReadBe32(arguments);
    // Each group of 32 reset signals uses six 32-bit registers:
    // SET, CLEAR, STATUS, and three reserved locations. Counting
    // only SET/CLEAR would allow reset IDs beyond the mapped range.
    if (result->BridgeResetId / 32 >= resource->PhysicalLength / 0x18) {
        ERROR("__ResolveBridgeReset bridge reset ID %u is outside the register range",
            result->BridgeResetId);
        return OS_EINVALPARAMS;
    }

    result->BridgeResetController = resource->Phandle;
    result->BridgeResetBase = resource->PhysicalBase;
    result->BridgeResetLength = resource->PhysicalLength;
    return OS_EOK;
}

// Decodes the "resets" references of the host. Each must be the RESCAL
// block or the bridge reset, as "reset-names" says. A host without resets
// must not name any. A partly filled result is left on failure.
static oserr_t
__ResolveResets(
    _In_    const struct FdtPciHost*   host,
    _InOut_ struct FdtPciDependencies* result)
{
    struct FdtResources resource;
    const uint8_t*      arguments;
    uint32_t            offset = 0;
    uint32_t            index = 0;
    uint32_t            names;
    uint32_t            rescal;
    uint32_t            bridge;
    oserr_t             status;

    if (host->Resets != NULL) {
        // Reset references are stored as whole 32-bit values.
        if (host->ResetsLength == 0 || (host->ResetsLength & 3)) {
            ERROR("__ResolveResets invalid resets length %u", host->ResetsLength);
            return OS_EINVALPARAMS;
        }

        status = FdtNameIndex(host->ResetNames, host->ResetNamesLength, "rescal", &rescal, &names);
        if (status != OS_EOK && status != OS_ENOENT) {
            ERROR("__ResolveResets rescal name lookup failed: %u", status);
            return status;
        }

        status = FdtNameIndex(host->ResetNames, host->ResetNamesLength, "bridge", &bridge, &names);
        if (status != OS_EOK && status != OS_ENOENT) {
            ERROR("__ResolveResets bridge name lookup failed: %u", status);
            return status;
        }

        while (offset < host->ResetsLength) {
            // Follow each firmware reference to learn which registers and
            // reset number belong to that entry.
            status = FdtNextReference(
                host->Tree,
                host->Resets,
                host->ResetsLength,
                "#reset-cells",
                0,
                &offset,
                &resource,
                &arguments
            );
            if (status != OS_EOK) {
                ERROR("__ResolveResets reset reference %u failed: %u", index, status);
                return status;
            }

            if (index == rescal) {
                status = __ResolveRescal(&resource, result);
                if (status != OS_EOK) {
                    return status;
                }
            } else if (index == bridge) {
                status = __ResolveBridgeReset(&resource, arguments, result);
                if (status != OS_EOK) {
                    return status;
                }
            } else {
                WARNING("__ResolveResets unsupported reset reference %u", index);
                return OS_ENOTSUPPORTED;
            }

            index++;
        }
        if (index != names) {
            ERROR("__ResolveResets reset names (%u) do not match references (%u)", names, index);
            return OS_EINVALPARAMS;
        }
    } else if (host->ResetNamesLength) {
        // Names without matching reset references cannot be applied safely.
        ERROR("__ResolveResets reset names supplied without reset references");
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

// Decodes the one reference clock of the host, which must be a fixed clock
// named sw_pcie. The frequency is recorded only on success.
static oserr_t
__ResolveClock(
    _In_    const struct FdtPciHost*   host,
    _InOut_ struct FdtPciDependencies* result)
{
    struct FdtResources resource;
    uint32_t            clockFrequency = 0;
    int                 clockNameMatches;
    oserr_t             status;

    if (host->Clocks != NULL) {
        // This driver supports one clock input, identified by the name sw_pcie.
        if (host->ClocksLength != 4 || host->ClockNamesLength != 8) {
            WARNING("__ResolveClock requires one sw_pcie clock");
            return OS_ENOTSUPPORTED;
        }

        if (host->ClockNames == NULL) {
            WARNING("__ResolveClock clock name is missing");
            return OS_ENOTSUPPORTED;
        }

        clockNameMatches = memcmp(host->ClockNames, "sw_pcie", 8) == 0;
        if (!clockNameMatches) {
            WARNING("__ResolveClock clock is not named sw_pcie");
            return OS_ENOTSUPPORTED;
        }

        status = FdtFindResources(
            host->Tree,
            FdtReadBe32(host->Clocks),
            &resource
        );
        if (status != OS_EOK) {
            ERROR("__ResolveClock clock source lookup failed: %u", status);
            return status;
        }

        // The clock must have a fixed frequency and take no argument cells.
        status = FdtFixedClockRate(&resource.View, &clockFrequency);
        if (status != OS_EOK) {
            WARNING("__ResolveClock clock source is not a usable fixed clock: %u", status);
            return OS_ENOTSUPPORTED;
        }

        if (!resource.HasClockCells || resource.ClockCells != 0) {
            WARNING("__ResolveClock clock source must declare zero clock cells");
            return OS_ENOTSUPPORTED;
        }
        result->ClockFrequency = clockFrequency;
    }
    return OS_EOK;
}

oserr_t
FdtResolvePciDependencies(
    _In_  const struct FdtPciHost*   host,
    _Out_ struct FdtPciDependencies* dependencies)
{
    struct FdtPciDependencies result = { 0 };
    oserr_t                   status;

    TRACE("FdtResolvePciDependencies(host=%p)", host);

    // Collect the reset controls and clock needed by this host from firmware.
    // Build a temporary result so the caller never receives a partial answer.
    if (host == NULL || dependencies == NULL) {
        WARNING("FdtResolvePciDependencies missing host or output");
        return OS_EINVALPARAMS;
    }

    // Reset controls first, then the reference clock. Both only read firmware.
    status = __ResolveResets(host, &result);
    if (status != OS_EOK) {
        return status;
    }

    status = __ResolveClock(host, &result);
    if (status != OS_EOK) {
        return status;
    }
    *dependencies = result;
    return OS_EOK;
}

static int
__BcmHostType(
    _In_  const struct FdtNode* node,
    _Out_ enum FdtPciHostType*  type)
{
    // Match the firmware name to the chip-specific register layout.
    if (FdtCompatible(node, "brcm,bcm2712-pcie")) {
        *type = FdtPciHostBcm2712;
        return 1;
    }

    if (FdtCompatible(node, "brcm,bcm2711-pcie")) {
        *type = FdtPciHostBcm2711;
        return 1;
    }
    return 0;
}

// Reads the link settings of a BCM2711 or BCM2712 host: the standard link
// properties, then Broadcom's own. ClkreqMode points into the node's device
// tree, which must remain valid while that string is used.
static oserr_t
__BcmHostSettings(
    _In_    const struct FdtNode* node,
    _InOut_ struct FdtPciHost*    host)
{
    const uint8_t* value;
    uint32_t       length;
    int            modeIsValid;
    oserr_t        status;

    TRACE("__BcmHostSettings(node=%u)", host->NodeOffset);

    // Read optional link settings and reject values this driver cannot use.
    status = FdtPciReadLink(node, &host->Link);
    if (status != OS_EOK) {
        return status;
    }

    value = FdtProperty(node, "brcm,enable-ssc", &length);
    if (value && length) {
        ERROR("__BcmHostSettings brcm,enable-ssc must be a boolean property");
        return OS_EINVALPARAMS;
    }
    host->Link.EnableSsc = value != NULL;

    value = FdtProperty(node, "brcm,clkreq-mode", &length);
    if (value != NULL) {
        // Accept only the three policy names understood by this driver.
        modeIsValid = 0;
        if (length == 5) {
            modeIsValid = memcmp(value, "safe", 5) == 0;
        } else if (length == 8) {
            modeIsValid = memcmp(value, "default", 8) == 0;
        } else if (length == 7) {
            modeIsValid = memcmp(value, "no-l1ss", 7) == 0;
        }

        if (!modeIsValid) {
            ERROR("__BcmHostSettings unsupported brcm,clkreq-mode");
            return OS_EINVALPARAMS;
        }
        host->Link.ClkreqMode = (const char*)value;
    }

    value = FdtProperty(node, "brcm,scb-sizes", &length);
    // This driver accepts one 64-bit size, encoded as two 32-bit cells.
    if (value == NULL) {
        host->ScbSize = 0;
    } else if (length == 8) {
        host->ScbSize = FdtReadCells(value, 2);
    } else {
        WARNING("__BcmHostSettings malformed brcm,scb-sizes length %u", length);
        host->ScbSize = UINT64_MAX;
    }
    return OS_EOK;
}

// What Broadcom adds to the PCI decoder in firmware/bindings/pci.c: the
// BCM2711 and BCM2712 hosts, and the MIP as an MSI controller.
const struct FdtPciBoardHooks g_fdtPciBoardHooks = {
    .HostType = __BcmHostType,
    .HostSettings = __BcmHostSettings,
    .IsMsiController = __BcmIsMip,
    .MsiController = __BcmMipController
};

// The identity register of the BCM2711 V3D bus bridge sits at offset 0x20 of
// the "rpivid_asb" range of the pm node, and reads 0x62726467 ("brdg"). The
// Raspberry Pi 4 trees give that range 0x20 bytes, so the register lies just
// past its end, in the same 4 KiB page. The pm block of the brcm-soc module
// reads it before it powers the GPU on.
#define __BCM2711_BRIDGE_RANGE_LENGTH 0x24U

static uint64_t
__BcmMinimumRangeLength(
    _In_ const struct FdtNode* node,
    _In_ const char*           rangeName)
{
    if (FdtCompatible(node, "brcm,bcm2711-pm") && strcmp(rangeName, "rpivid_asb") == 0) {
        return __BCM2711_BRIDGE_RANGE_LENGTH;
    }
    return 0;
}

// The "clocks" of the BCM2711 pm node belong to its power domains (v3d,
// peri_image, h264, isp). The node itself needs none of them. Linux's
// drivers/pmdomain/bcm/bcm2835-power.c looks a clock up for each domain by
// the domain's name (devm_clk_get_optional in bcm2835_init_power_domain) and
// switches it around the bridge steps of that domain (bcm2835_asb_power_on,
// bcm2835_asb_power_off). The pm block of the brcm-soc module serves only the
// V3D domain, and the V3D node holds its clock (firmware clock 5) through its
// own plan. Vali has no driver for the cprman clocks 29, 23 and 22, so as its
// own dependencies the node would wait for owners that never come. The rule
// goes away when Vali has a cprman driver or the module serves the image
// domains.
static int
__BcmClocksAreDependencies(
    _In_ const struct FdtNode* node)
{
    return !FdtCompatible(node, "brcm,bcm2711-pm");
}

const struct FdtPlatformBoardHooks g_fdtPlatformBoardHooks = {
    .MinimumRangeLength = __BcmMinimumRangeLength,
    .ClocksAreDependencies = __BcmClocksAreDependencies
};

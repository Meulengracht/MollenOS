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
 */

//#define __TRACE

#include <ddk/utils.h>
#include <string.h>

#include <firmware/boards/bcm.h>
#include <firmware/tree/tree.h>

oserr_t
FdtResolvePciMsi(
    _In_  const struct FdtPciHost* host,
    _Out_ struct FdtPciMsi*        msi)
{
    struct FdtResources controller;
    struct FdtResources parent;
    struct FdtPciHost   source;
    enum FdtPciHostType type;
    uint64_t            doorbellBase = 0;
    uint64_t            doorbellLength = 0;
    uint32_t            controllerHandle;
    uint32_t            parentHandle;
    uint32_t            rangeType;
    uint32_t            msiOffset = 0;
    struct FdtPciMsi    result = { 0 };
    oserr_t             status;

    TRACE("FdtResolvePciMsi(host=%p)", host);

    // An MSI is a device memory write that triggers an interrupt. Resolve the
    // controller and interrupt route before updating the caller's output.
    if (host == NULL || msi == NULL) {
        WARNING("FdtResolvePciMsi missing host or output");
        return OS_EINVALPARAMS;
    }

    if (host->MsiParent == NULL) {
        TRACE("FdtResolvePciMsi no msi-parent");
        return OS_ENOENT;
    }

    if (host->MsiParentLength != 4) {
        ERROR("FdtResolvePciMsi msi-parent must contain one phandle");
        return OS_EINVALPARAMS;
    }

    // The four-byte value names the firmware entry that provides MSI routing.
    controllerHandle = FdtReadBe32(host->MsiParent);
    if (controllerHandle == 0) {
        ERROR("FdtResolvePciMsi msi-parent phandle is zero");
        return OS_EINVALPARAMS;
    }

    status = FdtFindResources(host->Tree, controllerHandle, &controller);
    if (status != OS_EOK) {
        ERROR("FdtResolvePciMsi controller %u lookup failed: %u", controllerHandle, status);
        return status;
    }

    // The controller must use a phandle alone, with no extra MSI argument cells.
    if (!controller.IsMsiController || controller.MsiCells != 0) {
        WARNING("FdtResolvePciMsi controller %u is not a zero-cell MSI controller", controllerHandle);
        return OS_ENOTSUPPORTED;
    }

    result.IsMip = FdtCompatible(&controller.View, "brcm,bcm2712-mip");
    if (!result.IsMip && !FdtPciHostType(&controller.View, &type)) {
        WARNING("FdtResolvePciMsi controller %u has an unsupported controller type", controllerHandle);
        return OS_ENOTSUPPORTED;
    }

    if (controller.RegisterStatus != OS_EOK) {
        ERROR("FdtResolvePciMsi controller %u has invalid registers: %u",
            controllerHandle, controller.RegisterStatus);
        return controller.RegisterStatus;
    }

    result.Controller = controller.Phandle;
    result.RegisterBase = controller.PhysicalBase;
    result.RegisterLength = controller.PhysicalLength;

    if (result.IsMip) {
        status = FdtScalar(&controller.View, "brcm,msi-offset", &msiOffset);
        if (status != OS_EOK && status != OS_ENOENT) {
            ERROR("FdtResolvePciMsi malformed brcm,msi-offset: %u", status);
            return OS_EINVALPARAMS;
        }

        if (controller.RegLength != (controller.ParentAddressCells + controller.ParentSizeCells) * 8) {
            ERROR("FdtResolvePciMsi MIP requires two register ranges");
            return OS_EINVALPARAMS;
        }

        status = FdtRawRegister(&controller, 1, &doorbellBase, &doorbellLength);
        if (status != OS_EOK) {
            ERROR("FdtResolvePciMsi doorbell register lookup failed: %u", status);
            return OS_EINVALPARAMS;
        }

        if (controller.MsiRangesLength != 20 || controller.PhysicalLength < 0xc0) {
            ERROR("FdtResolvePciMsi MIP register range or msi-ranges is truncated");
            return OS_EINVALPARAMS;
        }

        if (doorbellLength == 0 || doorbellLength - 1 > UINT64_MAX - doorbellBase) {
            ERROR("FdtResolvePciMsi doorbell range is empty or wraps");
            return OS_EINVALPARAMS;
        }

        parentHandle = FdtReadBe32(controller.MsiRanges);
        status = FdtFindResources(host->Tree, parentHandle, &parent);
        if (status != OS_EOK) {
            ERROR("FdtResolvePciMsi parent %u lookup failed: %u", parentHandle, status);
            return status;
        }

        status = FdtGicInterrupt(&parent, controller.MsiRanges + 4, &result.Interrupt);
        if (status != OS_EOK) {
            ERROR("FdtResolvePciMsi GIC interrupt decoding failed: %u", status);
            return status;
        }

        result.InterruptCount = FdtReadBe32(controller.MsiRanges + 16);
        result.Offset = msiOffset;

        // The Broadcom MIP block turns a device's MSI message value into an
        // interrupt for the Arm system. Firmware supplies the first interrupt
        // number and a message offset, so check that every possible message fits.
        rangeType = FdtReadBe32(controller.MsiRanges + 12);
        if (rangeType != 1) {
            ERROR("FdtResolvePciMsi unsupported msi-ranges type %u", rangeType);
            return OS_EINVALPARAMS;
        }

        if (result.InterruptCount == 0 || result.Offset >= 64) {
            ERROR("FdtResolvePciMsi invalid interrupt count %u or offset %u",
                result.InterruptCount, result.Offset);
            return OS_EINVALPARAMS;
        }

        if (result.InterruptCount > 64 - result.Offset) {
            ERROR("FdtResolvePciMsi interrupt range exceeds MIP capacity");
            return OS_EINVALPARAMS;
        }

        if (result.InterruptCount - 1 + result.Offset >
            1019U - (uint32_t)result.Interrupt.Line) {
            ERROR("FdtResolvePciMsi interrupt range exceeds GIC SPI limit");
            return OS_EINVALPARAMS;
        }

        result.DoorbellBase = doorbellBase;
        result.DoorbellLength = doorbellLength;
    } else {
        // This controller stores the shared "msi" interrupt route. Use a copy
        // of the PCI host description with the controller's interrupt fields.
        source = *host;
        source.InterruptParent = controller.InterruptParent;
        source.Interrupts = controller.Interrupts;
        source.InterruptsLength = controller.InterruptsLength;
        source.InterruptsExtended = controller.InterruptsExtended;
        source.InterruptsExtendedLength = controller.InterruptsExtendedLength;
        source.InterruptNames = controller.InterruptNames;
        source.InterruptNamesLength = controller.InterruptNamesLength;

        status = FdtResolvePciNamedInterrupt(&source, "msi", &result.Interrupt);
        if (status != OS_EOK) {
            WARNING("FdtResolvePciMsi named MSI interrupt lookup failed: %u", status);
            return status;
        }
    }

    *msi = result;
    return OS_EOK;
}

oserr_t
FdtResolvePciDependencies(
    _In_  const struct FdtPciHost*   host,
    _Out_ struct FdtPciDependencies* dependencies)
{
    struct FdtResources       resource;
    uint32_t                  clockFrequency = 0;
    struct FdtPciDependencies result = { 0 };
    const uint8_t*            arguments;
    uint32_t                  offset = 0;
    uint32_t                  index = 0;
    uint32_t                  names;
    uint32_t                  rescal;
    uint32_t                  bridge;
    int                       clockNameMatches;
    oserr_t                   status;

    TRACE("FdtResolvePciDependencies(host=%p)", host);

    // Collect the reset controls and clock needed by this host from firmware.
    // Build a temporary result so the caller never receives a partial answer.
    if (host == NULL || dependencies == NULL) {
        WARNING("FdtResolvePciDependencies missing host or output");
        return OS_EINVALPARAMS;
    }

    if (host->Resets != NULL) {
        // Reset references are stored as whole 32-bit values.
        if (host->ResetsLength == 0 || (host->ResetsLength & 3)) {
            ERROR("FdtResolvePciDependencies invalid resets length %u", host->ResetsLength);
            return OS_EINVALPARAMS;
        }

        status = FdtNameIndex(host->ResetNames, host->ResetNamesLength, "rescal", &rescal, &names);
        if (status != OS_EOK && status != OS_ENOENT) {
            ERROR("FdtResolvePciDependencies rescal name lookup failed: %u", status);
            return status;
        }

        status = FdtNameIndex(host->ResetNames, host->ResetNamesLength, "bridge", &bridge, &names);
        if (status != OS_EOK && status != OS_ENOENT) {
            ERROR("FdtResolvePciDependencies bridge name lookup failed: %u", status);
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
                ERROR("FdtResolvePciDependencies reset reference %u failed: %u", index, status);
                return status;
            }

            if (index == rescal) {
                // The calibration block has no reset number and needs at
                // least three 32-bit registers.
                if (resource.RegisterStatus != OS_EOK) {
                    ERROR("FdtResolvePciDependencies rescal registers invalid: %u", resource.RegisterStatus);
                    return OS_ENOTSUPPORTED;
                }

                if (!FdtCompatible(&resource.View, "brcm,bcm7216-pcie-sata-rescal")) {
                    WARNING("FdtResolvePciDependencies unsupported rescal controller %u", resource.Phandle);
                    return OS_ENOTSUPPORTED;
                }

                if (resource.ResetCells != 0 || resource.PhysicalLength < 12) {
                    ERROR("FdtResolvePciDependencies rescal cells or register length invalid");
                    return OS_ENOTSUPPORTED;
                }
                result.ResetBase = resource.PhysicalBase;
                result.ResetLength = resource.PhysicalLength;
            } else if (index == bridge) {
                // Bridge reset entries carry one reset number. Its registers
                // are arranged in complete groups of 0x18 bytes.
                if (resource.RegisterStatus != OS_EOK) {
                    ERROR("FdtResolvePciDependencies bridge reset registers invalid: %u",
                        resource.RegisterStatus);
                    return OS_ENOTSUPPORTED;
                }

                if (!FdtCompatible(&resource.View, "brcm,brcmstb-reset")) {
                    WARNING("FdtResolvePciDependencies unsupported bridge reset controller %u",
                        resource.Phandle);
                    return OS_ENOTSUPPORTED;
                }

                if (resource.ResetCells != 1 || resource.PhysicalLength < 0x18) {
                    ERROR("FdtResolvePciDependencies invalid bridge reset cells or register length");
                    return OS_ENOTSUPPORTED;
                }

                if (resource.PhysicalLength % 0x18) {
                    ERROR("FdtResolvePciDependencies bridge reset banks are truncated");
                    return OS_ENOTSUPPORTED;
                }

                result.BridgeResetId = FdtReadBe32(arguments);
                // Each group of 32 reset signals uses six 32-bit registers:
                // SET, CLEAR, STATUS, and three reserved locations. Counting
                // only SET/CLEAR would allow reset IDs beyond the mapped range.
                if (result.BridgeResetId / 32 >= resource.PhysicalLength / 0x18) {
                    ERROR("FdtResolvePciDependencies bridge reset ID %u is outside the register range",
                        result.BridgeResetId);
                    return OS_EINVALPARAMS;
                }

                result.BridgeResetController = resource.Phandle;
                result.BridgeResetBase = resource.PhysicalBase;
                result.BridgeResetLength = resource.PhysicalLength;
            } else {
                WARNING("FdtResolvePciDependencies unsupported reset reference %u", index);
                return OS_ENOTSUPPORTED;
            }

            index++;
        }
        if (index != names) {
            ERROR("FdtResolvePciDependencies reset names (%u) do not match references (%u)", names, index);
            return OS_EINVALPARAMS;
        }
    } else if (host->ResetNamesLength) {
        // Names without matching reset references cannot be applied safely.
        ERROR("FdtResolvePciDependencies reset names supplied without reset references");
        return OS_EINVALPARAMS;
    }

    if (host->Clocks != NULL) {
        // This driver supports one clock input, identified by the name sw_pcie.
        if (host->ClocksLength != 4 || host->ClockNamesLength != 8) {
            WARNING("FdtResolvePciDependencies requires one sw_pcie clock");
            return OS_ENOTSUPPORTED;
        }

        if (host->ClockNames == NULL) {
            WARNING("FdtResolvePciDependencies clock name is missing");
            return OS_ENOTSUPPORTED;
        }

        clockNameMatches = memcmp(host->ClockNames, "sw_pcie", 8) == 0;
        if (!clockNameMatches) {
            WARNING("FdtResolvePciDependencies clock is not named sw_pcie");
            return OS_ENOTSUPPORTED;
        }

        status = FdtFindResources(
            host->Tree,
            FdtReadBe32(host->Clocks),
            &resource
        );
        if (status != OS_EOK) {
            ERROR("FdtResolvePciDependencies clock source lookup failed: %u", status);
            return status;
        }

        status = FdtScalar(&resource.View, "clock-frequency", &clockFrequency);
        if (status != OS_EOK) {
            WARNING("FdtResolvePciDependencies clock-frequency lookup failed: %u", status);
            return OS_ENOTSUPPORTED;
        }

        // The clock must have a fixed frequency and take no argument cells.
        if (!FdtCompatible(&resource.View, "fixed-clock") || !resource.HasClockCells) {
            WARNING("FdtResolvePciDependencies clock source is not a declared fixed clock");
            return OS_ENOTSUPPORTED;
        }

        if (resource.ClockCells != 0 || clockFrequency == 0) {
            WARNING("FdtResolvePciDependencies invalid clock cells or zero frequency");
            return OS_ENOTSUPPORTED;
        }
        result.ClockFrequency = clockFrequency;
    }
    *dependencies = result;
    return OS_EOK;
}

int
FdtBcmHostType(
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

oserr_t
FdtBcmHostPolicy(
    _In_    const struct FdtNode* node,
    _InOut_ struct FdtPciHost*    host)
{
    const uint8_t* value;
    uint32_t       length;
    int            modeIsValid;
    oserr_t        status;

    TRACE("FdtBcmHostPolicy(segment=%u)", host->Segment);

    // Read optional link settings and reject values this driver cannot use.
    // Firmware may omit these settings, so absence is different from an error.
    status = FdtScalar(node, "max-link-speed", &host->Link.MaxSpeed);
    if (status != OS_EOK && status != OS_ENOENT) {
        ERROR("FdtBcmHostPolicy malformed max-link-speed: %u", status);
        return OS_EINVALPARAMS;
    }

    if (status == OS_EOK && (!host->Link.MaxSpeed || host->Link.MaxSpeed > 6)) {
        ERROR("FdtBcmHostPolicy invalid max-link-speed %u", host->Link.MaxSpeed);
        return OS_EINVALPARAMS;
    }

    status = FdtScalar(node, "num-lanes", &host->Link.Lanes);
    if (status != OS_EOK && status != OS_ENOENT) {
        ERROR("FdtBcmHostPolicy malformed num-lanes: %u", status);
        return OS_EINVALPARAMS;
    }

    if (status == OS_EOK && (!host->Link.Lanes || host->Link.Lanes > 16)) {
        ERROR("FdtBcmHostPolicy invalid num-lanes %u", host->Link.Lanes);
        return OS_EINVALPARAMS;
    }

    // A power-of-two lane count is required by the PCIe link setup.
    if (status == OS_EOK && (host->Link.Lanes & (host->Link.Lanes - 1))) {
        ERROR("FdtBcmHostPolicy num-lanes %u is not a power of two", host->Link.Lanes);
        return OS_EINVALPARAMS;
    }

    value = FdtProperty(node, "aspm-no-l0s", &length);
    if (value && length) {
        ERROR("FdtBcmHostPolicy aspm-no-l0s must be a boolean property");
        return OS_EINVALPARAMS;
    }
    host->Link.NoL0s = value != NULL;

    value = FdtProperty(node, "brcm,enable-ssc", &length);
    if (value && length) {
        ERROR("FdtBcmHostPolicy brcm,enable-ssc must be a boolean property");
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
            ERROR("FdtBcmHostPolicy unsupported brcm,clkreq-mode");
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
        WARNING("FdtBcmHostPolicy malformed brcm,scb-sizes length %u", length);
        host->ScbSize = UINT64_MAX;
    }
    return OS_EOK;
}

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
 * Isolation checks for PCI functions behind an IOMMU, declared in
 * isolation.h. PciDeviceGetFunctionGroup applies the bridge rule and the ACS
 * rule to the path above a function, and logs a refusal. It puts functions of
 * one device that ACS does not separate into a group, which gets one
 * translated DMA domain. PciDeviceCheckBridges is the bridge rule alone, which
 * message interrupts use as well. It reports the bridge that fails the rule and
 * logs nothing. PciDeviceEnableAcs turns on the ACS bits that the ACS rule looks
 * for.
 * The rules follow pci_acs_enabled and pci_acs_path_enabled in Linux. A
 * small table of Root Ports that isolate without an ACS capability
 * (g_pciAcsRootPorts) holds entries taken from the Linux ACS quirk table.
 */

//#define __TRACE

#include <bus/pci/isolation.h>
#include <bus/pci/config.h>
#include <bus/pci/device.h>
#include <bus/pci/host-private.h>
#include <ddk/utils.h>

// Expands to four string arguments for a "%s%s%s%s" format, one per ACS bit
// that matters for isolation. Each argument is the bit name with a leading
// space when the bit is set in bits, or an empty string.
#define __ACS_BIT_NAMES(bits) \
    (((bits) & PCI_ACS_SOURCE_VALIDATION) ? " SV" : ""), \
    (((bits) & PCI_ACS_REQUEST_REDIRECT) ? " RR" : ""), \
    (((bits) & PCI_ACS_COMPLETION_REDIRECT) ? " CR" : ""), \
    (((bits) & PCI_ACS_UPSTREAM_FORWARDING) ? " UF" : "")

// PCI vendor ID of Qualcomm.
#define __PCI_VENDOR_ID_QUALCOMM 0x17CBU

// A device ID register that reads as all ones belongs to a function that did
// not answer.
#define __PCI_DEVICE_ID_NONE 0xFFFFU

/**
 * @brief One Root Port in g_pciAcsRootPorts. VendorId and DeviceId select the
 * port, Bits lists the ACS bits (SV, RR, CR, UF) that the port provides
 * without reporting them, and Description names the port in the log.
 */
struct __PciAcsRootPort {
    uint16_t    VendorId;
    uint16_t    DeviceId;
    uint16_t    Bits;
    const char* Description;
};

// Root Ports that isolate the functions below them without an ACS capability.
// The ACS rule counts the bits of an entry as on for a Root Port with the
// same vendor and device ID, and does not read its ACS capability. Linux keeps
// the same entries in pci_dev_acs_enabled (drivers/pci/quirks.c), where they
// use pci_quirk_qcom_rp_acs.
//
// The Qualcomm Root Ports below do the work of SV, RR, CR and UF in hardware,
// as the comment on pci_quirk_qcom_rp_acs in Linux describes:
// - The port checks the requester ID of every request from below it. A
//   request with a wrong ID ends with Completer Abort, where an ACS port would
//   report an ACS Violation.
// - The port does not pass requests from one device to another below it.
// - Each Root Port is a Root Complex of its own, with its own PCI segment
//   number. No request can travel from one Root Port to another.
//
// An entry claims isolation that the port does not report itself. With a
// wrong entry, DMA from one device can reach another device without passing
// the IOMMU. Only add an entry with evidence that the hardware isolates, such
// as an entry in Linux or a statement from the vendor.
static const struct __PciAcsRootPort g_pciAcsRootPorts[] = {
    { __PCI_VENDOR_ID_QUALCOMM, 0x0400, PCI_ACS_ISOLATION_BITS, "Qualcomm QDF2xxx Root Port" },
    { __PCI_VENDOR_ID_QUALCOMM, 0x0401, PCI_ACS_ISOLATION_BITS, "Qualcomm QDF2xxx Root Port" },
    { __PCI_VENDOR_ID_QUALCOMM, 0x0115, PCI_ACS_ISOLATION_BITS, "Qualcomm SA8775P Root Port" },
    { __PCI_VENDOR_ID_QUALCOMM, 0x0111, PCI_ACS_ISOLATION_BITS, "Qualcomm Hamoa Root Port" },
    { __PCI_VENDOR_ID_QUALCOMM, 0x0120, PCI_ACS_ISOLATION_BITS, "Qualcomm Glymur Root Port" }
};

// Names a function or bridge for log messages by its PCI Express port type,
// as read by PciReadExpressPortType.
static const char*
__PciPortTypeName(
    _In_ int type)
{
    switch (type) {
        case PCI_EXPRESS_TYPE_ROOT_PORT:
            return "Root Port";
        case PCI_EXPRESS_TYPE_UPSTREAM_PORT:
            return "Upstream Port";
        case PCI_EXPRESS_TYPE_DOWNSTREAM_PORT:
            return "Downstream Port";
        case PCI_EXPRESS_TYPE_PCI_BRIDGE:
            return "PCI Express to PCI bridge";
        case PCI_EXPRESS_TYPE_PCI_TO_EXPRESS:
            return "PCI to PCI Express bridge";
        case -1:
            return "bridge without a PCI Express capability";
        default:
            return "bridge with an unknown port type";
    }
}

// Tells whether a function is part of a multi-function device. headerType is
// the header type register of the function itself. Bit 7 of that register
// marks a multi-function device, but only function 0 has to set it. Functions
// 1 to 7 exist only in a multi-function device, so they count as part of one
// whatever their own bit says. The bus scan and Linux decide the same way.
static int
__PciIsMultifunction(
    _In_ PciDevice_t* device,
    _In_ uint8_t      headerType)
{
    return device->Function != 0 || (headerType & PCI_HEADER_TYPE_MULTIFUNCTION) != 0;
}

// The bridge rule. Every bridge between the function and the host root must
// pass the requester ID of the function on unchanged. Root Ports and switch
// ports do. A bridge to or from conventional PCI or PCI-X can send requests
// from below it with its own ID, and a bridge without a PCI Express
// capability is a conventional bridge. Any other port type does not belong on
// a bridge, so it fails the rule as well. The rule logs nothing. Each caller
// logs what a failed rule means for it.
oserr_t
PciDeviceCheckBridges(
    _In_  PciDevice_t*  device,
    _Out_ PciDevice_t** bridgeOut,
    _Out_ int*          typeOut)
{
    PciDevice_t* bridge;
    uint16_t     capabilities;
    uint8_t      offset;
    int          type;

    for (bridge = device->Parent; bridge != device->Host->RootDevice; bridge = bridge->Parent) {
        type = PciReadExpressPortType(bridge, &offset, &capabilities);
        if (type == PCI_EXPRESS_TYPE_ROOT_PORT ||
            type == PCI_EXPRESS_TYPE_UPSTREAM_PORT ||
            type == PCI_EXPRESS_TYPE_DOWNSTREAM_PORT) {
            continue;
        }

        *bridgeOut = bridge;
        *typeOut = type;
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

// Finds the entry of target in g_pciAcsRootPorts. type is the PCI Express
// port type of target, as read by PciReadExpressPortType. The entries only
// describe Root Ports, so a switch port or an endpoint that reports one of
// these IDs matches nothing. The vendor and device ID are read from
// configuration space. Returns NULL when target is not a Root Port, when it
// does not answer the ID reads, or when no entry has both of its IDs.
static const struct __PciAcsRootPort*
__PciFindAcsRootPort(
    _In_ PciDevice_t* target,
    _In_ int          type)
{
    uint16_t vendorId;
    uint16_t deviceId;
    size_t   i;

    if (type != PCI_EXPRESS_TYPE_ROOT_PORT) {
        return NULL;
    }

    vendorId = PciReadVendorId(target->Host, target->Bus, target->Slot, target->Function);
    deviceId = PciRead16(
        target->Host,
        target->Bus,
        target->Slot,
        target->Function,
        PCI_DEVICE_ID_OFFSET
    );
    if (vendorId == PCI_VENDOR_ID_NONE || deviceId == __PCI_DEVICE_ID_NONE) {
        // The ACS capability check that follows refuses the port with a warning.
        TRACE("__PciFindAcsRootPort: IDs of %u:%u:%u.%u could not be read (0x%x:0x%x)",
            target->Host->Identification.Segment, target->Bus, target->Slot, target->Function,
            vendorId, deviceId);
        return NULL;
    }

    for (i = 0; i < SIZEOF_ARRAY(g_pciAcsRootPorts); i++) {
        if (g_pciAcsRootPorts[i].VendorId == vendorId && g_pciAcsRootPorts[i].DeviceId == deviceId) {
            return &g_pciAcsRootPorts[i];
        }
    }
    return NULL;
}

/**
 * @brief What __PciReadAcs found out about one function or port. Missing holds
 * the ACS bits (SV, RR, CR, UF) that it lacks and is 0 when it isolates.
 * KnownPort is its entry in g_pciAcsRootPorts, or NULL. Offset is the position
 * of its ACS capability, or 0 without one. Capabilities and Control are the two
 * ACS registers. Offset and the registers are 0 for a port in the table, as its
 * ACS capability is not read.
 */
struct __PciAcsState {
    const struct __PciAcsRootPort* KnownPort;
    uint16_t                       Offset;
    uint16_t                       Capabilities;
    uint16_t                       Control;
    uint16_t                       Missing;
};

// Finds out which of the ACS bits that isolate the function being checked are
// missing on one function or port. type is the PCI Express port type of target,
// as read by PciReadExpressPortType.
// 1. A Root Port listed in g_pciAcsRootPorts passes when its entry provides
//    SV, RR, CR and UF. Its ACS capability is not read. The table comes
//    first, as pci_dev_specific_acs_enabled does in pci_acs_enabled in Linux.
// 2. Any other function or port needs an ACS capability. For each of SV, RR,
//    CR and UF that the ACS capability register reports, the same bit must be
//    set in the ACS control register. A bit that the register does not report
//    counts as always on, as in pci_acs_flags_enabled in Linux.
// Missing bits are no error here and log nothing, as the caller decides what
// they mean. A target whose ACS registers cannot be read is refused with a
// warning, which names target with the given role. stateOut is valid when
// OS_EOK is returned.
static oserr_t
__PciReadAcs(
    _In_  PciDevice_t*          device,
    _In_  PciDevice_t*          target,
    _In_  int                   type,
    _In_  const char*           role,
    _Out_ struct __PciAcsState* stateOut)
{
    const struct __PciAcsRootPort* knownPort;
    PciHost_t*                     host = target->Host;
    uint16_t                       offset;
    uint16_t                       capabilities;
    uint16_t                       control;
    uint16_t                       missing;

    knownPort = __PciFindAcsRootPort(target, type);
    if (knownPort != NULL) {
        missing = PCI_ACS_ISOLATION_BITS & (uint16_t)~knownPort->Bits;
        *stateOut = (struct __PciAcsState) { .KnownPort = knownPort, .Missing = missing };
        if (missing != 0) {
            return OS_EOK;
        }

        DEBUG("PciDeviceGetFunctionGroup: %u:%u:%u.%u: %s %u:%u:%u.%u is a %s, its ACS bits%s%s%s%s "
              "count as on without an ACS capability",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function,
            role, host->Identification.Segment, target->Bus, target->Slot, target->Function,
            knownPort->Description, __ACS_BIT_NAMES(knownPort->Bits));
        return OS_EOK;
    }

    offset = PciFindExtendedCapability(
        host,
        target->Bus,
        target->Slot,
        target->Function,
        PCI_EXTENDED_CAPABILITY_ID_ACS
    );
    if (offset == 0) {
        *stateOut = (struct __PciAcsState) { .Missing = PCI_ACS_ISOLATION_BITS };
        return OS_EOK;
    }

    // The two ACS registers follow the capability header. A capability that
    // starts too close to the end of configuration space is broken.
    if (offset > PCI_EXPRESS_CONFIG_SPACE_SIZE - PCI_ACS_REGISTERS_END) {
        WARNING("PciDeviceGetFunctionGroup: %u:%u:%u.%u refused, ACS capability of %s "
                "%u:%u:%u.%u at 0x%x is truncated",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function,
            role, host->Identification.Segment, target->Bus, target->Slot, target->Function,
            offset);
        return OS_ENOTSUPPORTED;
    }

    capabilities = PciRead16(
        host,
        target->Bus,
        target->Slot,
        target->Function,
        offset + PCI_ACS_CAPABILITY_OFFSET
    );
    control = PciRead16(
        host,
        target->Bus,
        target->Slot,
        target->Function,
        offset + PCI_ACS_CONTROL_OFFSET
    );
    if (capabilities == 0xFFFF || control == 0xFFFF) {
        WARNING("PciDeviceGetFunctionGroup: %u:%u:%u.%u refused, ACS registers of %s "
                "%u:%u:%u.%u could not be read",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function,
            role, host->Identification.Segment, target->Bus, target->Slot, target->Function);
        return OS_ENOTSUPPORTED;
    }

    missing = capabilities & PCI_ACS_ISOLATION_BITS & (uint16_t)~control;
    *stateOut = (struct __PciAcsState) {
        .Offset = offset, .Capabilities = capabilities, .Control = control, .Missing = missing
    };
    return OS_EOK;
}

// Checks that one port above the function being checked has every ACS bit on
// that isolates the function (__PciReadAcs). A refusal logs one warning, which
// names the port with the given role and says which bits it lacks.
static oserr_t
__PciCheckAcs(
    _In_ PciDevice_t* device,
    _In_ PciDevice_t* target,
    _In_ int          type,
    _In_ const char*  role)
{
    PciHost_t*           host = target->Host;
    struct __PciAcsState state;
    oserr_t              status;

    status = __PciReadAcs(device, target, type, role, &state);
    if (status != OS_EOK) {
        return status;
    }

    if (state.Missing == 0) {
        return OS_EOK;
    }

    if (state.KnownPort != NULL) {
        WARNING("PciDeviceGetFunctionGroup: %u:%u:%u.%u refused, %s %u:%u:%u.%u (%s) does not "
                "provide ACS bits%s%s%s%s",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function,
            role, host->Identification.Segment, target->Bus, target->Slot, target->Function,
            state.KnownPort->Description, __ACS_BIT_NAMES(state.Missing));
    } else if (state.Offset == 0) {
        WARNING("PciDeviceGetFunctionGroup: %u:%u:%u.%u refused, %s %u:%u:%u.%u has no ACS "
                "capability, missing%s%s%s%s",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function,
            role, host->Identification.Segment, target->Bus, target->Slot, target->Function,
            __ACS_BIT_NAMES(state.Missing));
    } else {
        WARNING("PciDeviceGetFunctionGroup: %u:%u:%u.%u refused, %s %u:%u:%u.%u has ACS "
                "bits off:%s%s%s%s (capability 0x%x, control 0x%x)",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function,
            role, host->Identification.Segment, target->Bus, target->Slot, target->Function,
            __ACS_BIT_NAMES(state.Missing), state.Capabilities, state.Control);
    }
    return OS_ENOTSUPPORTED;
}

// The ACS rule for the path above a function: every bridge from the parent of
// the function up to the root bus. A Root Port or a Downstream Port must pass
// the check, so that requests from below cannot turn to a peer port. An
// Upstream Port only needs it when it is part of a multi-function device, as it
// could then reach its sibling functions. The bridge rule has already accepted
// only these three types. A Root Port listed in g_pciAcsRootPorts passes
// without an ACS capability (see __PciReadAcs). No other port type can pass
// that way.
static oserr_t
__PciCheckAcsPath(
    _In_ PciDevice_t* device)
{
    PciDevice_t* bridge;
    uint16_t     capabilities;
    uint8_t      headerType;
    uint8_t      offset;
    oserr_t      status;
    int          type;

    for (bridge = device->Parent; bridge != device->Host->RootDevice; bridge = bridge->Parent) {
        type = PciReadExpressPortType(bridge, &offset, &capabilities);
        if (type == PCI_EXPRESS_TYPE_UPSTREAM_PORT) {
            // A port that does not answer reads 0xFF here. That has the
            // multi-function bit set, so the port is checked and fails.
            headerType = PciReadHeaderType(bridge->Host, bridge->Bus, bridge->Slot, bridge->Function);
            if (!__PciIsMultifunction(bridge, headerType)) {
                continue;
            }
        }

        status = __PciCheckAcs(device, bridge, type, __PciPortTypeName(type));
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

// The rules that come before the ACS rule. They refuse the host root device, a
// function that fails the bridge rule, a function that does not answer, and
// every function that needs an ACS check on a host where ACS cannot be read. A
// refusal logs one warning. multifunctionOut tells whether the function is part
// of a multi-function device, and is valid when OS_EOK is returned.
static oserr_t
__PciCheckBeforeAcs(
    _In_  PciDevice_t* device,
    _Out_ int*         multifunctionOut)
{
    PciHost_t*   host = device->Host;
    PciDevice_t* bridge;
    uint8_t      headerType;
    oserr_t      status;
    int          multifunction;
    int          type;

    // The host root device is not a PCI function. It has no requester ID that
    // an IOMMU could translate, and no parent to follow.
    if (device == host->RootDevice || device->Parent == NULL) {
        WARNING("PciDeviceGetFunctionGroup: %u:%u:%u.%u refused, it is not a function below host %u",
            host->Identification.Segment, device->Bus, device->Slot, device->Function,
            host->Identification.HostId);
        return OS_ENOTSUPPORTED;
    }

    // The bridge rule comes first. When a bridge can replace the requester ID,
    // the IOMMU cannot tell the function apart from others, whatever ACS says.
    status = PciDeviceCheckBridges(device, &bridge, &type);
    if (status != OS_EOK) {
        WARNING("PciDeviceGetFunctionGroup: %u:%u:%u.%u refused, %s %u:%u:%u.%u above it may "
                "replace its requester ID",
            host->Identification.Segment, device->Bus, device->Slot, device->Function,
            __PciPortTypeName(type),
            bridge->Host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function);
        return status;
    }

    // A function that does not answer reads 0xFF and cannot be checked.
    headerType = PciReadHeaderType(host, device->Bus, device->Slot, device->Function);
    if (headerType == 0xFF) {
        WARNING("PciDeviceGetFunctionGroup: %u:%u:%u.%u refused, its header type could not be read",
            host->Identification.Segment, device->Bus, device->Slot, device->Function);
        return OS_ENOTSUPPORTED;
    }
    multifunction = __PciIsMultifunction(device, headerType);

    // Without extended configuration space no ACS capability can be read. Only
    // a function that needs no ACS check at all passes: a single-function
    // device with no bridge above it.
    if (!host->IsExtended) {
        if (multifunction || device->Parent != host->RootDevice) {
            WARNING("PciDeviceGetFunctionGroup: %u:%u:%u.%u refused, host %u has no extended "
                    "configuration space, so ACS cannot be read",
                host->Identification.Segment, device->Bus, device->Slot, device->Function,
                host->Identification.HostId);
            return OS_ENOTSUPPORTED;
        }
    }

    *multifunctionOut = multifunction;
    return OS_EOK;
}

// Tells whether ACS keeps one function of a multi-function device apart from
// the other functions of that device. function is the device being checked or
// a sibling of it. A function whose ACS registers cannot be read is refused
// with a warning.
static oserr_t
__PciIsFunctionSeparate(
    _In_  PciDevice_t* device,
    _In_  PciDevice_t* function,
    _Out_ int*         separateOut)
{
    struct __PciAcsState state;
    uint16_t             capabilities;
    uint8_t              offset;
    oserr_t              status;
    int                  type;

    // A function that is not a bridge reads port type -1, so only a listed
    // Root Port can pass here through g_pciAcsRootPorts.
    type = PciReadExpressPortType(function, &offset, &capabilities);
    status = __PciReadAcs(device, function, type, "function", &state);
    if (status != OS_EOK) {
        return status;
    }

    *separateOut = state.Missing == 0;
    return OS_EOK;
}

// The same for a sibling, another function of the same device. A sibling that
// does not answer is refused with a warning too.
static oserr_t
__PciIsSiblingSeparate(
    _In_  PciDevice_t* device,
    _In_  PciDevice_t* sibling,
    _Out_ int*         separateOut)
{
    // A function that does not answer reads 0xFF here. Its missing ACS
    // capability would then say nothing about it.
    if (PciReadHeaderType(sibling->Host, sibling->Bus, sibling->Slot, sibling->Function) == 0xFF) {
        WARNING("PciDeviceGetFunctionGroup: %u:%u:%u.%u refused, header type of function %u:%u:%u.%u "
                "could not be read",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function,
            sibling->Host->Identification.Segment, sibling->Bus, sibling->Slot, sibling->Function);
        return OS_ENOTSUPPORTED;
    }
    return __PciIsFunctionSeparate(device, sibling, separateOut);
}

// Collects the group of a function that ACS does not separate from the other
// functions of its device: the function itself and every sibling that ACS does
// not separate either. The functions are sorted by function number first. A
// PCI to PCI bridge among the members refuses the whole group.
static oserr_t
__PciCollectFunctionGroup(
    _In_  PciDevice_t*             device,
    _Out_ struct PciFunctionGroup* groupOut)
{
    PciDevice_t* functions[PCI_FUNCTION_GROUP_MAX] = { NULL };
    PciDevice_t* function;
    oserr_t      status;
    int          separate;

    functions[device->Function] = device;
    foreach (element, &device->Parent->Children) {
        function = element->value;
        if (function->Bus == device->Bus && function->Slot == device->Slot) {
            functions[function->Function] = function;
        }
    }

    groupOut->Count = 0;
    for (unsigned int i = 0; i < PCI_FUNCTION_GROUP_MAX; i++) {
        function = functions[i];
        if (function == NULL) {
            continue;
        }

        if (function != device) {
            status = __PciIsSiblingSeparate(device, function, &separate);
            if (status != OS_EOK) {
                return status;
            }
            if (separate) {
                continue;
            }
        }

        if (function->IsBridge) {
            WARNING("PciDeviceGetFunctionGroup: %u:%u:%u.%u refused, ACS does not separate bridge "
                    "%u:%u:%u.%u from the other functions of the device",
                device->Host->Identification.Segment, device->Bus, device->Slot, device->Function,
                function->Host->Identification.Segment, function->Bus, function->Slot, function->Function);
            return OS_ENOTSUPPORTED;
        }
        groupOut->Members[groupOut->Count++] = function;
    }
    return OS_EOK;
}

oserr_t
PciDeviceGetFunctionGroup(
    _In_  PciDevice_t*             device,
    _Out_ struct PciFunctionGroup* groupOut)
{
    oserr_t status;
    int     multifunction;
    int     separate = 1;

    TRACE("PciDeviceGetFunctionGroup(%u:%u:%u.%u)",
        device->Host->Identification.Segment, device->Bus, device->Slot, device->Function);

    status = __PciCheckBeforeAcs(device, &multifunction);
    if (status != OS_EOK) {
        return status;
    }

    // The path above the function comes first. A port that fails refuses the
    // function, whatever its group would be.
    status = __PciCheckAcsPath(device);
    if (status != OS_EOK) {
        return status;
    }

    // A single-function device has no sibling functions to reach, so its
    // function needs no check.
    if (multifunction) {
        status = __PciIsFunctionSeparate(device, device, &separate);
        if (status != OS_EOK) {
            return status;
        }
    }

    if (!separate) {
        return __PciCollectFunctionGroup(device, groupOut);
    }

    groupOut->Count = 1;
    groupOut->Members[0] = device;
    return OS_EOK;
}

oserr_t
PciDeviceEnableAcs(
    _In_ PciDevice_t* device)
{
    PciHost_t* host = device->Host;
    uint16_t   offset;
    uint16_t   capabilities;
    uint16_t   control;
    uint16_t   wanted;
    uint16_t   readback;

    offset = PciFindExtendedCapability(
        host,
        device->Bus,
        device->Slot,
        device->Function,
        PCI_EXTENDED_CAPABILITY_ID_ACS
    );
    if (offset == 0) {
        return OS_EOK;
    }

    // The two ACS registers follow the capability header. A capability that
    // starts too close to the end of configuration space is broken.
    if (offset > PCI_EXPRESS_CONFIG_SPACE_SIZE - PCI_ACS_REGISTERS_END) {
        WARNING("PciDeviceEnableAcs: ACS capability of %u:%u:%u.%u at 0x%x is truncated",
            host->Identification.Segment, device->Bus, device->Slot, device->Function, offset);
        return OS_EDEVFAULT;
    }

    capabilities = PciRead16(
        host,
        device->Bus,
        device->Slot,
        device->Function,
        offset + PCI_ACS_CAPABILITY_OFFSET
    );
    control = PciRead16(
        host,
        device->Bus,
        device->Slot,
        device->Function,
        offset + PCI_ACS_CONTROL_OFFSET
    );
    if (capabilities == 0xFFFF || control == 0xFFFF) {
        WARNING("PciDeviceEnableAcs: ACS registers of %u:%u:%u.%u could not be read",
            host->Identification.Segment, device->Bus, device->Slot, device->Function);
        return OS_EDEVFAULT;
    }

    // Only bits that the function implements are turned on. The control bit
    // of a feature that the capability register does not report is fixed at
    // 0. When all wanted bits are already on, the register is left alone.
    wanted = capabilities & PCI_ACS_ISOLATION_BITS;
    if ((control & wanted) == wanted) {
        return OS_EOK;
    }

    PciWrite16(
        host,
        device->Bus,
        device->Slot,
        device->Function,
        offset + PCI_ACS_CONTROL_OFFSET,
        control | wanted
    );

    readback = PciRead16(
        host,
        device->Bus,
        device->Slot,
        device->Function,
        offset + PCI_ACS_CONTROL_OFFSET
    );
    if (readback == 0xFFFF || (readback & wanted) != wanted) {
        WARNING("PciDeviceEnableAcs: %u:%u:%u.%u did not keep ACS bits%s%s%s%s on (read back 0x%x)",
            host->Identification.Segment, device->Bus, device->Slot, device->Function,
            __ACS_BIT_NAMES(wanted & (uint16_t)~readback), readback);
        return OS_EDEVFAULT;
    }

    TRACE("PciDeviceEnableAcs: %u:%u:%u.%u ACS control 0x%x -> 0x%x",
        host->Identification.Segment, device->Bus, device->Slot, device->Function,
        control, readback);
    return OS_EOK;
}

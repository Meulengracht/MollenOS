/**
 * Copyright, Philip Meulengracht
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
 * The reader of the Ethernet description of a MAC: the PHY that "phy-handle"
 * names, its MDIO bus and address, the wiring, the MAC address, the speed
 * limits and the reset line of the PHY with the times of its pulse. See
 * firmware.h.
 *
 * Logging: each refusal is logged once, with the device and the property
 * that caused it. A property that is absent where the binding allows that is
 * a normal answer and is not logged.
 */

#include <ddk/byteorder.h>
#include <ddk/utils.h>
#include <string.h>

#include <ddk/eth/firmware.h>

// The highest Clause 22 MDIO address.
#define __PHY_MAX_ADDRESS 31U

// One reset line entry: a GPIO controller handle, the line and the flags,
// three cells of four bytes. deviced only names lines of controllers with
// two cells, so a property with one line has exactly this size.
#define __RESET_ENTRY_SIZE   12U
#define __RESET_FLAGS_OFFSET 8U

// The flags cell may only mark the line active low. Other flags, such as
// open drain, change how the line must be driven.
#define __RESET_ACTIVE_LOW 0x1U

// The legacy MAC binding gives its reset times in milliseconds.
#define __US_PER_MS 1000U

// Without "phy-reset-duration", the legacy binding asserts the line for 1 ms.
#define __LEGACY_DEFAULT_DURATION_MS 1U

// The MAC address properties, in the order the station address is looked
// for: the address the firmware assigned, then the board default.
static const char* const g_macAddressNames[] = { "mac-address", "local-mac-address", "address" };

// The PHY modes, in the order of enum EthernetPhyMode from EthernetPhyModeMii.
static const char* const g_phyModeNames[] = {
    "mii", "gmii", "rmii", "rgmii", "rgmii-id", "rgmii-rxid", "rgmii-txid"
};

// Reads an optional one-cell property. The caller sets the default first,
// and an absent property keeps it. A property of another size is an error.
static oserr_t
__ReadOptionalU32(
    _In_  uuid_t                      device,
    _In_  const DeviceFirmwareNode_t* node,
    _In_  const char*                 name,
    _Out_ uint32_t*                   value)
{
    oserr_t status;

    status = DeviceFirmwareNodeU32(node, name, value);
    if (status == OS_ENOENT) {
        return OS_EOK;
    }
    if (status != OS_EOK) {
        ERROR("Ethernet %u: %s does not decode (%u)", device, name, status);
    }
    return status;
}

// Tells whether a property name ends in suffix.
static int
__EndsWith(
    _In_ const char* name,
    _In_ const char* suffix)
{
    size_t length = strlen(name);
    size_t suffixLength = strlen(suffix);

    return length >= suffixLength && !strcmp(name + length - suffixLength, suffix);
}

// Refuses a PHY or MDIO node that names a dependency: "clocks", "resets",
// "power-domains" or a "-supply" property. deviced plans the dependencies of
// the MAC's own node only, so nobody would turn these on, and the PHY would
// run without its clock or supply.
static oserr_t
__CheckNoDependencies(
    _In_ uuid_t                          device,
    _In_ const DeviceFirmwareTreeNode_t* node)
{
    static const char* const names[] = { "clocks", "resets", "power-domains" };
    const char*              name;
    oserr_t                  status;

    for (uint32_t i = 0; i < node->Node.PropertyCount; i++) {
        status = DeviceFirmwareNodePropertyName(&node->Node, i, &name);
        if (status != OS_EOK) {
            ERROR("Ethernet %u: property %u of node %s could not be read (%u)", device, i, node->Name, status);
            return status;
        }

        for (uint32_t j = 0; j < sizeof(names) / sizeof(names[0]); j++) {
            if (!strcmp(name, names[j])) {
                WARNING("Ethernet %u: node %s names %s, which nobody turns on for it", device, node->Name, name);
                return OS_ENOTSUPPORTED;
            }
        }

        if (__EndsWith(name, "-supply")) {
            WARNING("Ethernet %u: node %s names %s, which nobody turns on for it", device, node->Name, name);
            return OS_ENOTSUPPORTED;
        }
    }
    return OS_EOK;
}

// Tells whether a node's "compatible" holds entry. A malformed list is
// refused with OS_EINVALPARAMS.
static oserr_t
__HasCompatible(
    _In_  uuid_t                      device,
    _In_  const DeviceFirmwareNode_t* node,
    _In_  const char*                 entry,
    _Out_ int*                        found)
{
    uint32_t index;
    uint32_t count;
    oserr_t  status;

    status = DeviceFirmwareNodeStringIndex(node, "compatible", entry, &index, &count);
    if (status == OS_EOK) {
        *found = 1;
        return OS_EOK;
    }
    if (status == OS_ENOENT) {
        *found = 0;
        return OS_EOK;
    }
    ERROR("Ethernet %u: compatible does not decode (%u)", device, status);
    return status;
}

// Only a PHY reached over MDIO is supported. A fixed link has no PHY to
// manage, and a managed link negotiates in-band. Both forms of a fixed link
// are refused: the older property on the MAC and the newer child node.
static oserr_t
__CheckLink(
    _In_ uuid_t                          device,
    _In_ const DeviceFirmwareTreeNode_t* mac)
{
    DeviceFirmwareNodeChild_t child;
    uint32_t                  length;

    if (DeviceFirmwareNodeProperty(&mac->Node, "fixed-link", &length) != NULL) {
        WARNING("Ethernet %u: fixed-link is not supported, a PHY on MDIO is required", device);
        return OS_ENOTSUPPORTED;
    }

    if (DeviceFirmwareNodeProperty(&mac->Node, "managed", &length) != NULL) {
        WARNING("Ethernet %u: a managed link is not supported, a PHY on MDIO is required", device);
        return OS_ENOTSUPPORTED;
    }

    for (uint32_t i = 0; DeviceFirmwareNodeChild(&mac->Node, i, &child) == OS_EOK; i++) {
        if (!strcmp(child.Name, "fixed-link")) {
            WARNING("Ethernet %u: a fixed-link child node is not supported, a PHY on MDIO is required", device);
            return OS_ENOTSUPPORTED;
        }
    }
    return OS_EOK;
}

// Finds the PHY that "phy-handle" names among the nodes of the set. A PHY
// outside the MAC's node set is not looked for.
static oserr_t
__FindPhy(
    _In_  uuid_t                          device,
    _In_  const DeviceFirmwareTree_t*     tree,
    _In_  const DeviceFirmwareTreeNode_t* mac,
    _Out_ DeviceFirmwareTreeNode_t*       phy)
{
    uint32_t phandle;
    oserr_t  status;

    status = DeviceFirmwareNodeU32(&mac->Node, "phy-handle", &phandle);
    if (status != OS_EOK) {
        ERROR("Ethernet %u: phy-handle is missing or does not decode (%u)", device, status);
        return status;
    }

    status = DeviceFirmwareTreeFindPhandle(tree, phandle, phy);
    if (status == OS_ENOENT) {
        ERROR("Ethernet %u: phy-handle 0x%x names no node of the MAC down to %u levels", device, phandle,
              tree->Depth);
        return OS_ENOENT;
    }
    if (status != OS_EOK) {
        ERROR("Ethernet %u: phy-handle 0x%x could not be looked up (%u)", device, phandle, status);
        return status;
    }

    // The MAC itself cannot be its own PHY. It has no MDIO bus above it.
    if (phy->Index == mac->Index) {
        ERROR("Ethernet %u: phy-handle names the MAC itself", device);
        return OS_EINVALPARAMS;
    }

    if (!(phy->Flags & DEVICE_FIRMWARE_NODE_ENABLED)) {
        ERROR("Ethernet %u: the PHY %s that phy-handle names is disabled", device, phy->Name);
        return OS_ENOENT;
    }
    return OS_EOK;
}

// Tells whether the range of size bytes at offset lies inside the range of
// length bytes at zero, without overflow.
static int
__InsideRange(
    _In_ uint64_t length,
    _In_ uint64_t offset,
    _In_ uint64_t size)
{
    return size <= length && offset <= length - size;
}

// Checks an MDIO node between the MAC and the PHY: a child of the MAC with
// the compatible the driver expects, whose "reg" is an offset into the MAC's
// first register range.
static oserr_t
__SeparateMdio(
    _In_    uuid_t                          device,
    _In_    const DeviceFirmwareTree_t*     tree,
    _In_    const DeviceFirmwareTreeNode_t* mac,
    _In_    const EthernetFirmwareRules_t*  rules,
    _In_    uint32_t                        mdioIndex,
    _InOut_ EthernetFirmware_t*             firmware)
{
    DeviceFirmwareTreeNode_t mdio;
    uint64_t                 base;
    uint64_t                 size;
    uint64_t                 macBase;
    uint64_t                 macSize;
    int                      found = 0;
    oserr_t                  status;

    status = DeviceFirmwareTreeNodeAt(tree, mdioIndex, &mdio);
    if (status != OS_EOK) {
        ERROR("Ethernet %u: MDIO node %u could not be read (%u)", device, mdioIndex, status);
        return status;
    }

    // An MDIO controller elsewhere would need a connection to its driver.
    if (mdio.Parent != mac->Index) {
        WARNING("Ethernet %u: the PHY that phy-handle names sits below %s, which is not a child of the MAC",
                device, mdio.Name);
        return OS_ENOTSUPPORTED;
    }

    if (rules->MdioCompatible != NULL) {
        status = __HasCompatible(device, &mdio.Node, rules->MdioCompatible, &found);
        if (status != OS_EOK) {
            return status;
        }
    }
    if (!found) {
        WARNING("Ethernet %u: MDIO node %s compatible is not %s", device, mdio.Name,
                rules->MdioCompatible != NULL ? rules->MdioCompatible : "one this MAC has");
        return OS_ENOTSUPPORTED;
    }

    // __CheckNoDependencies logs the property it refuses.
    status = __CheckNoDependencies(device, &mdio);
    if (status != OS_EOK) {
        return status;
    }

    status = DeviceFirmwareNodeReg(&mdio.Node, 0, &base, &size);
    if (status != OS_EOK) {
        ERROR("Ethernet %u: MDIO node %s reg does not decode (%u)", device, mdio.Name, status);
        return status;
    }

    status = DeviceFirmwareNodeReg(&mac->Node, 0, &macBase, &macSize);
    if (status != OS_EOK) {
        ERROR("Ethernet %u: MAC reg does not decode (%u)", device, status);
        return status;
    }

    // The child's reg is an offset within the MAC's first register range.
    // Check that the full interval fits before converting it to 32 bits.
    if (!size || base > UINT32_MAX || size > UINT32_MAX || !__InsideRange(macSize, base, size)) {
        ERROR("Ethernet %u: MDIO node %s reg 0x%llx+0x%llx is not inside the MAC registers (0x%llx bytes)",
              device, mdio.Name, (unsigned long long)base, (unsigned long long)size,
              (unsigned long long)macSize);
        return OS_EINVALPARAMS;
    }

    firmware->MdioOffset = (uint32_t)base;
    firmware->MdioLength = (uint32_t)size;
    return OS_EOK;
}

// The PHY's "reg" is one MDIO address from 0 to 31. Clause 45 PHYs need a
// different management protocol and are not supported.
static oserr_t
__Mdio(
    _In_    uuid_t                          device,
    _In_    const DeviceFirmwareTree_t*     tree,
    _In_    const DeviceFirmwareTreeNode_t* mac,
    _In_    const DeviceFirmwareTreeNode_t* phy,
    _In_    const EthernetFirmwareRules_t*  rules,
    _InOut_ EthernetFirmware_t*             firmware)
{
    const uint8_t* reg;
    uint32_t       length = 0;
    int            clause45;
    oserr_t        status;

    if (phy->Node.ParentAddressCells != 1 || phy->Node.ParentSizeCells != 0) {
        ERROR("Ethernet %u: the MDIO bus of PHY %s has #address-cells %u and #size-cells %u, 1 and 0 are required",
              device, phy->Name, phy->Node.ParentAddressCells, phy->Node.ParentSizeCells);
        return OS_EINVALPARAMS;
    }

    reg = DeviceFirmwareNodeProperty(&phy->Node, "reg", &length);
    if (reg == NULL || length != 4) {
        ERROR("Ethernet %u: PHY %s reg is %u bytes, 4 are required", device, phy->Name, length);
        return OS_EINVALPARAMS;
    }

    if (DDKReadBe32(reg) > __PHY_MAX_ADDRESS) {
        ERROR("Ethernet %u: PHY %s reg (MDIO address %u) is above %u", device, phy->Name, DDKReadBe32(reg),
              __PHY_MAX_ADDRESS);
        return OS_EINVALPARAMS;
    }

    status = __HasCompatible(device, &phy->Node, "ethernet-phy-ieee802.3-c45", &clause45);
    if (status != OS_EOK) {
        return status;
    }
    if (clause45) {
        WARNING("Ethernet %u: PHY %s uses clause 45 (compatible), which is not supported", device, phy->Name);
        return OS_ENOTSUPPORTED;
    }

    // __CheckNoDependencies logs the property it refuses.
    status = __CheckNoDependencies(device, phy);
    if (status != OS_EOK) {
        return status;
    }

    firmware->PhyAddress = DDKReadBe32(reg);
    firmware->PhyNode = phy->Index;
    firmware->MdioNode = phy->Parent;
    firmware->MdioOffset = 0;
    firmware->MdioLength = 0;

    // A PHY directly below the MAC uses the MAC's own MDIO registers.
    if (phy->Parent == mac->Index) {
        return OS_EOK;
    }
    return __SeparateMdio(device, tree, mac, rules, phy->Parent, firmware);
}

// Both properties describe the same wiring. If both are present, their
// values must match. The value must be exactly one supported mode with its
// terminator.
static oserr_t
__Mode(
    _In_    uuid_t                      device,
    _In_    const DeviceFirmwareNode_t* mac,
    _InOut_ EthernetFirmware_t*         firmware)
{
    const uint8_t* value;
    const uint8_t* alternate;
    uint32_t       length = 0;
    uint32_t       alternateLength = 0;

    value = DeviceFirmwareNodeProperty(mac, "phy-mode", &length);
    alternate = DeviceFirmwareNodeProperty(mac, "phy-connection-type", &alternateLength);
    if (value == NULL) {
        value = alternate;
        length = alternateLength;
    }

    if (alternate != NULL && (length != alternateLength || memcmp(value, alternate, length))) {
        ERROR("Ethernet %u: phy-mode and phy-connection-type differ", device);
        return OS_EINVALPARAMS;
    }

    if (value == NULL) {
        ERROR("Ethernet %u: the MAC has no phy-mode or phy-connection-type", device);
        return OS_EINVALPARAMS;
    }

    if (length < 2 || value[length - 1] != 0) {
        ERROR("Ethernet %u: phy-mode is not a string (%u bytes)", device, length);
        return OS_EINVALPARAMS;
    }

    for (uint32_t i = 0; i < sizeof(g_phyModeNames) / sizeof(g_phyModeNames[0]); i++) {
        if (length == strlen(g_phyModeNames[i]) + 1 && !memcmp(value, g_phyModeNames[i], length)) {
            firmware->Mode = (enum EthernetPhyMode)(i + EthernetPhyModeMii);
            return OS_EOK;
        }
    }

    WARNING("Ethernet %u: phy-mode %s is not supported", device, (const char*)value);
    return OS_ENOTSUPPORTED;
}

// Takes the first usable station address. Zero placeholders and group
// (multicast) addresses are passed over, as neither can be a station address.
static oserr_t
__Mac(
    _In_    uuid_t                      device,
    _In_    const DeviceFirmwareNode_t* mac,
    _InOut_ EthernetFirmware_t*         firmware)
{
    for (uint32_t i = 0; i < sizeof(g_macAddressNames) / sizeof(g_macAddressNames[0]); i++) {
        const uint8_t* value;
        uint32_t       length;
        uint8_t        nonzero = 0;

        value = DeviceFirmwareNodeProperty(mac, g_macAddressNames[i], &length);
        if (value == NULL) {
            continue;
        }

        if (length != sizeof(firmware->Mac)) {
            ERROR("Ethernet %u: %s is %u bytes, %u are required", device, g_macAddressNames[i], length,
                  (uint32_t)sizeof(firmware->Mac));
            return OS_EINVALPARAMS;
        }

        for (uint32_t j = 0; j < length; j++) {
            nonzero |= value[j];
        }

        // Bit zero of the first byte marks a group address.
        if (nonzero && !(value[0] & 1)) {
            memcpy(firmware->Mac, value, sizeof(firmware->Mac));
            firmware->MacPresent = 1;
            return OS_EOK;
        }
    }
    return OS_EOK;
}

// Reads "max-speed". Absent means no limit (zero). The drivers support 10,
// 100 and 1000 Mbit/s.
static oserr_t
__Speed(
    _In_  uuid_t                      device,
    _In_  const DeviceFirmwareNode_t* node,
    _Out_ uint32_t*                   speed)
{
    oserr_t status;

    *speed = 0;
    status = __ReadOptionalU32(device, node, "max-speed", speed);
    if (status != OS_EOK) {
        return status;
    }

    if (*speed != 0 && *speed != 10 && *speed != 100 && *speed != 1000) {
        WARNING("Ethernet %u: max-speed %u is not 10, 100 or 1000", device, *speed);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

// Checks one reset line property and names its line for the GPIO line
// request: one entry, whose flags mark at most an active-low line.
static oserr_t
__ResetLine(
    _In_  uuid_t                      device,
    _In_  const DeviceFirmwareTree_t* tree,
    _In_  uint32_t                    nodeIndex,
    _In_  const char*                 property,
    _In_  const uint8_t*              value,
    _In_  uint32_t                    length,
    _Out_ EthernetReset_t*            reset)
{
    uint32_t flags;

    if (length != __RESET_ENTRY_SIZE) {
        WARNING("Ethernet %u: %s is %u bytes, one %u-byte entry is supported", device, property, length,
                __RESET_ENTRY_SIZE);
        return OS_ENOTSUPPORTED;
    }

    flags = DDKReadBe32(value + __RESET_FLAGS_OFFSET);
    if (flags & ~__RESET_ACTIVE_LOW) {
        WARNING("Ethernet %u: %s flags 0x%x are not supported", device, property, flags);
        return OS_ENOTSUPPORTED;
    }

    reset->Line = (DeviceGpioLine_t) {
        .Device = device,
        .Depth = tree->Depth,
        .NodeIndex = nodeIndex,
        .Property = property,
        .Entry = 0
    };
    return OS_EOK;
}

// Reads the reset times of the legacy MAC binding, in milliseconds, into
// reset in microseconds. The PHY must not give times of its own then.
static oserr_t
__LegacyTimes(
    _In_    uuid_t                      device,
    _In_    const DeviceFirmwareNode_t* mac,
    _InOut_ EthernetReset_t*            reset)
{
    uint32_t duration;
    oserr_t  status;

    if (reset->AssertUs || reset->DeassertUs) {
        WARNING("Ethernet %u: reset-assert-us and reset-deassert-us of the PHY cannot be used with "
                "phy-reset-gpios of the MAC", device);
        return OS_ENOTSUPPORTED;
    }

    // Check before multiplying, so the time in microseconds cannot wrap.
    duration = __LEGACY_DEFAULT_DURATION_MS;
    status = __ReadOptionalU32(device, mac, "phy-reset-duration", &duration);
    if (status != OS_EOK) {
        return OS_EINVALPARAMS;
    }
    if (duration > UINT32_MAX / __US_PER_MS) {
        ERROR("Ethernet %u: phy-reset-duration %u ms is too long", device, duration);
        return OS_EINVALPARAMS;
    }
    reset->AssertUs = duration * __US_PER_MS;

    duration = 0;
    status = __ReadOptionalU32(device, mac, "phy-reset-post-delay", &duration);
    if (status != OS_EOK) {
        return OS_EINVALPARAMS;
    }
    if (duration > UINT32_MAX / __US_PER_MS) {
        ERROR("Ethernet %u: phy-reset-post-delay %u ms is too long", device, duration);
        return OS_EINVALPARAMS;
    }
    reset->DeassertUs = duration * __US_PER_MS;
    return OS_EOK;
}

// The reset line first, then the times of the PHY binding, then those of the
// legacy MAC binding, which must not be mixed with the PHY ones. Newer
// bindings put the line on the PHY, older ones on the MAC. At most one
// description is accepted, even if both name the same line.
static oserr_t
__Reset(
    _In_  uuid_t                          device,
    _In_  const DeviceFirmwareTree_t*     tree,
    _In_  const DeviceFirmwareTreeNode_t* mac,
    _In_  const DeviceFirmwareTreeNode_t* phy,
    _Out_ EthernetReset_t*                reset)
{
    const uint8_t* line;
    const uint8_t* legacy;
    uint32_t       length;
    uint32_t       legacyLength;
    oserr_t        status;

    memset(reset, 0, sizeof(EthernetReset_t));
    reset->Source = EthernetResetNone;

    line = DeviceFirmwareNodeProperty(&phy->Node, "reset-gpios", &length);
    legacy = DeviceFirmwareNodeProperty(&mac->Node, "phy-reset-gpios", &legacyLength);
    if (line != NULL && legacy != NULL) {
        WARNING("Ethernet %u: both reset-gpios of the PHY and phy-reset-gpios of the MAC name a reset line",
                device);
        return OS_ENOTSUPPORTED;
    }

    if (line != NULL) {
        status = __ResetLine(device, tree, phy->Index, "reset-gpios", line, length, reset);
        if (status != OS_EOK) {
            return status;
        }
        reset->Source = EthernetResetPhyNode;
    } else if (legacy != NULL) {
        status = __ResetLine(device, tree, mac->Index, "phy-reset-gpios", legacy, legacyLength, reset);
        if (status != OS_EOK) {
            return status;
        }
        reset->Source = EthernetResetMacNode;
    }

    // All times are kept in microseconds, so the pulse does not need to know
    // which binding supplied them.
    status = __ReadOptionalU32(device, &phy->Node, "reset-assert-us", &reset->AssertUs);
    if (status != OS_EOK) {
        return status;
    }

    status = __ReadOptionalU32(device, &phy->Node, "reset-deassert-us", &reset->DeassertUs);
    if (status != OS_EOK) {
        return status;
    }

    if (legacy != NULL) {
        return __LegacyTimes(device, &mac->Node, reset);
    }
    return OS_EOK;
}

// Steps, in the order the deviced decoder used:
// 1. The link: a PHY on MDIO, no fixed or managed link.
// 2. The PHY that phy-handle names, inside the node set.
// 3. The MDIO bus and address of the PHY.
// 4. The wiring, the MAC address and the speed limits of MAC and PHY.
// 5. The reset line and its times.
// The answer is copied out only when every step succeeded.
oserr_t
EthernetFirmwareDecode(
    _In_  uuid_t                         device,
    _In_  const DeviceFirmwareTree_t*    tree,
    _In_  const EthernetFirmwareRules_t* rules,
    _Out_ EthernetFirmware_t*            firmware)
{
    DeviceFirmwareTreeNode_t mac;
    DeviceFirmwareTreeNode_t phy;
    EthernetFirmware_t       result = { 0 };
    uint32_t                 speed;
    oserr_t                  status;

    if (tree == NULL || rules == NULL || firmware == NULL) {
        ERROR("Ethernet %u: missing tree %p, rules %p or answer %p", device, tree, rules, firmware);
        return OS_EINVALPARAMS;
    }

    status = DeviceFirmwareTreeNodeAt(tree, 0, &mac);
    if (status != OS_EOK) {
        ERROR("Ethernet %u: the MAC node could not be read (%u)", device, status);
        return status;
    }

    status = __CheckLink(device, &mac);
    if (status != OS_EOK) {
        return status;
    }

    status = __FindPhy(device, tree, &mac, &phy);
    if (status != OS_EOK) {
        return status;
    }

    status = __Mdio(device, tree, &mac, &phy, rules, &result);
    if (status != OS_EOK) {
        return status;
    }

    status = __Mode(device, &mac.Node, &result);
    if (status != OS_EOK) {
        return status;
    }

    status = __Mac(device, &mac.Node, &result);
    if (status != OS_EOK) {
        return status;
    }

    status = __Speed(device, &mac.Node, &result.MaxSpeed);
    if (status != OS_EOK) {
        return status;
    }

    status = __Speed(device, &phy.Node, &speed);
    if (status != OS_EOK) {
        return status;
    }

    // The lower nonzero limit of MAC and PHY. Negotiation must respect both.
    if (speed && (!result.MaxSpeed || speed < result.MaxSpeed)) {
        result.MaxSpeed = speed;
    }

    status = __Reset(device, tree, &mac, &phy, &result.Reset);
    if (status != OS_EOK) {
        return status;
    }

    *firmware = result;
    return OS_EOK;
}

oserr_t
EthernetFirmwareRead(
    _In_  uuid_t                         device,
    _In_  const EthernetFirmwareRules_t* rules,
    _Out_ EthernetFirmware_t*            firmware)
{
    DeviceFirmwareTree_t tree;
    oserr_t              status;

    if (rules == NULL || firmware == NULL) {
        ERROR("Ethernet %u: missing rules %p or answer %p", device, rules, firmware);
        return OS_EINVALPARAMS;
    }

    status = DeviceFirmwareTreeRead(device, rules->Depth, &tree);
    if (status != OS_EOK) {
        ERROR("Ethernet %u: reading the firmware nodes down to %u levels failed (%u)", device, rules->Depth,
              status);
        return status;
    }

    // EthernetFirmwareDecode logs its own refusals. Nothing in the answer
    // points into the tree.
    status = EthernetFirmwareDecode(device, &tree, rules, firmware);
    DeviceFirmwareTreeDestroy(&tree);
    return status;
}

/**
 * MollenOS
 *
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
 */

#include <firmware/bindings/ethernet.h>
#include <firmware/tree/decode-log.h>
#include <ddk/utils.h>
#include <string.h>

struct __EthernetChildren {
    uint32_t MacNode;
    int      FixedLink;
};

static void
__EthernetInspectChild(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ void*                      context)
{
    struct __EthernetChildren* children = context;

    // A fixed-link must be directly below this MAC. The visitor also reaches
    // deeper nodes, whose fixed-link descriptions belong to other devices.
    if (depth > 0 && nodes[depth - 1].NodeOffset == children->MacNode &&
        !strcmp(nodes[depth].Name, "fixed-link")) {
        children->FixedLink = 1;
    }
}

static oserr_t
__EthernetOptionalScalar(
    _In_  const struct FdtNode* node,
    _In_  const char*           name,
    _Out_ uint32_t*             value)
{
    oserr_t status;

    // The caller must set the default value before calling. Keep it if the
    // property is absent, which is a normal answer. Invalid property data
    // still returns an error.
    status = FdtScalar(node, name, value);
    if (status == OS_ENOENT) {
        return OS_EOK;
    }

    if (status != OS_EOK) {
        FDT_DECODE_ERROR("__EthernetOptionalScalar: node %u property %s does not decode (%u)",
            node->NodeOffset, name, status);
        return status;
    }
    return OS_EOK;
}

static oserr_t
__EthernetSpeed(
    _In_  const struct FdtNode* node,
    _Out_ uint32_t*             speed)
{
    oserr_t status;

    status = FdtScalar(node, "max-speed", speed);
    if (status == OS_ENOENT) {
        // Zero in the caller's configuration means no firmware speed limit.
        return OS_EOK;
    }

    if (status != OS_EOK) {
        FDT_DECODE_ERROR("__EthernetSpeed: node %u max-speed does not decode (%u)", node->NodeOffset, status);
        return status;
    }

    // This configuration supports 10, 100 and 1000 Mbit/s. Reject other speeds.
    if (*speed != 10 && *speed != 100 && *speed != 1000) {
        FDT_DECODE_WARNING("__EthernetSpeed: node %u max-speed %u is not 10, 100 or 1000",
            node->NodeOffset, *speed);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

static oserr_t
__EthernetMode(
    _In_  const struct FdtNode* node,
    _Out_ uint32_t*             mode)
{
    static const char* const names[] = {
        "mii", "gmii", "rmii", "rgmii", "rgmii-id", "rgmii-rxid", "rgmii-txid"
    };

    const uint8_t* value;
    const uint8_t* alternate;
    uint32_t       length;
    uint32_t       alternateLength;

    // Both properties describe the same wiring. If both are present, their
    // values must match before we can use the configuration.
    value = FdtProperty(node, "phy-mode", &length);
    if (value == NULL) {
        value = FdtProperty(node, "phy-connection-type", &length);
    }

    alternate = FdtProperty(node, "phy-connection-type", &alternateLength);
    if (alternate != NULL && value != NULL) {
        if (length != alternateLength || memcmp(value, alternate, length)) {
            FDT_DECODE_ERROR("__EthernetMode: node %u phy-mode and phy-connection-type differ",
                node->NodeOffset);
            return OS_EINVALPARAMS;
        }
    }

    if (value == NULL) {
        FDT_DECODE_ERROR("__EthernetMode: node %u has no phy-mode or phy-connection-type", node->NodeOffset);
        return OS_EINVALPARAMS;
    }

    if (length < 2 || value[length - 1] != 0) {
        FDT_DECODE_ERROR("__EthernetMode: node %u PHY mode is not a string (%u bytes)",
            node->NodeOffset, length);
        return OS_EINVALPARAMS;
    }

    // The property must contain exactly one supported mode, including its
    // terminator. A matching prefix followed by another string is invalid.
    // This table follows the public enum order, starting at DeviceEthernetMii.
    for (size_t i = 0; i < SIZEOF_ARRAY(names); i++) {
        if (length == strlen(names[i]) + 1 && !memcmp(value, names[i], length)) {
            *mode = (uint32_t)i + DeviceEthernetMii;
            return OS_EOK;
        }
    }

    FDT_DECODE_WARNING("__EthernetMode: node %u PHY mode %s is not supported",
        node->NodeOffset, (const char*)value);
    return OS_ENOTSUPPORTED;
}

static oserr_t
__EthernetMac(
    _In_    const struct FdtNode*               node,
    _InOut_ struct DeviceEthernetConfiguration* config)
{
    static const char* const names[] = { "mac-address", "local-mac-address", "address" };
    
    uint32_t length;
    uint8_t  nonzero;

    // Try the firmware address before the board default. Skip zero placeholders
    // and multicast addresses, since neither can be used as a station address.
    for (unsigned int i = 0; i < SIZEOF_ARRAY(names); i++) {
        const uint8_t* value = FdtProperty(node, names[i], &length);
        if (value == NULL) {
            continue;
        }

        if (length != sizeof(config->Mac)) {
            FDT_DECODE_ERROR("__EthernetMac: node %u %s is %u bytes, %u are required",
                node->NodeOffset, names[i], length, (uint32_t)sizeof(config->Mac));
            return OS_EINVALPARAMS;
        }
        
        // A station address must be nonzero with bit zero of the first byte
        // clear. That bit indicates a multicast address.
        nonzero = 0;
        for (unsigned int j = 0; j < length; j++) {
            nonzero |= value[j];
        }

        if (nonzero && !(value[0] & 1)) {
            memcpy(config->Mac, value, sizeof(config->Mac));
            config->MacPresent = 1;
            break;
        }
    }
    return OS_EOK;
}

// Decodes one reset line reference: a GPIO controller with two GPIO cells,
// a pin and a flags cell with at most the polarity flag. Fills the GPIO
// fields of reset, which may be partly set on failure.
static oserr_t
__EthernetResetLine(
    _In_  const struct FdtTree*       tree,
    _In_  const struct FdtNode*       mac,
    _In_  const uint8_t*              line,
    _In_  uint32_t                    length,
    _Out_ struct DeviceEthernetReset* reset)
{
    struct FdtResources gpio;
    uint32_t            propertyLength;
    uint32_t            cells;
    oserr_t             status;

    // Support exactly one controller reference, pin number and flag cell.
    // Other GPIO encodings need controller-specific decoding before use.
    if (length != 12) {
        FDT_DECODE_WARNING("__EthernetResetLine: MAC node %u reset line is %u bytes, one 12-byte entry "
            "is supported", mac->NodeOffset, length);
        return OS_ENOTSUPPORTED;
    }

    status = FdtFindResources(tree, FdtReadBe32(line), &gpio);
    if (status != OS_EOK) {
        FDT_DECODE_ERROR("__EthernetResetLine: MAC node %u reset controller 0x%x could not be found (%u)",
            mac->NodeOffset, FdtReadBe32(line), status);
        return status;
    }

    status = FdtScalar(&gpio.View, "#gpio-cells", &cells);
    if (status != OS_EOK) {
        FDT_DECODE_ERROR("__EthernetResetLine: reset controller %u #gpio-cells does not decode (%u)",
            gpio.NodeOffset, status);
        return OS_ENOTSUPPORTED;
    }

    if (cells != 2) {
        FDT_DECODE_WARNING("__EthernetResetLine: reset controller %u uses %u GPIO cells, 2 are supported",
            gpio.NodeOffset, cells);
        return OS_ENOTSUPPORTED;
    }

    if (FdtProperty(&gpio.View, "gpio-controller", &propertyLength) == NULL) {
        FDT_DECODE_ERROR("__EthernetResetLine: reset controller %u is not a GPIO controller", gpio.NodeOffset);
        return OS_ENOTSUPPORTED;
    }
    // Save the validated controller's node offset for setup. GpioPresent
    // distinguishes an absent reset line from GPIO pin zero.
    reset->GpioPresent = 1;
    reset->Controller = gpio.NodeOffset;
    reset->Pin = FdtReadBe32(line + 4);
    reset->Flags = FdtReadBe32(line + 8);
    // Only the polarity flag is supported. Reject settings such as
    // open-drain, since they change how the reset line must be driven.
    if (reset->Flags & ~1U) {
        FDT_DECODE_WARNING("__EthernetResetLine: MAC node %u reset line flags 0x%x are not supported",
            mac->NodeOffset, reset->Flags);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

// Reads the reset timings of the legacy MAC binding, in milliseconds, into
// reset in microseconds. The PHY must not give timings of its own then.
static oserr_t
__EthernetLegacyTimings(
    _In_    const struct FdtNode*       mac,
    _In_    const struct FdtNode*       phy,
    _InOut_ struct DeviceEthernetReset* reset)
{
    uint32_t duration = 0;
    oserr_t  status;

    // The legacy reset line requires timings from the MAC binding only.
    if (reset->AssertUs || reset->DeassertUs) {
        FDT_DECODE_WARNING("__EthernetLegacyTimings: PHY node %u timings cannot be used with the MAC node %u "
            "reset line", phy->NodeOffset, mac->NodeOffset);
        return OS_ENOTSUPPORTED;
    }

    // The MAC binding uses milliseconds and defaults to a 1 ms pulse.
    // Check before multiplying so the exported duration cannot wrap.
    // __EthernetOptionalScalar logs a decode failure.
    duration = 1;
    status = __EthernetOptionalScalar(mac, "phy-reset-duration", &duration);
    if (status != OS_EOK) {
        return OS_EINVALPARAMS;
    }

    if (duration > UINT32_MAX / 1000) {
        FDT_DECODE_ERROR("__EthernetLegacyTimings: MAC node %u phy-reset-duration %u ms is too long",
            mac->NodeOffset, duration);
        return OS_EINVALPARAMS;
    }

    reset->AssertUs = duration * 1000;
    duration = 0;

    status = __EthernetOptionalScalar(mac, "phy-reset-post-delay", &duration);
    if (status != OS_EOK) {
        return OS_EINVALPARAMS;
    }

    if (duration > UINT32_MAX / 1000) {
        FDT_DECODE_ERROR("__EthernetLegacyTimings: MAC node %u phy-reset-post-delay %u ms is too long",
            mac->NodeOffset, duration);
        return OS_EINVALPARAMS;
    }

    reset->DeassertUs = duration * 1000;
    return OS_EOK;
}

static oserr_t
__EthernetReset(
    _In_  const struct FdtTree*       tree,
    _In_  const struct FdtNode*       mac,
    _In_  const struct FdtNode*       phy,
    _Out_ struct DeviceEthernetReset* reset)
{
    const uint8_t* line;
    const uint8_t* legacy;
    uint32_t       length;
    uint32_t       legacyLength;
    oserr_t        status;

    // The reset line first, then the timings of the PHY binding, then those of
    // the legacy MAC binding, which must not be mixed with the PHY ones.
    // New bindings put reset on the PHY. Older bindings put it on the MAC.
    // Accept at most one description, even if both properties name the same line.
    line = FdtProperty(phy, "reset-gpios", &length);
    legacy = FdtProperty(mac, "phy-reset-gpios", &legacyLength);
    if (line != NULL && legacy != NULL) {
        FDT_DECODE_WARNING("__EthernetReset: PHY node %u and MAC node %u both describe a reset line",
            phy->NodeOffset, mac->NodeOffset);
        return OS_ENOTSUPPORTED;
    }

    if (legacy != NULL) {
        line = legacy;
        length = legacyLength;
    }

    if (line != NULL) {
        status = __EthernetResetLine(tree, mac, line, length, reset);
        if (status != OS_EOK) {
            return status;
        }
    }

    // Return all timings in microseconds so the reset code can use them
    // without checking which firmware binding supplied them.
    status = __EthernetOptionalScalar(phy, "reset-assert-us", &reset->AssertUs);
    if (status != OS_EOK) {
        return status;
    }

    status = __EthernetOptionalScalar(phy, "reset-deassert-us", &reset->DeassertUs);
    if (status != OS_EOK) {
        return status;
    }

    if (legacy != NULL) {
        status = __EthernetLegacyTimings(mac, phy, reset);
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

static oserr_t
__EthernetMdio(
    _In_    const struct FdtTree*               tree,
    _In_    const struct FdtResources*          mac,
    _In_    const struct FdtResources*          phy,
    _InOut_ struct DeviceEthernetConfiguration* config)
{
    const struct FdtResources* mdio;
    const struct FdtResources* parent;
    uint64_t                   base;
    uint64_t                   size;
    uint64_t                   macBase;
    uint64_t                   macSize;
    oserr_t                    status;

    // The PHY's reg property must contain one MDIO address from 0 to 31.
    // Clause 45 PHYs require a different management protocol and are unsupported.
    mdio = FdtTreeParent(tree, phy->NodeOffset);
    if (mdio == NULL) {
        FDT_DECODE_ERROR("__EthernetMdio: PHY node %u has no parent bus", phy->NodeOffset);
        return OS_EINVALPARAMS;
    }

    if (mdio->AddressCells != 1 || mdio->SizeCells != 0) {
        FDT_DECODE_ERROR("__EthernetMdio: MDIO node %u uses %u address and %u size cells, 1 and 0 are required",
            mdio->NodeOffset, mdio->AddressCells, mdio->SizeCells);
        return OS_EINVALPARAMS;
    }

    if (phy->RegLength != 4) {
        FDT_DECODE_ERROR("__EthernetMdio: PHY node %u reg is %u bytes, 4 are required",
            phy->NodeOffset, phy->RegLength);
        return OS_EINVALPARAMS;
    }

    if (FdtReadBe32(phy->Reg) > 31) {
        FDT_DECODE_ERROR("__EthernetMdio: PHY node %u MDIO address %u is above 31",
            phy->NodeOffset, FdtReadBe32(phy->Reg));
        return OS_EINVALPARAMS;
    }

    if (FdtCompatible(&phy->View, "ethernet-phy-ieee802.3-c45")) {
        FDT_DECODE_WARNING("__EthernetMdio: PHY node %u uses clause 45, which is not supported", phy->NodeOffset);
        return OS_ENOTSUPPORTED;
    }

    config->PhyAddress = FdtReadBe32(phy->Reg);
    config->PhyNode = phy->NodeOffset;
    config->MdioNode = mdio->NodeOffset;
    if (mdio->NodeOffset == mac->NodeOffset) {
        // PHYs directly below the MAC use its integrated MDIO registers.
        // The zero-initialized offset and length describe that layout.
        return OS_EOK;
    }

    // A separate MDIO node must be a GENET child. An external controller
    // would need a connection to its driver.
    parent = FdtTreeParent(tree, mdio->NodeOffset);
    if (parent != mac) {
        FDT_DECODE_WARNING("__EthernetMdio: MDIO node %u is not a child of MAC node %u",
            mdio->NodeOffset, mac->NodeOffset);
        return OS_ENOTSUPPORTED;
    }

    if (!FdtCompatible(&mdio->View, "brcm,genet-mdio-v5")) {
        FDT_DECODE_WARNING("__EthernetMdio: MDIO node %u is not brcm,genet-mdio-v5", mdio->NodeOffset);
        return OS_ENOTSUPPORTED;
    }

    status = FdtRawRegister(mdio, 0, &base, &size);
    if (status != OS_EOK) {
        FDT_DECODE_ERROR("__EthernetMdio: MDIO node %u reg does not decode (%u)", mdio->NodeOffset, status);
        return status;
    }

    status = FdtRawRegister(mac, 0, &macBase, &macSize);
    if (status != OS_EOK) {
        FDT_DECODE_ERROR("__EthernetMdio: MAC node %u reg does not decode (%u)", mac->NodeOffset, status);
        return status;
    }

    // The child's reg is an offset within the MAC's first register range.
    // Check that the full interval fits before converting it to 32 bits.
    if (!size || base > UINT32_MAX || size > UINT32_MAX ||
        !FdtContainsRange(0, macSize, base, size)) {
        FDT_DECODE_ERROR("__EthernetMdio: MDIO node %u range 0x%llx+0x%llx is not inside the MAC registers "
            "(0x%llx bytes)", mdio->NodeOffset, (unsigned long long)base, (unsigned long long)size,
            (unsigned long long)macSize);
        return OS_EINVALPARAMS;
    }

    config->MdioOffset = (uint32_t)base;
    config->MdioLength = (uint32_t)size;
    return OS_EOK;
}

// Checks that the MAC is a supported controller that reaches its PHY through
// MDIO. Fixed links and managed in-band links need different setup.
static oserr_t
__EthernetCheckLink(
    _In_ const struct FdtTree*      tree,
    _In_ uint32_t                   node,
    _In_ const struct FdtResources* mac)
{
    struct __EthernetChildren children = { .MacNode = node };
    uint32_t                  length;
    oserr_t                   status;

    if (!FdtCompatible(&mac->View, "brcm,bcm2711-genet-v5") &&
        !FdtCompatible(&mac->View, "raspberrypi,rp1-gem")) {
        FDT_DECODE_WARNING("__EthernetCheckLink: node %u is not a supported Ethernet controller", node);
        return OS_ENOTSUPPORTED;
    }

    // This path requires a PHY reached through MDIO. Fixed links and managed
    // in-band links need different setup. Check both fixed-link binding forms:
    // an older property on the MAC and a newer child node.
    if (FdtProperty(&mac->View, "fixed-link", &length) != NULL) {
        FDT_DECODE_WARNING("__EthernetCheckLink: node %u uses a fixed link, which is not supported", node);
        return OS_ENOTSUPPORTED;
    }

    if (FdtProperty(&mac->View, "managed", &length) != NULL) {
        FDT_DECODE_WARNING("__EthernetCheckLink: node %u uses a managed link, which is not supported", node);
        return OS_ENOTSUPPORTED;
    }

    status = FdtVisitSubtree(tree, node, __EthernetInspectChild, &children);
    if (status != OS_EOK) {
        FDT_DECODE_ERROR("__EthernetCheckLink: node %u children could not be visited (%u)", node, status);
        return status;
    }

    if (children.FixedLink) {
        FDT_DECODE_WARNING("__EthernetCheckLink: node %u has a fixed-link child, which is not supported",
            node);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

// Finds the PHY node that the MAC's phy-handle names.
static oserr_t
__EthernetFindPhy(
    _In_  const struct FdtTree*      tree,
    _In_  uint32_t                   node,
    _In_  const struct FdtResources* mac,
    _Out_ struct FdtResources*       phy)
{
    uint32_t phandle;
    oserr_t  status;

    // Resolve the referenced PHY before copying optional settings. Its parent
    // determines whether MDIO is integrated or uses a separate register block.
    status = FdtScalar(&mac->View, "phy-handle", &phandle);
    if (status != OS_EOK) {
        FDT_DECODE_ERROR("__EthernetFindPhy: node %u phy-handle does not decode (%u)", node, status);
        return status;
    }

    status = FdtFindResources(tree, phandle, phy);
    if (status != OS_EOK) {
        FDT_DECODE_ERROR("__EthernetFindPhy: node %u PHY 0x%x could not be found (%u)",
            node, phandle, status);
        return status;
    }
    return OS_EOK;
}

oserr_t
FdtEthernetConfiguration(
    _In_  const struct FdtTree*                tree,
    _In_  uint32_t                             node,
    _Out_ struct DeviceEthernetConfiguration* configuration)
{
    const struct FdtResources*         mac = FdtTreeNode(tree, node);
    struct FdtResources                phy;
    struct DeviceEthernetConfiguration config = { .Version = 1 };
    uint32_t                           speed = 0;
    oserr_t                            status;

    if (mac == NULL) {
        FDT_DECODE_ERROR("FdtEthernetConfiguration: node %u is not in the device tree", node);
        return OS_ENOENT;
    }

    // A disabled MAC is a normal answer. Firmware turned the port off.
    if (mac->Disabled || mac->ParentDisabled) {
        TRACE("FdtEthernetConfiguration: node %u is disabled", node);
        return OS_ENOENT;
    }

    if (mac->Malformed || mac->ParentMalformed) {
        FDT_DECODE_ERROR("FdtEthernetConfiguration: node %u or a parent node is malformed", node);
        return OS_EINVALPARAMS;
    }

    // Check the MAC and its link type, then find the PHY, then decode the
    // MDIO bus, the mode, the address, the speed limits and the reset line.
    // config is copied out only when every step succeeded.
    status = __EthernetCheckLink(tree, node, mac);
    if (status != OS_EOK) {
        return status;
    }


    status = __EthernetFindPhy(tree, node, mac, &phy);
    if (status != OS_EOK) {
        return status;
    }

    status = __EthernetMdio(tree, mac, &phy, &config);
    if (status != OS_EOK) {
        return status;
    }

    status = __EthernetMode(&mac->View, &config.Mode);
    if (status != OS_EOK) {
        return status;
    }

    status = __EthernetMac(&mac->View, &config);
    if (status != OS_EOK) {
        return status;
    }

    status = __EthernetSpeed(&mac->View, &config.MaxSpeed);
    if (status != OS_EOK) {
        return status;
    }

    status = __EthernetSpeed(&phy.View, &speed);
    if (status != OS_EOK) {
        return status;
    }

    // Use the lower nonzero speed limit from the MAC and PHY bindings.
    // Link negotiation must respect both limits.
    if (speed && (!config.MaxSpeed || speed < config.MaxSpeed)) {
        config.MaxSpeed = speed;
    }

    status = __EthernetReset(tree, &mac->View, &phy.View, &config.Reset);
    if (status != OS_EOK) {
        return status;
    }

    // All fields must pass validation before updating the caller's configuration.
    // On failure, leave the previous configuration unchanged.
    *configuration = config;
    return OS_EOK;
}

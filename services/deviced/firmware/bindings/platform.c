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

#include <firmware/bindings/platform.h>
#include <firmware/bindings/interrupt.h>
#include <os/syslog.h>
#include <string.h>

// The page size of the rule for a grown register range, see __BoardRangeLength.
#define __RANGE_PAGE_SIZE 0x1000ULL

// Finds entry index of the "reg-names" list of a node. Returns NULL when the
// node has no list or the list has no such entry.
static const char*
__RegisterName(
    _In_ const struct FdtResources* node,
    _In_ uint32_t                   index)
{
    const char* names;
    uint32_t    length;
    uint32_t    offset = 0;

    names = (const char*)FdtProperty(&node->View, "reg-names", &length);
    if (names == NULL || length == 0 || names[length - 1] != '\0') {
        return NULL;
    }

    while (offset < length) {
        if (index == 0) {
            return names + offset;
        }
        offset += (uint32_t)strlen(names + offset) + 1;
        index--;
    }
    return NULL;
}

// Returns the length to publish for register range index of a node: the
// tree's length, or the longer one the board code asks for
// (g_fdtPlatformBoardHooks). A grown range keeps its base and must end in the
// 4 KiB page in which the tree's range ends. Anything else is refused and
// logged, and the tree's length is used. base and length are the tree's
// values, before translation.
static uint64_t
__BoardRangeLength(
    _In_ const struct FdtResources* node,
    _In_ uint32_t                   index,
    _In_ uint64_t                   base,
    _In_ uint64_t                   length)
{
    const char* name = __RegisterName(node, index);
    uint64_t    minimum;

    if (name == NULL) {
        return length;
    }

    minimum = g_fdtPlatformBoardHooks.MinimumRangeLength(&node->View, name);
    if (minimum <= length) {
        return length;
    }

    if (minimum - 1 > UINT64_MAX - base ||
        (base + length - 1) / __RANGE_PAGE_SIZE != (base + minimum - 1) / __RANGE_PAGE_SIZE) {
        ERROR("__BoardRangeLength: node %u range %s at 0x%llx would grow from 0x%llx to 0x%llx bytes, "
              "past the page it ends in, the tree's length is used (%u)",
              node->NodeOffset, name, (unsigned long long)base, (unsigned long long)length,
              (unsigned long long)minimum, OS_EINVALPARAMS);
        return length;
    }

    TRACE("__BoardRangeLength: node %u range %s grows from 0x%llx to 0x%llx bytes",
          node->NodeOffset, name, (unsigned long long)length, (unsigned long long)minimum);
    return minimum;
}

static oserr_t
__ReadPlatformRegisters(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ PlatformDevice_t*          device)
{
    const struct FdtResources* node = &nodes[depth];
    uint32_t                   stride;

    if (node->Reg == NULL) {
        return OS_EOK;
    }

    // Each address and size must fit in the 64-bit values decoded below.
    if (!node->ParentAddressCells || node->ParentAddressCells > 2) {
        ERROR("__ReadPlatformRegisters: node %u has unsupported parent address cell count %u (%u)",
            node->NodeOffset, node->ParentAddressCells, OS_ENOTSUPPORTED);
        return OS_ENOTSUPPORTED;
    }
    
    if (!node->ParentSizeCells || node->ParentSizeCells > 2) {
        ERROR("__ReadPlatformRegisters: node %u has unsupported parent size cell count %u (%u)",
            node->NodeOffset, node->ParentSizeCells, OS_ENOTSUPPORTED);
        return OS_ENOTSUPPORTED;
    }

    stride = (node->ParentAddressCells + node->ParentSizeCells) * 4;
    if (!node->RegLength || node->RegLength % stride) {
        ERROR("__ReadPlatformRegisters: node %u has invalid reg length %u (%u)",
            node->NodeOffset, node->RegLength, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }
    
    device->RegisterCount = node->RegLength / stride;
    if (device->RegisterCount > PLATFORM_DEVICE_MAX_REGISTERS) {
        ERROR("__ReadPlatformRegisters: node %u has %u registers, limit is %u (%u)",
            node->NodeOffset, device->RegisterCount,
            (uint32_t)PLATFORM_DEVICE_MAX_REGISTERS, OS_ENOTSUPPORTED);
        return OS_ENOTSUPPORTED;
    }

    for (unsigned int i = 0; i < device->RegisterCount; i++) {
        uint64_t base;
        uint64_t length;
        oserr_t  status = FdtRawRegister(node, i, &base, &length);
        if (status != OS_EOK) {
            ERROR("__ReadPlatformRegisters: node %u register %u could not be decoded (%u)",
                node->NodeOffset, i, status);
            return status;
        }
        
        if (!length || length - 1 > UINT64_MAX - base) {
            ERROR("__ReadPlatformRegisters: node %u register %u has invalid extent (%u)",
                node->NodeOffset, i, OS_EINVALPARAMS);
            return OS_EINVALPARAMS;
        }

        // A board may know that the tree gives a range too short.
        length = __BoardRangeLength(node, i, base, length);
        
        if (!FdtTranslateAddress(nodes, depth - 1, length, &base, 0)) {
            ERROR("__ReadPlatformRegisters: node %u register %u address could not be "
                "translated (%u)",
                node->NodeOffset, i, OS_ENOTSUPPORTED);
            return OS_ENOTSUPPORTED;
        }
        
        device->Registers[i].Base = base;
        device->Registers[i].Length = length;
    }

    return OS_EOK;
}

// Each Broadcom L2 interrupt controller bank has one 32-bit status/mask word
// and uses a single cell naming bit 0..31 (brcm,l2-intc.yaml).
#define __BRCM_L2_INTERRUPT_COUNT 32U

static int
__BrcmL2Trigger(
    _In_  const struct FdtResources* resources,
    _Out_ uint32_t*                  trigger)
{
    // Check the level-high variants first, as bcm2711-l2-intc nodes also list
    // the generic brcm,l2-intc name. Linux's irq-brcmstb-l2.c drives bcm7271
    // banks as level interrupts. The Raspberry Pi kernel tree drives bcm2711
    // banks as level interrupts too, and so does Vali's kernel
    // (kernel/arch/aarch64/rpi/brcm-l2-firmware.c). Mainline Linux has no
    // entry for bcm2711 and drives it as brcm,l2-intc, with edge interrupts.
    if (FdtCompatible(&resources->View, "brcm,bcm7271-l2-intc") ||
        FdtCompatible(&resources->View, "brcm,bcm2711-l2-intc")) {
        *trigger = FdtGicTriggerLevelHigh;
        return 1;
    }

    if (FdtCompatible(&resources->View, "brcm,l2-intc") ||
        FdtCompatible(&resources->View, "brcm,hif-spi-l2-intc") ||
        FdtCompatible(&resources->View, "brcm,upg-aux-aon-l2-intc")) {
        *trigger = FdtGicTriggerRisingEdge;
        return 1;
    }
    return 0;
}

static oserr_t
__ReadPlatformInterrupt(
    _In_  const struct FdtResources* node,
    _In_  const struct FdtResources* resources,
    _In_  const uint8_t*             arguments,
    _Out_ struct PlatformInterrupt*  entry)
{
    struct FdtInterrupt interrupt;
    uint32_t            line;
    uint32_t            trigger;
    oserr_t             status;

    if (!resources->IsInterruptController) {
        ERROR("__ReadPlatformInterrupt: node %u interrupt target %u is not an "
            "interrupt controller (%u)",
            node->NodeOffset, resources->NodeOffset, OS_ENOTSUPPORTED);
        return OS_ENOTSUPPORTED;
    }

    if (__BrcmL2Trigger(resources, &trigger)) {
        if (resources->InterruptCells != 1) {
            ERROR("__ReadPlatformInterrupt: node %u L2 controller %u has cell count %u, expected 1 (%u)",
                node->NodeOffset, resources->NodeOffset, resources->InterruptCells, OS_ENOTSUPPORTED);
            return OS_ENOTSUPPORTED;
        }

        line = FdtReadBe32(arguments);
        if (line >= __BRCM_L2_INTERRUPT_COUNT) {
            ERROR("__ReadPlatformInterrupt: node %u L2 controller %u line %u exceeds %u (%u)",
                node->NodeOffset, resources->NodeOffset, line, __BRCM_L2_INTERRUPT_COUNT - 1U, OS_ENOTSUPPORTED);
            return OS_ENOTSUPPORTED;
        }

        *entry = (struct PlatformInterrupt) {
            .Controller = resources->Phandle,
            .Number = line,
            .Type = trigger
        };
        return OS_EOK;
    }

    status = FdtGicInterrupt(resources, arguments, &interrupt);
    if (status != OS_EOK) {
        ERROR("__ReadPlatformInterrupt: node %u interrupt controller %u is unsupported (%u)",
            node->NodeOffset, resources->NodeOffset, status);
        return status;
    }

    trigger = FdtReadBe32(arguments + 8);
    // A platform device may use a rising-edge or a level-high interrupt.
    if (trigger != FdtGicTriggerRisingEdge && trigger != FdtGicTriggerLevelHigh) {
        ERROR("__ReadPlatformInterrupt: node %u interrupt controller %u has "
            "unsupported trigger %u (%u)",
            node->NodeOffset, resources->NodeOffset, trigger, OS_ENOTSUPPORTED);
        return OS_ENOTSUPPORTED;
    }

    // GIC source numbers are INTIDs, with the SPI bias already applied.
    *entry = (struct PlatformInterrupt) {
        .Controller = interrupt.Controller,
        .Number = (uint32_t)interrupt.Line,
        .Type = trigger
    };
    return OS_EOK;
}

static oserr_t
__ReadPlatformInterrupts(
    _In_    const struct FdtTree*      tree,
    _In_    const struct FdtResources* node,
    _InOut_ PlatformDevice_t*          device)
{
    const uint8_t*      cells = node->InterruptsExtended;
    uint32_t            length = node->InterruptsExtendedLength;
    uint32_t            inherited = 0;
    uint32_t            offset = 0;
    uint32_t            controller;
    struct FdtResources resources;
    const uint8_t*      arguments;
    oserr_t             status;

    // interrupts-extended includes a controller reference for each entry.
    // Plain interrupts entries require the inherited interrupt parent. It is
    // zero when no interrupt-parent was found, or when the parent node with
    // #interrupt-cells has no phandle.
    if (cells == NULL) {
        cells = node->Interrupts;
        length = node->InterruptsLength;
        inherited = node->InterruptParent;
        if (cells != NULL && !inherited) {
            ERROR("__ReadPlatformInterrupts: node %u has interrupts but no interrupt parent "
                "with a phandle (%u)",
                node->NodeOffset, OS_ENOTSUPPORTED);
            return OS_ENOTSUPPORTED;
        }
    }
    if (cells == NULL) {
        return OS_EOK;
    }
    if (!length) {
        ERROR("__ReadPlatformInterrupts: node %u has an empty interrupt list (%u)",
            node->NodeOffset, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    while (offset < length) {
        if (device->InterruptCount == PLATFORM_DEVICE_MAX_INTERRUPTS) {
            ERROR("__ReadPlatformInterrupts: node %u exceeds the %u interrupt limit (%u)",
                node->NodeOffset, (uint32_t)PLATFORM_DEVICE_MAX_INTERRUPTS, OS_ENOTSUPPORTED);
            return OS_ENOTSUPPORTED;
        }

        status = FdtNextReference(
            tree,
            cells,
            length,
            "#interrupt-cells",
            inherited,
            &offset,
            &resources,
            &arguments
        );
        if (status == OS_ENOENT) {
            // OS_ENOENT means the entry itself was read, but its controller
            // is missing or disabled. offset still points at the entry,
            // which starts with the phandle of its controller unless the
            // controller is inherited.
            controller = inherited ? inherited : FdtReadBe32(cells + offset);
            if (FdtPhandleIsDisabled(tree, controller)) {
                // The tree is well formed, but no interrupt of this node can
                // arrive while its controller is disabled. Only this node is
                // unusable, so report it as unsupported. The caller then
                // leaves this node out and keeps every other device.
                WARNING("__ReadPlatformInterrupts: node %u uses interrupt controller %u, "
                    "which is disabled (%u)",
                    node->NodeOffset, controller, OS_ENOTSUPPORTED);
                return OS_ENOTSUPPORTED;
            }
        }
        if (status != OS_EOK) {
            ERROR("__ReadPlatformInterrupts: node %u has an invalid interrupt "
                "reference at byte %u (%u)",
                node->NodeOffset, offset, status);
            return status;
        }

        status = __ReadPlatformInterrupt(
            node,
            &resources,
            arguments,
            &device->Interrupts[device->InterruptCount]
        );
        if (status != OS_EOK) {
            return status;
        }
        device->InterruptCount++;
    }

    return OS_EOK;
}

oserr_t
FdtDescribePlatformDevice(
    _In_  const struct FdtTree*      tree,
    _In_  const struct FdtResources* nodes,
    _In_  int                        depth,
    _Out_ PlatformDevice_t*          device)
{
    const struct FdtResources* node;
    PlatformDevice_t           description = { 0 };
    oserr_t                    status;

    if (depth <= 0) {
        ERROR("FdtDescribePlatformDevice: invalid node depth %d (%u)", depth, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    node = &nodes[depth];
    if (node->Malformed || node->ParentMalformed) {
        ERROR("FdtDescribePlatformDevice: node %u or its parent is malformed (%u)",
            node->NodeOffset, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }
    
    if (node->Disabled || node->ParentDisabled || node->Compatible == NULL) {
        TRACE("FdtDescribePlatformDevice: skipping node %u (disabled=%u, "
            "parent-disabled=%u, compatible=%u)",
            node->NodeOffset, node->Disabled, node->ParentDisabled,
            node->Compatible != NULL);
        return OS_ENOENT;
    }
    
    if (node->CompatibleLength > sizeof(description.Compatibles)) {
        ERROR("FdtDescribePlatformDevice: node %u compatible length %u exceeds limit %u (%u)",
            node->NodeOffset, node->CompatibleLength,
            (uint32_t)sizeof(description.Compatibles), OS_ENOTSUPPORTED);
        return OS_ENOTSUPPORTED;
    }

    description.Base.Kind   = DeviceDescriptionPlatform;
    description.Base.Length = sizeof(description);
    description.Version = PLATFORM_DEVICE_VERSION;
    description.FirmwareNode = node->NodeOffset;
    description.CompatibleLength = node->CompatibleLength;
    memcpy(description.Compatibles, node->Compatible, node->CompatibleLength);

    // Simple buses describe child address translation and carry identity only.
    if (!node->IsSimpleBus) {
        status = __ReadPlatformRegisters(nodes, depth, &description);
        if (status != OS_EOK) {
            return status;
        }
        
        status = __ReadPlatformInterrupts(tree, node, &description);
        if (status != OS_EOK) {
            return status;
        }
    }
    if (!PlatformDeviceValidate(&description)) {
        ERROR("FdtDescribePlatformDevice: node %u has an invalid platform device description (%u)",
            node->NodeOffset, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    // Leave the caller's output unchanged if any resource is invalid.
    *device = description;
    return OS_EOK;
}

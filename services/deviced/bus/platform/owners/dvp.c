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
 * Owners of the reset lines and clock gates of the HDMI "dvp" blocks
 * ("brcm,brcm2711-dvp") of the BCM2711 (Raspberry Pi 4) and BCM2712
 * (Raspberry Pi 5).
 *
 * The HDMI nodes name the block for their reset and for their audio clock.
 * On the Pi 4 hdmi0 names "resets = <&dvp 0>" and the clock <&dvp 0>, and
 * hdmi1 names reset 1 and clock 1. On the Pi 5 hdmi0 and hdmi1 name resets
 * 1 and 2, and clocks 0 and 1. Every enabled dvp node gets an owner when the
 * platform bus starts. deviced is the only process that touches the block:
 * lifecycle/managed-nodes.c keeps the node away from drivers.
 *
 * The hardware (Linux drivers/clk/bcm/clk-bcm2711-dvp.c):
 * - Reset lines 0 to 5 are bits 0 to 5 of the register at 0x04 (SW_INIT).
 *   A set bit holds the device on that line in reset, a clear bit lets it
 *   run.
 * - Clock 0 ("hdmi0-108MHz") is gated by bit 3 and clock 1 ("hdmi1-108MHz")
 *   by bit 4 of the register at 0x08 (MISC_CONFIG). A set bit stops the
 *   clock, a clear bit lets it run.
 * - Both clocks run at the rate of the block's parent clock. In the Pi 4 and
 *   Pi 5 trees that is "clk_108MHz", a fixed clock of 108 MHz that always
 *   runs and needs nothing from the owner.
 * - The tree gives the block 0x10 bytes. The owner needs 0x0c of them.
 *
 * Every switch is one read of its register and one write of it back with
 * only its own bit changed, so the other lines and gates in the register
 * stay as they were. Linux does the same and waits nothing before or after
 * such a write, so the owner waits nothing either.
 *
 * Use counts:
 * Each reset line and each clock gate counts its users. The first acquire
 * clears its bit (the line leaves reset, the clock runs), later acquires
 * only count. The last release sets the bit again, earlier releases only
 * count. So a line or a gate that two devices hold stays on until both have
 * let it go. A failed write leaves the count as it was: a failed first
 * acquire hands out no token, and a failed last release keeps the token
 * valid so deviced can try the release again.
 *
 * A reset of a device (DeviceReset) is the release and acquire of its reset
 * entries. When a second device holds the same line, the release only
 * counts down, so the line does not go through reset. No HDMI node of the
 * Pi 4 or Pi 5 trees shares a line with another node.
 *
 * No register access before the first acquire:
 * Registration only reads the tree. The register range is registered and
 * mapped by the first acquire of any reset or clock of the node, and stays
 * mapped until the owner is removed. Reason: on QEMU's raspi4b machine
 * nothing answers at many of these addresses, and a read there ends in an
 * external abort that would end deviced. On the Pi 5 the dvp node is
 * enabled in the stock tree, so the owner exists on every Pi 5 boot even
 * while no device uses it.
 *
 * Parent clock:
 * The gates are handled only when the node's "clocks" names exactly one
 * fixed clock. Any other parent would have to be switched on before a gate
 * can run, which this owner cannot do. A node with such a parent keeps its
 * resets handled, and a device that names one of its clocks keeps waiting.
 *
 * Every callback runs with the dependency lock held, and the lock of the
 * consumer's bus as well.
 */

//#define __TRACE

#include <ddk/utils.h>
#include <stdlib.h>

#include <core/io.h>
#include <dependency/owners.h>
#include <firmware/tree/resources.h>

#include <bus/platform/records.h>
#include <bus/platform/owners/dvp.h>

// Offset of the reset register (SW_INIT). Bit n holds reset line n.
#define __DVP_RESET_REGISTER 0x04U

// Offset of the register (MISC_CONFIG) with the two clock gates.
#define __DVP_GATE_REGISTER 0x08U

// Bits of the clock gates in the gate register, for clock 0 and clock 1.
#define __DVP_GATE_CLOCK0_BIT 3U
#define __DVP_GATE_CLOCK1_BIT 4U

// The number of reset lines and clocks the block has.
#define __DVP_RESET_COUNT 6U
#define __DVP_CLOCK_COUNT 2U

// The register range must reach the end of the gate register.
#define __DVP_MINIMUM_LENGTH (__DVP_GATE_REGISTER + 4U)

/**
 * @brief How far the owner has set up the register range.
 */
enum PlatformDvpRegisters {
    // Nothing is registered with the kernel. A zeroed record starts here.
    PlatformDvpRegistersAbsent = 0,
    // The range is registered but not mapped. A failed map leaves it here.
    PlatformDvpRegistersRegistered,
    // The range is registered and mapped into deviced.
    PlatformDvpRegistersMapped
};

/**
 * @brief Whether the owner handles the clock gates of its node, decided from
 * the node's parent clock when the owner is registered.
 */
enum PlatformDvpParent {
    // "clocks" does not name exactly one fixed clock. Only the resets are
    // handled. A zeroed record starts here.
    PlatformDvpParentUnsupported = 0,
    // "clocks" names one fixed clock. ParentRate is its rate.
    PlatformDvpParentFixed
};

/**
 * @brief Whether a switch is a reset line or a clock gate.
 */
enum PlatformDvpSwitchKind {
    PlatformDvpSwitchReset,
    PlatformDvpSwitchGate
};

/**
 * @brief One reset line or clock gate of the block. Register and Bit locate
 * it. For both kinds a set bit stops the device or the clock, and a clear
 * bit lets it run. Users counts the tokens of this switch that are not
 * released yet. The switch itself is the token deviced gets.
 */
struct PlatformDvpSwitch {
    enum PlatformDvpSwitchKind Kind;
    uint32_t                   Number;
    uint32_t                   Register;
    uint32_t                   Bit;
    uint32_t                   Users;
};

/**
 * @brief Owner state of one dvp node. Base is the CPU physical address of
 * the register range and MapLength the number of bytes the tree gives it.
 * Io and State follow enum PlatformDvpRegisters. Parent and ParentRate
 * describe the parent clock. Resets and Gates hold one switch for each reset
 * line and clock of the block, indexed by the number a device names.
 */
struct PlatformDvpBlock {
    struct PlatformDvpBlock*  Next;
    uint32_t                  Node;
    const char*               Name;
    uint64_t                  Base;
    uint64_t                  MapLength;
    DeviceIo_t                Io;
    enum PlatformDvpRegisters State;
    enum PlatformDvpParent    Parent;
    uint32_t                  ParentRate;
    struct PlatformDvpSwitch  Resets[__DVP_RESET_COUNT];
    struct PlatformDvpSwitch  Gates[__DVP_CLOCK_COUNT];
};

/**
 * @brief The direction of a switch: towards a running device or clock, or
 * towards a device held in reset or a stopped clock.
 */
enum __DvpDirection {
    __DvpDirectionStop,
    __DvpDirectionRun
};

static const char*
__DvpKindName(
    _In_ enum PlatformDvpSwitchKind kind)
{
    return kind == PlatformDvpSwitchReset ? "reset" : "clock";
}

static oserr_t
__DvpMap(
    _In_ struct PlatformDvpBlock* block)
{
    oserr_t status;

    if (block->State == PlatformDvpRegistersMapped) {
        return OS_EOK;
    }

    if (block->State == PlatformDvpRegistersAbsent) {
        status = DmIoCreateMemory(&block->Io, block->Base, block->MapLength);
        if (status != OS_EOK) {
            ERROR("__DvpMap: %s registers at 0x%llx could not be registered (%u)",
                  block->Name, (unsigned long long)block->Base, status);
            return status;
        }
        block->State = PlatformDvpRegistersRegistered;
    }

    // A registration that could not be mapped is kept, and the next acquire
    // maps it again. PlatformDvpBlocksRemove destroys it.
    status = DeviceIoAcquire(&block->Io);
    if (status != OS_EOK) {
        ERROR("__DvpMap: %s registers at 0x%llx could not be mapped (%u)",
              block->Name, (unsigned long long)block->Base, status);
        return status;
    }
    block->State = PlatformDvpRegistersMapped;
    return OS_EOK;
}

static oserr_t
__DvpUnmap(
    _In_ struct PlatformDvpBlock* block)
{
    int     mapped;
    oserr_t status;

    if (block->State == PlatformDvpRegistersAbsent) {
        return OS_EOK;
    }

    // DmIoRelease clears mapped once the mapping is gone, even when the
    // registration cannot be destroyed afterwards.
    mapped = block->State == PlatformDvpRegistersMapped;
    status = DmIoRelease(&block->Io, &mapped);
    if (status != OS_EOK) {
        if (!mapped) {
            block->State = PlatformDvpRegistersRegistered;
        }
        ERROR("__DvpUnmap: %s registers could not be released (%u)", block->Name, status);
        return status;
    }
    block->State = PlatformDvpRegistersAbsent;
    return OS_EOK;
}

// Clears (run) or sets (stop) the bit of one switch. The registers must be
// mapped. The other bits are written back as they were read.
static oserr_t
__DvpSwitch(
    _In_ struct PlatformDvpBlock*  block,
    _In_ struct PlatformDvpSwitch* lineSwitch,
    _In_ enum __DvpDirection       direction)
{
    uint32_t value;
    oserr_t  status;

    value = (uint32_t)DeviceIoRead(&block->Io, lineSwitch->Register, sizeof(uint32_t));
    if (direction == __DvpDirectionRun) {
        value &= ~(1U << lineSwitch->Bit);
    } else {
        value |= 1U << lineSwitch->Bit;
    }

    status = DeviceIoWrite(&block->Io, lineSwitch->Register, value, sizeof(uint32_t));
    if (status != OS_EOK) {
        ERROR("__DvpSwitch: %s %s %u could not be switched %s, register 0x%x was not written (%u)",
              block->Name, __DvpKindName(lineSwitch->Kind), lineSwitch->Number,
              direction == __DvpDirectionRun ? "on" : "off", lineSwitch->Register, status);
        return status;
    }

    TRACE("__DvpSwitch: %s %s %u switched %s", block->Name, __DvpKindName(lineSwitch->Kind),
          lineSwitch->Number, direction == __DvpDirectionRun ? "on" : "off");
    return OS_EOK;
}

// Finds the switch that a dependency names, or NULL when the block has none
// for it. Clocks are found only when the owner handles the gates.
static struct PlatformDvpSwitch*
__DvpFind(
    _In_ struct PlatformDvpBlock*            block,
    _In_ const struct FdtPlatformDependency* dependency)
{
    uint32_t number;

    if (dependency->ArgumentCount != 1) {
        return NULL;
    }

    number = dependency->Arguments[0];
    if (dependency->Kind == FdtPlatformReset && number < __DVP_RESET_COUNT) {
        return &block->Resets[number];
    }
    if (dependency->Kind == FdtPlatformClock && number < __DVP_CLOCK_COUNT &&
        block->Parent == PlatformDvpParentFixed) {
        return &block->Gates[number];
    }
    return NULL;
}

// Tells whether token is one of the switches of this block.
static struct PlatformDvpSwitch*
__DvpToken(
    _In_ struct PlatformDvpBlock* block,
    _In_ void*                    token)
{
    for (uint32_t i = 0; i < __DVP_RESET_COUNT; i++) {
        if (token == &block->Resets[i]) {
            return &block->Resets[i];
        }
    }
    for (uint32_t i = 0; i < __DVP_CLOCK_COUNT; i++) {
        if (token == &block->Gates[i]) {
            return &block->Gates[i];
        }
    }
    return NULL;
}

// Called by the registry, and while devices are checked for owners, so it
// logs nothing. Acquire logs a selector the block does not have.
static int
__DvpAccepts(
    _In_ void*                               context,
    _In_ const struct FdtPlatformDependency* dependency)
{
    return __DvpFind(context, dependency) != NULL;
}

// Logs why a dependency names nothing this owner handles.
static void
__DvpLogRefused(
    _In_ struct PlatformDvpBlock*            block,
    _In_ const struct FdtPlatformDependency* dependency)
{
    if (dependency->ArgumentCount != 1) {
        ERROR("Platform: dvp block %s is named with %u cells, expected 1 (%u)",
              block->Name, dependency->ArgumentCount, OS_ENOTSUPPORTED);
        return;
    }

    if (dependency->Kind == FdtPlatformReset) {
        ERROR("Platform: dvp block %s has no reset %u, it has resets 0 to %u (%u)",
              block->Name, dependency->Arguments[0], __DVP_RESET_COUNT - 1, OS_ENOTSUPPORTED);
    } else if (dependency->Kind == FdtPlatformClock && block->Parent != PlatformDvpParentFixed) {
        ERROR("Platform: dvp block %s clock %u is not handled, the parent clock is not a fixed clock (%u)",
              block->Name, dependency->Arguments[0], OS_ENOTSUPPORTED);
    } else if (dependency->Kind == FdtPlatformClock) {
        ERROR("Platform: dvp block %s has no clock %u, it has clocks 0 to %u (%u)",
              block->Name, dependency->Arguments[0], __DVP_CLOCK_COUNT - 1, OS_ENOTSUPPORTED);
    } else {
        ERROR("Platform: dvp block %s has only resets and clocks, not dependency kind %u (%u)",
              block->Name, (uint32_t)dependency->Kind, OS_ENOTSUPPORTED);
    }
}

// The first user maps the registers and switches the line or gate on. Later
// users only count. See the file description.
static oserr_t
__DvpAcquire(
    _In_  void*                               context,
    _In_  const struct FdtPlatformDependency* dependency,
    _Out_ void**                              token)
{
    struct PlatformDvpBlock*  block = context;
    struct PlatformDvpSwitch* lineSwitch;
    oserr_t                   status;

    // The registry asks Accepts before Acquire. Check again, so a selector
    // this owner does not handle is never reported as set up.
    lineSwitch = __DvpFind(block, dependency);
    if (lineSwitch == NULL) {
        __DvpLogRefused(block, dependency);
        return OS_ENOTSUPPORTED;
    }

    if (lineSwitch->Users == UINT32_MAX) {
        ERROR("__DvpAcquire: %s %s %u has too many users (%u)",
              block->Name, __DvpKindName(lineSwitch->Kind), lineSwitch->Number, OS_EOVERFLOW);
        return OS_EOVERFLOW;
    }

    if (lineSwitch->Users == 0) {
        status = __DvpMap(block);
        if (status != OS_EOK) {
            return status;
        }

        status = __DvpSwitch(block, lineSwitch, __DvpDirectionRun);
        if (status != OS_EOK) {
            return status;
        }
    }

    lineSwitch->Users++;
    *token = lineSwitch;
    return OS_EOK;
}

// The last user switches the line or gate off. Earlier users only count.
static oserr_t
__DvpRelease(
    _In_ void* context,
    _In_ void* token)
{
    struct PlatformDvpBlock*  block = context;
    struct PlatformDvpSwitch* lineSwitch;
    oserr_t                   status;

    lineSwitch = __DvpToken(block, token);
    if (lineSwitch == NULL) {
        ERROR("__DvpRelease: %s got a token it did not hand out (%u)", block->Name, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    if (lineSwitch->Users == 0) {
        ERROR("__DvpRelease: %s %s %u released while nobody holds it (%u)",
              block->Name, __DvpKindName(lineSwitch->Kind), lineSwitch->Number, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    // The first acquire mapped the registers, and they stay mapped while the
    // owner is registered. A failed write keeps the token valid for a retry.
    if (lineSwitch->Users == 1) {
        status = __DvpSwitch(block, lineSwitch, __DvpDirectionStop);
        if (status != OS_EOK) {
            return status;
        }
    }

    lineSwitch->Users--;
    return OS_EOK;
}

// The rate of a gate is the rate of the fixed parent clock. Reading it
// touches no register.
static oserr_t
__DvpClockRate(
    _In_  void*     context,
    _In_  void*     token,
    _Out_ uint64_t* rate)
{
    struct PlatformDvpBlock*  block = context;
    struct PlatformDvpSwitch* lineSwitch;

    lineSwitch = __DvpToken(block, token);
    if (lineSwitch == NULL || lineSwitch->Kind != PlatformDvpSwitchGate) {
        ERROR("__DvpClockRate: %s got a token that is not one of its clocks (%u)", block->Name, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    *rate = block->ParentRate;
    return OS_EOK;
}

static const struct DmDependencyOperations g_dvpOperations = {
    .Acquire = __DvpAcquire,
    .Release = __DvpRelease,
    .Accepts = __DvpAccepts,
    .ClockRate = __DvpClockRate
};

// Reads the register range of a dvp node and translates it to a CPU address.
static oserr_t
__DvpDecodeRange(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ struct PlatformDvpBlock*   block)
{
    const struct FdtResources* node = &nodes[depth];
    uint64_t                   base;
    uint64_t                   length;
    oserr_t                    status;

    status = FdtRawRegister(node, 0, &base, &length);
    if (status != OS_EOK) {
        WARNING("__DvpDecodeRange: %s register range could not be decoded (%u)", node->Name, status);
        return status;
    }

    if (length < __DVP_MINIMUM_LENGTH) {
        WARNING("__DvpDecodeRange: %s register range is 0x%llx bytes, at least 0x%x are needed (%u)",
                node->Name, (unsigned long long)length, __DVP_MINIMUM_LENGTH, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    if (!FdtTranslateAddress(nodes, depth - 1, length, &base, 0)) {
        WARNING("__DvpDecodeRange: %s register range could not be translated (%u)", node->Name, OS_ENOTSUPPORTED);
        return OS_ENOTSUPPORTED;
    }

    block->Base = base;
    block->MapLength = length;
    return OS_EOK;
}

// Decides from the node's "clocks" whether the owner handles the gates. The
// property must name exactly one fixed clock. Anything else leaves Parent at
// PlatformDvpParentUnsupported and is logged.
static void
__DvpDecodeParent(
    _In_    const struct FdtTree*      tree,
    _In_    const struct FdtResources* node,
    _InOut_ struct PlatformDvpBlock*   block)
{
    struct FdtResources parent;
    const uint8_t*      bytes;
    const uint8_t*      arguments;
    uint32_t            length;
    uint32_t            offset = 0;
    uint32_t            rate;
    oserr_t             status;

    bytes = FdtProperty(&node->View, "clocks", &length);
    if (bytes == NULL) {
        WARNING("Platform: dvp block %s names no parent clock, its clocks are not handled", node->Name);
        return;
    }

    // A fixed clock has no argument cells, so its entry is the handle alone.
    status = FdtNextReference(tree, bytes, length, "#clock-cells", 0, &offset, &parent, &arguments);
    if (status != OS_EOK) {
        WARNING("Platform: dvp block %s parent clock does not decode, its clocks are not handled (%u)",
                node->Name, status);
        return;
    }

    if (offset != length) {
        WARNING("Platform: dvp block %s names more than one parent clock, its clocks are not handled",
                node->Name);
        return;
    }

    status = FdtFixedClockRate(&parent.View, &rate);
    if (status != OS_EOK) {
        WARNING("Platform: dvp block %s parent clock %s is not a usable fixed clock, its clocks are not handled (%u)",
                node->Name, parent.Name, status);
        return;
    }

    block->Parent = PlatformDvpParentFixed;
    block->ParentRate = rate;
}

// Sets up the reset lines and clock gates of a new owner.
static void
__DvpSwitchesInitialize(
    _InOut_ struct PlatformDvpBlock* block)
{
    for (uint32_t i = 0; i < __DVP_RESET_COUNT; i++) {
        block->Resets[i] = (struct PlatformDvpSwitch) {
            .Kind = PlatformDvpSwitchReset,
            .Number = i,
            .Register = __DVP_RESET_REGISTER,
            .Bit = i
        };
    }

    block->Gates[0] = (struct PlatformDvpSwitch) {
        .Kind = PlatformDvpSwitchGate,
        .Number = 0,
        .Register = __DVP_GATE_REGISTER,
        .Bit = __DVP_GATE_CLOCK0_BIT
    };
    block->Gates[1] = (struct PlatformDvpSwitch) {
        .Kind = PlatformDvpSwitchGate,
        .Number = 1,
        .Register = __DVP_GATE_REGISTER,
        .Bit = __DVP_GATE_CLOCK1_BIT
    };
}

/**
 * @brief State of the registration walk. Status holds the first error that
 * must stop bus creation, which is only an allocation failure.
 */
struct __DvpWalk {
    struct PlatformBus* Bus;
    oserr_t             Status;
};

static void
__DvpVisit(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ void*                      context)
{
    struct __DvpWalk*          walk = context;
    const struct FdtResources* node = &nodes[depth];
    struct PlatformDvpBlock    description = { 0 };
    struct PlatformDvpBlock*   block;
    oserr_t                    status;

    if (walk->Status != OS_EOK || depth == 0 || node->Disabled || node->ParentDisabled ||
        node->Malformed || node->ParentMalformed) {
        return;
    }

    if (!FdtCompatible(&node->View, "brcm,brcm2711-dvp")) {
        return;
    }

    // A dvp node that does not decode gets no owner. The HDMI nodes keep
    // waiting, which is safer than writing to registers the tree does not
    // describe.
    status = __DvpDecodeRange(nodes, depth, &description);
    if (status != OS_EOK) {
        WARNING("Platform: dvp block %s is not supported and gets no owner (%u)", node->Name, status);
        return;
    }
    __DvpDecodeParent(walk->Bus->Tree, node, &description);

    block = calloc(1, sizeof(struct PlatformDvpBlock));
    if (block == NULL) {
        ERROR("__DvpVisit: dvp block %s could not be allocated (%u)", node->Name, OS_EOOM);
        walk->Status = OS_EOOM;
        return;
    }

    *block = description;
    block->Node = node->NodeOffset;
    block->Name = node->Name;
    __DvpSwitchesInitialize(block);

    usched_mtx_lock(&walk->Bus->Lock);
    DmDependencyLock();
    status = DmDependencyRegister(node->NodeOffset, &g_dvpOperations, block);
    DmDependencyUnlock();
    if (status == OS_EOK) {
        block->Next = walk->Bus->DvpBlocks;
        walk->Bus->DvpBlocks = block;
    }
    usched_mtx_unlock(&walk->Bus->Lock);

    if (status != OS_EOK) {
        ERROR("__DvpVisit: dvp block %s could not be registered (%u)", node->Name, status);
        free(block);
        if (status == OS_EOOM) {
            walk->Status = status;
        }
        return;
    }
    NOTICE("Platform: dvp block %s handles resets 0 to %u%s", node->Name, __DVP_RESET_COUNT - 1,
           block->Parent == PlatformDvpParentFixed ? " and clocks 0 and 1" : "");
}

oserr_t
PlatformDvpBlocksRegister(
    _In_ struct PlatformBus* bus)
{
    struct __DvpWalk walk = { .Bus = bus, .Status = OS_EOK };
    oserr_t          status;

    status = FdtWalkResources(bus->Tree, __DvpVisit, &walk);
    if (status != OS_EOK) {
        ERROR("PlatformDvpBlocksRegister: tree walk failed (%u)", status);
        return status;
    }
    return walk.Status;
}

oserr_t
PlatformDvpBlocksRemove(
    _In_ struct PlatformBus* bus)
{
    struct PlatformDvpBlock* block;
    oserr_t                  status;

    // Check every owner first, so a busy one leaves all of them in place.
    for (block = bus->DvpBlocks; block != NULL; block = block->Next) {
        if (DmDependencyUsers(block->Node) != 0) {
            TRACE("PlatformDvpBlocksRemove: dvp block %s still has users", block->Name);
            return OS_EBUSY;
        }
    }

    // The registers go first. An owner whose registers stay mapped stays
    // registered, so the next call finds it again.
    while (bus->DvpBlocks != NULL) {
        block = bus->DvpBlocks;
        status = __DvpUnmap(block);
        if (status != OS_EOK) {
            return status;
        }

        status = DmDependencyUnregister(block->Node);
        if (status != OS_EOK) {
            ERROR("PlatformDvpBlocksRemove: dvp block %s could not be unregistered (%u)", block->Name, status);
            return status;
        }
        bus->DvpBlocks = block->Next;
        free(block);
    }
    return OS_EOK;
}

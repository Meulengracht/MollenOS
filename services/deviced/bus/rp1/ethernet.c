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

#include <bus/rp1/ethernet.h>
#include <bus/rp1/bus.h>
#include <bus/rp1/registers.h>
#include <bus/rp1/runtime.h>
#include <bus/pci/device.h>
#include <firmware/bindings/ethernet.h>
#include <firmware/bindings/dependencies.h>
#include <firmware/bindings/gpio.h>
#include <core/io.h>
#include <ddk/devices/clock.h>
#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>
#include <threads.h>

// The Ethernet controller names four clocks in firmware: pclk, hclk, tsu_clk
// and tx_clk, in that order.
#define RP1_ETHERNET_CLOCK_COUNT 4

// Positions of pclk and hclk in that list. Both are clk_sys.
#define RP1_ETHERNET_PCLK_INDEX  0U
#define RP1_ETHERNET_HCLK_INDEX  1U

// The clock controller node must list exactly one input clock, the crystal.
// That is one 4-byte firmware reference (phandle) with no argument cells.
#define RP1_CLOCKS_INPUT_LENGTH  4

// The reset sequence below is written for the PHY reset line on GPIO32.
#define RP1_ETHERNET_RESET_GPIO  32

// Register mappings held by the Ethernet setup.
enum Rp1EthernetMapping {
    Rp1EthernetClockMap,
    Rp1EthernetGpioMap,
    Rp1EthernetPadsMap,
    Rp1EthernetMapCount
};

// Registers changed by the Ethernet setup, in the order they are changed. The
// clock registers come first, so the number of clock registers equals the
// index of the first pin register.
enum Rp1EthernetRegister {
    Rp1EthernetEthDivider,
    Rp1EthernetEthControl,
    Rp1EthernetTsuDivider,
    Rp1EthernetTsuControl,
    Rp1EthernetResetPad,
    Rp1EthernetResetControl,
    Rp1EthernetRegisterCount,
    Rp1EthernetClockRegisterCount = Rp1EthernetResetPad
};

/**
 * @brief Ethernet setup for one driver, with saved registers for cleanup.
 * Io holds one mapping per enum Rp1EthernetMapping. Original is indexed by
 * enum Rp1EthernetRegister. Changed counts the entries from the start that may
 * need restoring, including writes whose verification failed.
 * Whether setup has completed is the child's Resources.State: it is
 * Rp1ChildPrepared exactly while this setup is complete and usable.
 */
struct Rp1Ethernet {
    uuid_t                             Principal;
    struct DeviceEthernetConfiguration Config;
    DeviceIo_t                         Io[Rp1EthernetMapCount];
    int                                Mapped[Rp1EthernetMapCount];
    uint32_t                           Original[Rp1EthernetRegisterCount];
    uint32_t                           Changed;
};

// Where one register of enum Rp1EthernetRegister lives: the mapping it is
// reached through and its offset inside that mapping.
struct __EthernetRegisterLocation {
    enum Rp1EthernetMapping Map;
    uint32_t                Offset;
};

// ETH and TSU divider/control pairs, followed by GPIO32 pad and control.
// GPIO32 is bank 1, pin 4. Output override avoids changing shared RIO registers.
static const struct __EthernetRegisterLocation g_ethernetRegisters[Rp1EthernetRegisterCount] = {
    [Rp1EthernetEthDivider]   = { Rp1EthernetClockMap, RP1_CLK_ETH_DIV_INT },
    [Rp1EthernetEthControl]   = { Rp1EthernetClockMap, RP1_CLK_ETH_CTRL },
    [Rp1EthernetTsuDivider]   = { Rp1EthernetClockMap, RP1_CLK_ETH_TSU_DIV_INT },
    [Rp1EthernetTsuControl]   = { Rp1EthernetClockMap, RP1_CLK_ETH_TSU_CTRL },
    [Rp1EthernetResetPad]     = { Rp1EthernetPadsMap, RP1_GPIO32_PAD },
    [Rp1EthernetResetControl] = { Rp1EthernetGpioMap, RP1_GPIO32_CTRL }
};

int
Rp1EthernetIsDevice(
    _In_ const struct Rp1Child* child)
{
    uint32_t offset = 0;

    // Check all zero-terminated strings in the firmware compatible list.
    // A board-specific name may come before the supported controller name.
    while (offset < child->Firmware.CompatibleLength) {
        if (!strcmp(child->Firmware.Compatible + offset, "raspberrypi,rp1-gem")) {
            return 1;
        }
        offset += strlen(child->Firmware.Compatible + offset) + 1;
    }
    return 0;
}

oserr_t
Rp1EthernetStatus(
    _In_ const struct Rp1Child* child,
    _In_ uuid_t                principal)
{
    // Other RP1 children do not use this Ethernet-specific preparation path.
    if (!Rp1EthernetIsDevice(child)) {
        return OS_EOK;
    }
    
    // A bus that is shutting down, or a MAC that is not prepared yet, is a
    // normal answer. The caller retries after the driver prepares the MAC.
    if (Rp1BusIsShuttingDown(child->Bus)) {
        TRACE("Rp1EthernetStatus: device %u bus is shutting down", child->DeviceId);
        return OS_EBUSY;
    }
    
    // Rp1ChildPrepared implies that child->Ethernet holds completed setup.
    if (!Rp1BusIsSetUp(child->Bus) || child->Resources.State != Rp1ChildPrepared) {
        TRACE("Rp1EthernetStatus: device %u is not prepared", child->DeviceId);
        return OS_EBUSY;
    }
    
    // Internal queries may omit the process ID. Requests from a driver must
    // come from the same process that prepared this MAC.
    if (principal != UUID_INVALID && principal != child->Ethernet->Principal) {
        WARNING("Rp1EthernetStatus: device %u was prepared by process %u, not by process %u",
            child->DeviceId, child->Ethernet->Principal, principal);
        return OS_EPERMISSIONS;
    }
    return OS_EOK;
}

static int
__EthernetInUse(
    _In_ const struct Rp1Child* child)
{
    // Before removing setup, all DMA references and interrupt reservations must
    // be released. Disabling an interrupt leaves its reservation in place.
    if (child->Resources.DmaReferences != 0) {
        return 1;
    }

    return Rp1RuntimeChildHoldsSource(child);
}

static oserr_t
__EthernetWrite(
    _In_ struct Rp1Ethernet* state,
    _In_ uint32_t            index,
    _In_ uint32_t            value)
{
    DeviceIo_t* io = &state->Io[g_ethernetRegisters[index].Map];
    uint32_t    offset = g_ethernetRegisters[index].Offset;
    uint32_t    readback;
    oserr_t     status;

    status = DeviceIoWrite(io, offset, value, 4);
    if (status != OS_EOK) {
        ERROR("__EthernetWrite: register %u (mapping %u, offset 0x%x) write of 0x%x failed (%u)",
            index, g_ethernetRegisters[index].Map, offset, value, status);
        return status;
    }

    // Verify the register through the same mapping before reporting success.
    // DeviceIoWrite returning OS_EOK only confirms the I/O write.
    readback = (uint32_t)DeviceIoRead(io, offset, 4);
    if (readback != value) {
        ERROR("__EthernetWrite: register %u (mapping %u, offset 0x%x) reads back 0x%x after writing 0x%x",
            index, g_ethernetRegisters[index].Map, offset, readback, value);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

oserr_t
Rp1EthernetRelease(
    _InOut_ struct Rp1Child* child)
{
    struct Rp1Ethernet* state = child->Ethernet;
    oserr_t             status;
    unsigned int        i;

    if (state == NULL) {
        return OS_EOK;
    }

    // The driver must release its DMA buffers and interrupt sources before
    // the clocks can be restored. Until then the request fails and can be
    // retried.
    if (__EthernetInUse(child)) {
        WARNING("Rp1EthernetRelease: device %u still holds %u DMA references or an interrupt source",
            child->DeviceId, child->Resources.DmaReferences);
        return OS_EBUSY;
    }

    // The caller must have stopped the MAC. Block further use before restoring
    // clocks and pins. This routine only undoes the bus setup.
    child->Resources.State = Rp1ChildNotPrepared;
    
    // Restore saved registers in reverse order and verify each write.
    // On failure, keep the state and mappings so the next stop request can
    // continue from this entry.
    while (state->Changed) {
        i = state->Changed - 1;
        status = __EthernetWrite(state, i, state->Original[i]);
        if (status != OS_EOK) {
            return status;
        }
        state->Changed--;
    }
    
    // Register restoration still needs these mappings, so release them only
    // after every saved value has been written back.
    for (i = Rp1EthernetMapCount; i != 0; i--) {
        status = DmIoRelease(&state->Io[i - 1], &state->Mapped[i - 1]);
        if (status != OS_EOK) {
            ERROR("Rp1EthernetRelease: device %u mapping %u could not be released (%u)",
                child->DeviceId, i - 1, status);
            return status;
        }
    }

    free(state);
    child->Ethernet = NULL;
    return OS_EOK;
}

static struct Rp1Child*
__EthernetFindChild(
    _In_ struct Rp1Bus* bus,
    _In_ uint32_t       node)
{
    struct Rp1Child* child;

    // The caller must hold Bus->Lock. Find sibling blocks, such as the clock
    // controller, by their firmware node offset in the child list.
    for (child = bus->Children; child != NULL; child = child->Next) {
        if (child->Firmware.NodeOffset == node) {
            return child;
        }
    }
    return NULL;
}

static oserr_t
__EthernetMap(
    _InOut_ struct Rp1Ethernet* state,
    _In_    unsigned int        index,
    _In_    struct Rp1Child*    child,
    _In_    unsigned int        reg,
    _In_    uint64_t            minimum)
{
    const struct FdtRp1Range* range;
    oserr_t                   status;

    // Register offsets below are specific to this block. Reject a missing or
    // short firmware range before mapping it or accessing those offsets.
    if (child == NULL) {
        ERROR("__EthernetMap: mapping %u has no RP1 device in the firmware description", index);
        return OS_ENOENT;
    }

    if (reg >= child->Firmware.RegisterCount) {
        ERROR("__EthernetMap: node %u has %u register ranges, range %u is needed",
            child->Firmware.NodeOffset, child->Firmware.RegisterCount, reg);
        return OS_ENOENT;
    }

    range = &child->Firmware.Registers[reg];
    if (range->Length < minimum) {
        ERROR("__EthernetMap: node %u range %u is 0x%llx bytes, at least 0x%llx are needed",
            child->Firmware.NodeOffset, reg, (unsigned long long)range->Length,
            (unsigned long long)minimum);
        return OS_EINVALPARAMS;
    }

    status = DmIoCreateMemory(&state->Io[index], range->Base, range->Length);
    if (status != OS_EOK) {
        ERROR("__EthernetMap: node %u range %u at 0x%llx could not be registered (%u)",
            child->Firmware.NodeOffset, reg, (unsigned long long)range->Base, status);
        return status;
    }

    // Keep the handle if mapping fails. Release uses the handle and Mapped
    // flag to determine which resources need cleanup.
    status = DeviceIoAcquire(&state->Io[index]);
    if (status != OS_EOK) {
        ERROR("__EthernetMap: node %u range %u at 0x%llx could not be mapped (%u)",
            child->Firmware.NodeOffset, reg, (unsigned long long)range->Base, status);
        return status;
    }
    state->Mapped[index] = 1;
    return OS_EOK;
}

// Checks that the MAC uses the four C0 clocks, by name, order and ID, all
// from one clock controller. Changes nothing.
static oserr_t
__EthernetCheckClockReferences(
    _In_ const struct FdtResources*            node,
    _In_ const struct FdtPlatformDependencies* dependencies)
{
    static const uint32_t clocks[] = { RP1_CLOCK_ID_SYS, RP1_CLOCK_ID_SYS, RP1_CLOCK_ID_ETH_TSU, RP1_CLOCK_ID_ETH };
    static const char     names[] = "pclk\0hclk\0tsu_clk\0tx_clk";
    unsigned int          i;

    // The register sequence requires the C0 clock layout below. Check the
    // clock names, order and IDs before changing any registers.
    if (dependencies->Count != RP1_ETHERNET_CLOCK_COUNT) {
        WARNING("__EthernetCheckClockReferences: node %u has %u clock references, %u are supported",
            node->NodeOffset, dependencies->Count, RP1_ETHERNET_CLOCK_COUNT);
        return OS_ENOTSUPPORTED;
    }

    if (node->ClockNamesLength != sizeof(names) || memcmp(node->ClockNames, names, sizeof(names))) {
        WARNING("__EthernetCheckClockReferences: node %u clock names (%u bytes) are not pclk, hclk, tsu_clk, tx_clk",
            node->NodeOffset, node->ClockNamesLength);
        return OS_ENOTSUPPORTED;
    }

    for (i = 0; i < RP1_ETHERNET_CLOCK_COUNT; i++) {
        if (dependencies->Entries[i].Kind != FdtPlatformClock ||
            dependencies->Entries[i].ArgumentCount != 1 ||
            dependencies->Entries[i].Arguments[0] != clocks[i]) {
            WARNING("__EthernetCheckClockReferences: node %u clock %u is kind %u with %u arguments (first %u), "
                "expected clock ID %u",
                node->NodeOffset, i, dependencies->Entries[i].Kind, dependencies->Entries[i].ArgumentCount,
                dependencies->Entries[i].ArgumentCount != 0 ? dependencies->Entries[i].Arguments[0] : 0,
                clocks[i]);
            return OS_ENOTSUPPORTED;
        }

        if (dependencies->Entries[i].NodeOffset != dependencies->Entries[0].NodeOffset) {
            WARNING("__EthernetCheckClockReferences: node %u clock %u comes from node %u, clock 0 from node %u",
                node->NodeOffset, i, dependencies->Entries[i].NodeOffset, dependencies->Entries[0].NodeOffset);
            return OS_ENOTSUPPORTED;
        }
    }
    return OS_EOK;
}

// Checks that the clock controller is the RP1 one and that its single input
// is a fixed 50 MHz clock. The divider values depend on that rate. Changes
// nothing.
static oserr_t
__EthernetCheckClockInput(
    _In_ const struct FdtTree*      tree,
    _In_ const struct FdtResources* node,
    _In_ const struct FdtResources* clock)
{
    struct FdtResources oscillator;
    uint32_t            rate;
    oserr_t             status;

    if (!FdtCompatible(&clock->View, "raspberrypi,rp1-clocks")) {
        WARNING("__EthernetCheckClockInput: node %u clock controller %u is not raspberrypi,rp1-clocks",
            node->NodeOffset, clock->NodeOffset);
        return OS_ENOTSUPPORTED;
    }

    if (clock->ClocksLength != RP1_CLOCKS_INPUT_LENGTH) {
        WARNING("__EthernetCheckClockInput: clock controller %u input list is %u bytes, one reference "
            "(%u bytes) is supported",
            clock->NodeOffset, clock->ClocksLength, RP1_CLOCKS_INPUT_LENGTH);
        return OS_ENOTSUPPORTED;
    }

    // The divider values require a fixed 50 MHz input. A different source
    // needs a new rate calculation.
    status = FdtFindResources(tree, FdtReadBe32(clock->Clocks), &oscillator);
    if (status != OS_EOK) {
        ERROR("__EthernetCheckClockInput: clock controller %u input 0x%x could not be found (%u)",
            clock->NodeOffset, FdtReadBe32(clock->Clocks), status);
        return status;
    }

    status = FdtFixedClockRate(&oscillator.View, &rate);
    if (status != OS_EOK) {
        WARNING("__EthernetCheckClockInput: clock controller %u input %u is not a fixed clock (%u)",
            clock->NodeOffset, oscillator.NodeOffset, status);
        return OS_ENOTSUPPORTED;
    }

    if (rate != RP1_XOSC_RATE_HZ) {
        WARNING("__EthernetCheckClockInput: clock controller %u input runs at %u Hz, %u Hz is supported",
            clock->NodeOffset, rate, RP1_XOSC_RATE_HZ);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

// Checks that the PHY reset line is active-low GPIO32 on the RP1 GPIO block,
// then maps its control and pad registers. A mapping made before a failure
// stays in state for Rp1EthernetRelease.
static oserr_t
__EthernetMapResetLine(
    _In_    struct Rp1Child*           child,
    _InOut_ struct Rp1Ethernet*        state,
    _In_    const struct FdtTree*      tree,
    _In_    const struct FdtResources* node)
{
    const struct FdtResources* gpio;
    struct Rp1Child*           gpioChild;
    oserr_t                    status;

    // This reset sequence requires active-low GPIO32. Reject other pins and
    // polarities before accessing the GPIO registers.
    gpio = FdtTreeNode(tree, state->Config.Reset.Controller);
    if (gpio == NULL) {
        ERROR("__EthernetMapResetLine: node %u reset controller %u is not in the device tree",
            node->NodeOffset, state->Config.Reset.Controller);
        return OS_ENOENT;
    }

    if (!FdtCompatible(&gpio->View, "raspberrypi,rp1-gpio")) {
        WARNING("__EthernetMapResetLine: node %u reset controller %u is not raspberrypi,rp1-gpio",
            node->NodeOffset, gpio->NodeOffset);
        return OS_ENOTSUPPORTED;
    }

    if (state->Config.Reset.Pin != RP1_ETHERNET_RESET_GPIO || state->Config.Reset.Flags != FDT_GPIO_ACTIVE_LOW) {
        WARNING("__EthernetMapResetLine: node %u reset line is GPIO%u with flags 0x%x, only active-low GPIO%u "
            "is supported",
            node->NodeOffset, state->Config.Reset.Pin, state->Config.Reset.Flags, RP1_ETHERNET_RESET_GPIO);
        return OS_ENOTSUPPORTED;
    }

    gpioChild = __EthernetFindChild(child->Bus, gpio->NodeOffset);
    status = __EthernetMap(
        state,
        Rp1EthernetGpioMap,
        gpioChild,
        RP1_GPIO_CONTROL_RANGE,
        RP1_GPIO32_CTRL_MINIMUM_LENGTH
    );
    if (status != OS_EOK) {
        return status;
    }

    status = __EthernetMap(state, Rp1EthernetPadsMap, gpioChild, RP1_GPIO_PADS_RANGE, RP1_GPIO32_PAD_MINIMUM_LENGTH);
    if (status != OS_EOK) {
        return status;
    }
    return OS_EOK;
}

// Steps:
// 1. Read and check the clock references (__EthernetCheckClockReferences).
// 2. Check the clock controller input (__EthernetCheckClockInput).
// 3. Map the clock registers.
// 4. When a PHY reset line exists, check and map it (__EthernetMapResetLine).
// All firmware checks for a block come before its registers are mapped.
static oserr_t
__EthernetDependencies(
    _In_    struct Rp1Child*    child,
    _InOut_ struct Rp1Ethernet* state)
{
    const struct FdtTree*          tree = child->Bus->Host->Tree;
    const struct FdtResources*     node;
    const struct FdtResources*     clock;
    struct FdtPlatformDependencies dependencies;
    struct Rp1Child*               clockChild;
    oserr_t                        status;

    node = FdtTreeNode(tree, child->Firmware.NodeOffset);
    if (node == NULL) {
        ERROR("__EthernetDependencies: device %u node %u is not in the device tree",
            child->DeviceId, child->Firmware.NodeOffset);
        return OS_ENOENT;
    }

    status = FdtPlatformLocalDependencies(tree, node->NodeOffset, &dependencies);
    if (status != OS_EOK) {
        ERROR("__EthernetDependencies: node %u clock references could not be read (%u)",
            node->NodeOffset, status);
        return status;
    }

    status = __EthernetCheckClockReferences(node, &dependencies);
    if (status != OS_EOK) {
        return status;
    }

    clock = FdtTreeNode(tree, dependencies.Entries[0].NodeOffset);
    if (clock == NULL) {
        ERROR("__EthernetDependencies: node %u clock controller %u is not in the device tree",
            node->NodeOffset, dependencies.Entries[0].NodeOffset);
        return OS_ENOENT;
    }

    status = __EthernetCheckClockInput(tree, node, clock);
    if (status != OS_EOK) {
        return status;
    }

    // The sibling devices' translated ranges give the addresses mapped by the
    // PCI host.
    clockChild = __EthernetFindChild(child->Bus, clock->NodeOffset);
    status = __EthernetMap(state, Rp1EthernetClockMap, clockChild, RP1_CLOCKS_RANGE, RP1_CLOCKS_MINIMUM_LENGTH);
    if (status != OS_EOK) {
        return status;
    }

    // GPIO mappings are needed only when a reset line is configured. A MAC
    // without one is a normal setup.
    if (!state->Config.Reset.GpioPresent) {
        TRACE("__EthernetDependencies: node %u has no PHY reset line", node->NodeOffset);
        return OS_EOK;
    }

    return __EthernetMapResetLine(child, state, tree, node);
}

static oserr_t
__EthernetClocks(
    _InOut_ struct Rp1Ethernet* state)
{
    DeviceIo_t* io = &state->Io[Rp1EthernetClockMap];
    uint32_t    values[Rp1EthernetClockRegisterCount];
    uint32_t    i;
    uint32_t    value;
    uint32_t    primary;
    oserr_t     status;

    // Firmware must have set up the shared 1 GHz SYS PLL and its 125 MHz
    // secondary output. Check both before using them for Ethernet, since
    // changing this PLL would also change clocks used by other children.
    // Each register is read once, in the order below.
    value = (uint32_t)DeviceIoRead(io, RP1_PLL_SYS_CS, 4);
    if ((value & (RP1_PLL_CS_LOCK | RP1_PLL_CS_REFDIV_MASK)) != (RP1_PLL_CS_LOCK | RP1_PLL_REFDIV_ONE)) {
        WARNING("__EthernetClocks: SYS PLL CS is 0x%x, a locked PLL with REFDIV 1 is required", value);
        return OS_ENOTSUPPORTED;
    }

    value = (uint32_t)DeviceIoRead(io, RP1_PLL_SYS_PWR, 4);
    if ((value & (RP1_PLL_PWR_PD | RP1_PLL_PWR_POSTDIVPD | RP1_PLL_PWR_VCOPD)) != 0) {
        WARNING("__EthernetClocks: SYS PLL PWR is 0x%x, the PLL, VCO or output dividers are powered down", value);
        return OS_ENOTSUPPORTED;
    }

    value = (uint32_t)DeviceIoRead(io, RP1_PLL_SYS_FBDIV_INT, 4);
    if (value != RP1_PLL_SYS_FBDIV_1GHZ) {
        WARNING("__EthernetClocks: SYS PLL FBDIV_INT is %u, %u (1 GHz) is required",
            value, RP1_PLL_SYS_FBDIV_1GHZ);
        return OS_ENOTSUPPORTED;
    }

    value = (uint32_t)DeviceIoRead(io, RP1_PLL_SYS_FBDIV_FRAC, 4);
    if (value != RP1_PLL_SYS_FBDIV_FRAC_NONE) {
        WARNING("__EthernetClocks: SYS PLL FBDIV_FRAC is 0x%x, no fraction is supported", value);
        return OS_ENOTSUPPORTED;
    }

    value = (uint32_t)DeviceIoRead(io, RP1_PLL_SYS_SEC, 4);
    if ((value & (RP1_PLL_SEC_RST | RP1_PLL_SEC_DIV_MASK)) != RP1_PLL_SYS_SEC_DIV_125MHZ) {
        WARNING("__EthernetClocks: SYS PLL SEC is 0x%x, a running 125 MHz secondary output is required", value);
        return OS_ENOTSUPPORTED;
    }

    primary = (uint32_t)DeviceIoRead(io, RP1_PLL_SYS_PRIM, 4);
    if (((primary >> RP1_PLL_PRIM_POSTDIV1_SHIFT) & RP1_PLL_PRIM_POSTDIV_MASK) *
            ((primary >> RP1_PLL_PRIM_POSTDIV2_SHIFT) & RP1_PLL_PRIM_POSTDIV_MASK) != RP1_PLL_SYS_PRIM_DIVIDER) {
        WARNING("__EthernetClocks: SYS PLL PRIM is 0x%x, the output dividers must divide by %u",
            primary, RP1_PLL_SYS_PRIM_DIVIDER);
        return OS_ENOTSUPPORTED;
    }

    value = (uint32_t)DeviceIoRead(io, RP1_CLK_SYS_CTRL, 4);
    if ((value & RP1_CLK_CTRL_SRC_MASK) != RP1_CLK_SYS_SRC_PLL_SYS) {
        WARNING("__EthernetClocks: clk_sys CTRL is 0x%x, clk_sys must run from the SYS PLL", value);
        return OS_ENOTSUPPORTED;
    }

    value = (uint32_t)DeviceIoRead(io, RP1_CLK_SYS_DIV_INT, 4);
    if (value != RP1_CLK_DIV_INT_ONE) {
        WARNING("__EthernetClocks: clk_sys DIV_INT is %u, an undivided clock is required", value);
        return OS_ENOTSUPPORTED;
    }

    // Save all affected values before the first change so stop and partial
    // setup failures can restore the firmware's clock configuration.
    for (i = 0; i < Rp1EthernetClockRegisterCount; i++) {
        state->Original[i] = (uint32_t)DeviceIoRead(io, g_ethernetRegisters[i].Offset, 4);
    }

    // Both auxiliary muxes select input zero: SYS secondary for ETH, XOSC for TSU.
    values[Rp1EthernetEthDivider] = values[Rp1EthernetTsuDivider] = RP1_CLK_DIV_INT_ONE;
    values[Rp1EthernetEthControl] =
        (state->Original[Rp1EthernetEthControl] & ~RP1_CLK_CTRL_AUXSRC_MASK) | RP1_CLK_CTRL_ENABLE;
    values[Rp1EthernetTsuControl] =
        (state->Original[Rp1EthernetTsuControl] & ~RP1_CLK_CTRL_AUXSRC_MASK) | RP1_CLK_CTRL_ENABLE;

    for (i = 0; i < Rp1EthernetClockRegisterCount; i++) {
        // Record the register before writing it. A failed readback can follow
        // a successful write, so cleanup must restore this register too.
        state->Changed = i + 1;
        status = __EthernetWrite(state, i, values[i]);
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

static oserr_t
__EthernetDelay(
    _In_ uint32_t microseconds)
{
    struct timespec interval = {
        .tv_sec = microseconds / 1000000,
        .tv_nsec = (microseconds % 1000000) * 1000
    };
    struct timespec remaining;
    int             status;

    // If sleep is interrupted, wait the remaining interval so the PHY gets
    // the full reset pulse.
    do {
        status = thrd_sleep(&interval, &remaining);
        if (status == -1) {
            interval = remaining;
        }
    } while (status == -1);

    if (status != 0) {
        ERROR("__EthernetDelay: sleep of %u us failed (%i)", microseconds, status);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

static oserr_t
__EthernetResetPhy(
    _InOut_ struct Rp1Ethernet* state)
{
    uint32_t control;
    uint32_t pad;
    oserr_t  status;

    // A MAC without a reset line has nothing to pulse. This is a normal setup.
    if (!state->Config.Reset.GpioPresent) {
        TRACE("__EthernetResetPhy: no PHY reset line");
        return OS_EOK;
    }

    // Save pin settings only on the first reset. Later resets must not replace
    // the original board state with values from an earlier pulse.
    if (state->Changed == Rp1EthernetClockRegisterCount) {
        state->Original[Rp1EthernetResetPad] =
            (uint32_t)DeviceIoRead(&state->Io[Rp1EthernetPadsMap], RP1_GPIO32_PAD, 4);
        state->Original[Rp1EthernetResetControl] =
            (uint32_t)DeviceIoRead(&state->Io[Rp1EthernetGpioMap], RP1_GPIO32_CTRL, 4);
    }

    // Enable the pad and force output low, then high. Preserve input/IRQ settings.
    // Output override avoids modifying shared GPIO output registers that other
    // children may be using. Set the low level before enabling the pad.
    pad = state->Original[Rp1EthernetResetPad] & ~RP1_PADS_OUTPUT_DISABLE;
    control = (state->Original[Rp1EthernetResetControl] &
               ~(RP1_GPIO_CTRL_OEOVER_MASK | RP1_GPIO_CTRL_OUTOVER_MASK | RP1_GPIO_CTRL_FUNCSEL_MASK)) |
              (RP1_GPIO_CTRL_OEOVER_ENABLE | RP1_GPIO_CTRL_OUTOVER_LOW | RP1_GPIO_CTRL_FUNCSEL_GPIO);
    
    // Include both pin registers before either write, since a failed write or
    // readback still requires restoring the saved values during stop.
    state->Changed = Rp1EthernetRegisterCount;
    
    status = __EthernetWrite(state, Rp1EthernetResetControl, control);
    if (status != OS_EOK) {
        return status;
    }

    status = __EthernetWrite(state, Rp1EthernetResetPad, pad);
    if (status != OS_EOK) {
        return status;
    }

    status = __EthernetDelay(state->Config.Reset.AssertUs);
    if (status != OS_EOK) {
        return status;
    }

    status = __EthernetWrite(state, Rp1EthernetResetControl, control | RP1_GPIO_CTRL_OUTOVER_LOW_TO_HIGH);
    if (status != OS_EOK) {
        return status;
    }

    // The PHY may need time after reset is released before it accepts MDIO.
    status = __EthernetDelay(state->Config.Reset.DeassertUs);
    if (status != OS_EOK) {
        return status;
    }
    return OS_EOK;
}

// Undoes a prepare request that failed at one step. If the undo also fails,
// its error is returned, since the caller must retry the cleanup first. The
// error of the failed step is logged here so it is not lost.
static oserr_t
__EthernetAbortPrepare(
    _InOut_ struct Rp1Child* child,
    _In_    const char*      step,
    _In_    oserr_t          status)
{
    oserr_t cleanup;

    cleanup = Rp1EthernetRelease(child);
    if (cleanup != OS_EOK) {
        ERROR("Rp1EthernetControl: device %u %s failed (%u), and undoing the setup failed (%u)",
            child->DeviceId, step, status, cleanup);
        return cleanup;
    }
    return status;
}

// Pulses the PHY reset line of a prepared MAC. A failed pulse blocks DMA
// and interrupt requests until the next prepare, and keeps the saved
// registers for stop and retry.
static oserr_t
__EthernetPhyResetRequest(
    _InOut_ struct Rp1Child* child,
    _In_    const void*      buffer,
    _In_    size_t           length)
{
    oserr_t status;

    if (Rp1BusIsShuttingDown(child->Bus)) {
        TRACE("__EthernetPhyResetRequest: device %u bus is shutting down", child->DeviceId);
        return OS_EBUSY;
    }

    if (buffer == NULL || length != sizeof(uint32_t) || *(const uint32_t*)buffer != 0) {
        WARNING("__EthernetPhyResetRequest: device %u PHY reset request has an invalid argument (length %zu)",
            child->DeviceId, length);
        return OS_EINVALPARAMS;
    }
    
    // Reset before prepare is a normal answer. The driver prepares first.
    if (child->Resources.State != Rp1ChildPrepared) {
        TRACE("__EthernetPhyResetRequest: device %u PHY reset before prepare", child->DeviceId);
        return OS_EBUSY;
    }

    status = __EthernetResetPhy(child->Ethernet);
    if (status != OS_EOK) {
        // A failed pulse leaves the PHY state uncertain. Block new DMA and
        // IRQ requests, but keep the saved registers for stop and retry.
        ERROR("__EthernetPhyResetRequest: device %u PHY reset failed (%u), DMA and interrupts are blocked "
            "until the next prepare", child->DeviceId, status);
        child->Resources.State = Rp1ChildNotPrepared;
        return status;
    }
    return OS_EOK;
}

// Answers the rate of clock 0 (pclk) or 1 (hclk). Both are clk_sys, and
// __EthernetClocks checked its setup during prepare. The MAC driver picks its
// MDIO clock divider from the pclk rate. tsu_clk and tx_clk have no rate known
// here, which the DDK reports as OS_ENOTSUPPORTED.
static oserr_t
__EthernetClockRateRequest(
    _In_    struct Rp1Child* child,
    _InOut_ void*            buffer,
    _In_    size_t           length)
{
    struct DeviceClockRequest* request = buffer;

    if (buffer == NULL || length != sizeof(struct DeviceClockRequest) ||
        request->Reserved != 0 || request->Rate != 0) {
        WARNING("__EthernetClockRateRequest: device %u has an invalid request (length %zu)",
            child->DeviceId, length);
        return OS_EINVALPARAMS;
    }

    // A rate before prepare is a normal answer. The driver prepares first.
    if (child->Resources.State != Rp1ChildPrepared) {
        TRACE("__EthernetClockRateRequest: device %u clock rate before prepare", child->DeviceId);
        return OS_EBUSY;
    }

    if (request->Index != RP1_ETHERNET_PCLK_INDEX && request->Index != RP1_ETHERNET_HCLK_INDEX) {
        TRACE("__EthernetClockRateRequest: device %u clock %u has no known rate", child->DeviceId, request->Index);
        return OS_ENOTSUPPORTED;
    }
    request->Rate = RP1_CLK_SYS_RATE_HZ;
    return OS_EOK;
}

// Checks the RP1 revision and runs the clock setup of DevicePrepare. A
// prepared MAC is left as it is. Any earlier setup is undone first. When a
// step fails, the setup done so far is undone by __EthernetAbortPrepare.
static oserr_t
__EthernetPrepare(
    _InOut_ struct Rp1Child* child,
    _In_    uuid_t           principal)
{
    struct Rp1Ethernet* state;
    oserr_t             status;

    if (child->Resources.State == Rp1ChildPrepared) {
        return OS_EOK;
    }

    // Complete cleanup from an earlier setup attempt before starting again.
    // The saved register values must stay available until cleanup succeeds.
    status = Rp1EthernetRelease(child);
    if (status != OS_EOK) {
        return status;
    }

    // The register sequence and clock assumptions have only been defined for C0.
    if (child->Bus->Parent->Header->Revision != RP1_REVISION_C0) {
        WARNING("__EthernetPrepare: device %u RP1 revision %u is not supported, revision %u is",
            child->DeviceId, child->Bus->Parent->Header->Revision, RP1_REVISION_C0);
        return OS_ENOTSUPPORTED;
    }

    state = calloc(1, sizeof(struct Rp1Ethernet));
    if (state == NULL) {
        ERROR("__EthernetPrepare: device %u setup state could not be allocated", child->DeviceId);
        return OS_EOOM;
    }

    state->Principal = principal;
    // Save the state before setup so Rp1EthernetRelease can undo partial work.
    // Keep it here if cleanup fails, so a later request can retry.
    child->Ethernet = state;

    // Validate firmware first, map dependencies next, then change clocks.
    // PHY reset is a separate driver request after preparation and before MDIO.
    status = FdtEthernetConfiguration(child->Bus->Host->Tree, child->Firmware.NodeOffset, &state->Config);
    if (status != OS_EOK) {
        ERROR("__EthernetPrepare: device %u node %u Ethernet configuration could not be read (%u)",
            child->DeviceId, child->Firmware.NodeOffset, status);
        return __EthernetAbortPrepare(child, "configuration", status);
    }

    status = __EthernetDependencies(child, state);
    if (status != OS_EOK) {
        return __EthernetAbortPrepare(child, "dependency check", status);
    }

    status = __EthernetClocks(state);
    if (status != OS_EOK) {
        return __EthernetAbortPrepare(child, "clock setup", status);
    }

    // Grant DMA and interrupt access only after all preparation steps succeed.
    child->Resources.State = Rp1ChildPrepared;
    return OS_EOK;
}

// Handles a DeviceStop, DeviceStart or DevicePrepare request. Stop stays
// available while the bus is shutting down. Start only checks that setup
// has completed. Prepare is done by __EthernetPrepare.
static oserr_t
__EthernetStageRequest(
    _InOut_ struct Rp1Child* child,
    _In_    uuid_t           principal,
    _In_    const void*      buffer,
    _In_    size_t           length)
{
    enum DeviceStage stage;
    oserr_t          status;

    if (buffer == NULL || length != sizeof(stage)) {
        WARNING("__EthernetStageRequest: device %u stage request has an invalid argument (length %zu)",
            child->DeviceId, length);
        return OS_EINVALPARAMS;
    }

    stage = *(const enum DeviceStage*)buffer;
    // Stop remains available while the bus is shutting down, so clients can
    // release their setup. New preparation and start requests are blocked below.
    if (stage == DeviceStop) {
        status = Rp1EthernetRelease(child);
        if (status != OS_EOK) {
            return status;
        }
        child->Resources.State = Rp1ChildNotPrepared;
        return OS_EOK;
    }

    if (Rp1BusIsShuttingDown(child->Bus)) {
        TRACE("__EthernetStageRequest: device %u bus is shutting down", child->DeviceId);
        return OS_EBUSY;
    }

    // The driver starts the MAC engine. DeviceStart only checks that clock
    // setup has completed. PHY reset requires a separate request. Start
    // before prepare is a normal answer.
    if (stage == DeviceStart) {
        if (child->Resources.State != Rp1ChildPrepared) {
            TRACE("__EthernetStageRequest: device %u start before prepare", child->DeviceId);
            return OS_EBUSY;
        }
        return OS_EOK;
    }

    if (stage != DevicePrepare) {
        WARNING("__EthernetStageRequest: device %u stage %u is not supported", child->DeviceId, stage);
        return OS_EINVALPARAMS;
    }

    return __EthernetPrepare(child, principal);
}

// Sorts a GEM request after the process checks. The caller sends only PHY
// reset, clock rate and stage requests. The process check comes first for
// all of them, so a request from another process changes nothing, also
// during a retry of failed cleanup.
oserr_t
Rp1EthernetControl(
    _InOut_ struct Rp1Child*    child,
    _In_    uuid_t              principal,
    _In_    enum OSIOCtlRequest request,
    _InOut_ void*               buffer,
    _In_    size_t              length)
{
    struct Rp1Ethernet* state = child->Ethernet;

    // If setup state exists, requests must come from the process that prepared
    // the MAC. This also applies to retries after cleanup fails.
    if (principal == UUID_INVALID) {
        WARNING("Rp1EthernetControl: device %u request %u has no process ID", child->DeviceId, request);
        return OS_EPERMISSIONS;
    }

    if (state != NULL && state->Principal != principal) {
        WARNING("Rp1EthernetControl: device %u was prepared by process %u, not by process %u",
            child->DeviceId, state->Principal, principal);
        return OS_EPERMISSIONS;
    }

    if (request == OSIOCTLREQUEST_ETHERNET_PHY_RESET) {
        return __EthernetPhyResetRequest(child, buffer, length);
    }
    if (request == OSIOCTLREQUEST_CLOCK_RATE) {
        return __EthernetClockRateRequest(child, buffer, length);
    }
    return __EthernetStageRequest(child, principal, buffer, length);
}

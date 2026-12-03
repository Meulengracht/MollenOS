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
 * What deviced does for the Ethernet MAC inside RP1 (the GEM) besides its
 * clocks: the checks of its firmware description before it is prepared, and
 * the reset pulse for its PHY, the chip that drives the cable. The clocks of
 * the MAC are started by the clock owner (clocks.c) when the dependency
 * layer prepares the device.
 */

#include <bus/rp1/ethernet.h>
#include <bus/rp1/bus.h>
#include <bus/rp1/registers.h>
#include <bus/rp1/steps.h>
#include <firmware/bindings/ethernet.h>
#include <firmware/bindings/gpio.h>
#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>
#include <threads.h>

// The Ethernet controller names four clocks in firmware: pclk, hclk, tsu_clk
// and tx_clk, in that order. pclk and hclk are both clk_sys. The clock owner
// (clocks.c) switches them when the MAC is prepared.
#define RP1_ETHERNET_CLOCK_COUNT 4

// The reset sequence below is written for the PHY reset line on GPIO32.
#define RP1_ETHERNET_RESET_GPIO  32

// The two registers of the reset line, in the order they are saved. GPIO32
// is bank 1, pin 4.
enum Rp1ResetRegister {
    Rp1ResetPad,
    Rp1ResetControl,
    Rp1ResetRegisterCount
};

/**
 * @brief How far the reset line has been driven.
 */
enum Rp1PhyResetState {
    // The line was not driven yet, and Original holds nothing. A zeroed state
    // starts here. The first pulse leaves it.
    Rp1PhyResetUntouched = 0,
    // The registers of the line are saved in Original, and every pulse so far
    // completed.
    Rp1PhyResetPulsed,
    // The registers of the line are saved in Original, and a pulse failed part
    // way, so the PHY may still be in reset. The MAC gets no DMA and no
    // interrupts until its driver prepares it again, which releases the line
    // first.
    Rp1PhyResetFailed
};

/**
 * @brief The PHY reset line of one MAC, with its saved registers.
 * Io holds one mapping per enum Rp1ResetRegister. Original is valid in every
 * state except Rp1PhyResetUntouched.
 */
struct Rp1Ethernet {
    struct DeviceEthernetConfiguration Config;
    DeviceIo_t                         Io[Rp1ResetRegisterCount];
    int                                Mapped[Rp1ResetRegisterCount];
    uint32_t                           Original[Rp1ResetRegisterCount];
    enum Rp1PhyResetState              Phy;
};

// Offset of each reset line register inside its mapping.
static const uint32_t g_resetOffsets[Rp1ResetRegisterCount] = {
    [Rp1ResetPad]     = RP1_GPIO32_PAD,
    [Rp1ResetControl] = RP1_GPIO32_CTRL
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

// Checks that the MAC uses the four C0 clocks, by name, order and ID, all
// from one clock controller. The dependency plan also holds the MAC's other
// dependencies, such as the pin state of the PHY interrupt line on a Compute
// Module 5 (eth0_irq_pins). Those are left to their owners, so only the clock
// entries are counted and checked here. They keep the order of the "clocks"
// property. Changes nothing.
static oserr_t
__EthernetCheckClockReferences(
    _In_ const struct Rp1Child*     child,
    _In_ const struct FdtResources* node)
{
    static const uint32_t               clocks[] = { RP1_CLOCK_ID_SYS, RP1_CLOCK_ID_SYS, RP1_CLOCK_ID_ETH_TSU, RP1_CLOCK_ID_ETH };
    static const char                   names[] = "pclk\0hclk\0tsu_clk\0tx_clk";
    const struct FdtPlatformDependency* found[RP1_ETHERNET_CLOCK_COUNT];
    const struct FdtPlatformDependency* plan = child->Consumer.Plan;
    unsigned int                        count = 0;
    unsigned int                        i;

    for (i = 0; i < child->Consumer.PlanCount; i++) {
        if (plan[i].Kind != FdtPlatformClock) {
            continue;
        }
        
        if (count == RP1_ETHERNET_CLOCK_COUNT) {
            WARNING("__EthernetCheckClockReferences: node %u has more than %u clock references",
                node->NodeOffset, RP1_ETHERNET_CLOCK_COUNT);
            return OS_ENOTSUPPORTED;
        }
        found[count++] = &plan[i];
    }

    // The clock rate answers and the MAC driver rely on the C0 clock layout
    // below. Check the clock names, order and IDs before any clock is started.
    if (count != RP1_ETHERNET_CLOCK_COUNT) {
        WARNING("__EthernetCheckClockReferences: node %u has %u clock references, %u are supported",
            node->NodeOffset, count, RP1_ETHERNET_CLOCK_COUNT);
        return OS_ENOTSUPPORTED;
    }

    if (node->ClockNamesLength != sizeof(names) || memcmp(node->ClockNames, names, sizeof(names))) {
        WARNING("__EthernetCheckClockReferences: node %u clock names (%u bytes) are not pclk, hclk, tsu_clk, tx_clk",
            node->NodeOffset, node->ClockNamesLength);
        return OS_ENOTSUPPORTED;
    }

    for (i = 0; i < RP1_ETHERNET_CLOCK_COUNT; i++) {
        if (found[i]->ArgumentCount != 1 || found[i]->Arguments[0] != clocks[i]) {
            WARNING("__EthernetCheckClockReferences: node %u clock %u has %u arguments (first %u), "
                "expected clock ID %u",
                node->NodeOffset, i, found[i]->ArgumentCount,
                found[i]->ArgumentCount != 0 ? found[i]->Arguments[0] : 0, clocks[i]);
            return OS_ENOTSUPPORTED;
        }

        if (found[i]->NodeOffset != found[0]->NodeOffset) {
            WARNING("__EthernetCheckClockReferences: node %u clock %u comes from node %u, clock 0 from node %u",
                node->NodeOffset, i, found[i]->NodeOffset, found[0]->NodeOffset);
            return OS_ENOTSUPPORTED;
        }
    }
    return OS_EOK;
}

// Checks that the PHY reset line is active-low GPIO32 on the RP1 GPIO block.
// The reset sequence is written for that line only. Changes nothing.
static oserr_t
__EthernetCheckResetLine(
    _In_ const struct FdtTree*                     tree,
    _In_ const struct FdtResources*                node,
    _In_ const struct DeviceEthernetConfiguration* config)
{
    const struct FdtResources* gpio;

    gpio = FdtTreeNode(tree, config->Reset.Controller);
    if (gpio == NULL) {
        ERROR("__EthernetCheckResetLine: node %u reset controller %u is not in the device tree",
            node->NodeOffset, config->Reset.Controller);
        return OS_ENOENT;
    }

    if (!FdtCompatible(&gpio->View, "raspberrypi,rp1-gpio")) {
        WARNING("__EthernetCheckResetLine: node %u reset controller %u is not raspberrypi,rp1-gpio",
            node->NodeOffset, gpio->NodeOffset);
        return OS_ENOTSUPPORTED;
    }

    if (config->Reset.Pin != RP1_ETHERNET_RESET_GPIO || config->Reset.Flags != FDT_GPIO_ACTIVE_LOW) {
        WARNING("__EthernetCheckResetLine: node %u reset line is GPIO%u with flags 0x%x, only active-low GPIO%u "
            "is supported",
            node->NodeOffset, config->Reset.Pin, config->Reset.Flags, RP1_ETHERNET_RESET_GPIO);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

oserr_t
Rp1EthernetCheckPrepare(
    _In_ const struct Rp1Child* child)
{
    const struct FdtTree*              tree = child->Bus->Host->Tree;
    const struct FdtResources*         node;
    struct DeviceEthernetConfiguration config;
    oserr_t                            status;

    node = FdtTreeNode(tree, child->Firmware.NodeOffset);
    if (node == NULL) {
        ERROR("Rp1EthernetCheckPrepare: device %u node %u is not in the device tree",
            child->DeviceId, child->Firmware.NodeOffset);
        return OS_ENOENT;
    }

    status = FdtEthernetConfiguration(tree, child->Firmware.NodeOffset, &config);
    if (status != OS_EOK) {
        ERROR("Rp1EthernetCheckPrepare: device %u node %u Ethernet configuration could not be read (%u)",
            child->DeviceId, child->Firmware.NodeOffset, status);
        return status;
    }

    status = __EthernetCheckClockReferences(child, node);
    if (status != OS_EOK) {
        return status;
    }

    // A MAC without a reset line is a normal setup.
    if (!config.Reset.GpioPresent) {
        TRACE("Rp1EthernetCheckPrepare: node %u has no PHY reset line", node->NodeOffset);
        return OS_EOK;
    }
    return __EthernetCheckResetLine(tree, node, &config);
}

// Writes one reset line register and reads it back through the same mapping.
// DeviceIoWrite returning OS_EOK only confirms the I/O write.
static oserr_t
__EthernetWrite(
    _In_ struct Rp1Ethernet*   state,
    _In_ enum Rp1ResetRegister index,
    _In_ uint32_t              value)
{
    DeviceIo_t* io = &state->Io[index];
    uint32_t    offset = g_resetOffsets[index];
    uint32_t    readback;
    oserr_t     status;

    status = DeviceIoWrite(io, offset, value, 4);
    if (status != OS_EOK) {
        ERROR("__EthernetWrite: reset register %u (offset 0x%x) write of 0x%x failed (%u)",
            (uint32_t)index, offset, value, status);
        return status;
    }

    readback = (uint32_t)DeviceIoRead(io, offset, 4);
    if (readback != value) {
        ERROR("__EthernetWrite: reset register %u (offset 0x%x) reads back 0x%x after writing 0x%x",
            (uint32_t)index, offset, readback, value);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

// Maps the control and pad registers of the reset line. The GPIO block is a
// sibling child of the same RP1, found by its firmware node offset.
static oserr_t
__EthernetMapResetLine(
    _In_    struct Rp1Child*    child,
    _InOut_ struct Rp1Ethernet* state)
{
    const struct FdtRp1Device* block = NULL;
    struct Rp1Child*           sibling;
    oserr_t                    status;

    for (sibling = child->Bus->Children; sibling != NULL; sibling = sibling->Next) {
        if (sibling->Firmware.NodeOffset == state->Config.Reset.Controller) {
            block = &sibling->Firmware;
            break;
        }
    }

    status = Rp1BlockMap(&state->Io[Rp1ResetControl], &state->Mapped[Rp1ResetControl], block,
        RP1_GPIO_CONTROL_RANGE, RP1_GPIO32_CTRL_MINIMUM_LENGTH);
    if (status != OS_EOK) {
        return status;
    }

    status = Rp1BlockMap(&state->Io[Rp1ResetPad], &state->Mapped[Rp1ResetPad], block,
        RP1_GPIO_PADS_RANGE, RP1_GPIO32_PAD_MINIMUM_LENGTH);
    if (status != OS_EOK) {
        return status;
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

// Drives the reset line low for the assert time and high again. The line is
// forced through the output override of its control register, which avoids
// the shared GPIO output registers that other children may be using.
static oserr_t
__EthernetPulse(
    _InOut_ struct Rp1Ethernet* state)
{
    uint32_t control;
    uint32_t pad;
    oserr_t  status;

    // Save pin settings only on the first reset. Later resets must not replace
    // the original board state with values from an earlier pulse. Both
    // registers count as saved before either write, since a failed write or
    // readback still requires restoring them.
    if (state->Phy == Rp1PhyResetUntouched) {
        state->Original[Rp1ResetPad] =
            (uint32_t)DeviceIoRead(&state->Io[Rp1ResetPad], g_resetOffsets[Rp1ResetPad], 4);
        state->Original[Rp1ResetControl] =
            (uint32_t)DeviceIoRead(&state->Io[Rp1ResetControl], g_resetOffsets[Rp1ResetControl], 4);
        state->Phy = Rp1PhyResetPulsed;
    }

    // Enable the pad and force output low, then high. Preserve input/IRQ settings.
    // Set the low level before enabling the pad.
    pad = state->Original[Rp1ResetPad] & ~RP1_PADS_OUTPUT_DISABLE;
    control = (state->Original[Rp1ResetControl] &
               ~(RP1_GPIO_CTRL_OEOVER_MASK | RP1_GPIO_CTRL_OUTOVER_MASK | RP1_GPIO_CTRL_FUNCSEL_MASK)) |
              (RP1_GPIO_CTRL_OEOVER_ENABLE | RP1_GPIO_CTRL_OUTOVER_LOW | RP1_GPIO_CTRL_FUNCSEL_GPIO);

    status = __EthernetWrite(state, Rp1ResetControl, control);
    if (status != OS_EOK) {
        return status;
    }

    status = __EthernetWrite(state, Rp1ResetPad, pad);
    if (status != OS_EOK) {
        return status;
    }

    status = __EthernetDelay(state->Config.Reset.AssertUs);
    if (status != OS_EOK) {
        return status;
    }

    status = __EthernetWrite(state, Rp1ResetControl, control | RP1_GPIO_CTRL_OUTOVER_LOW_TO_HIGH);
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

// Steps:
// 1. Make the reset line state on the first pulse, with the firmware
//    description of the line.
// 2. Map the registers of the line (__EthernetMapResetLine).
// 3. Pulse the line (__EthernetPulse).
// A failure in step 3 marks the PHY as unusable. The state stays for
// Rp1EthernetResetRelease, which undoes what was mapped and written.
oserr_t
Rp1EthernetResetPhy(
    _InOut_ struct Rp1Child* child)
{
    struct Rp1Ethernet* state = child->Ethernet;
    oserr_t             status;

    if (state == NULL) {
        state = calloc(1, sizeof(struct Rp1Ethernet));
        if (state == NULL) {
            ERROR("Rp1EthernetResetPhy: device %u reset line state could not be allocated (%u)",
                child->DeviceId, OS_EOOM);
            return OS_EOOM;
        }

        status = FdtEthernetConfiguration(child->Bus->Host->Tree, child->Firmware.NodeOffset, &state->Config);
        if (status != OS_EOK) {
            ERROR("Rp1EthernetResetPhy: device %u node %u Ethernet configuration could not be read (%u)",
                child->DeviceId, child->Firmware.NodeOffset, status);
            free(state);
            return status;
        }
        child->Ethernet = state;
    }

    // A MAC without a reset line has nothing to pulse. This is a normal setup.
    if (!state->Config.Reset.GpioPresent) {
        TRACE("Rp1EthernetResetPhy: device %u has no PHY reset line", child->DeviceId);
        return OS_EOK;
    }

    // Nothing is driven before both registers are mapped, so a mapping that
    // fails leaves the PHY as it was.
    status = __EthernetMapResetLine(child, state);
    if (status != OS_EOK) {
        ERROR("Rp1EthernetResetPhy: device %u reset line registers could not be mapped (%u)",
            child->DeviceId, status);
        return status;
    }

    status = __EthernetPulse(state);
    if (status != OS_EOK) {
        // A failed pulse leaves the PHY state uncertain. Block new DMA and
        // IRQ requests, but keep the saved registers for stop and retry.
        ERROR("Rp1EthernetResetPhy: device %u PHY reset failed (%u), DMA and interrupts are blocked "
            "until the next prepare", child->DeviceId, status);
        state->Phy = Rp1PhyResetFailed;
        return status;
    }
    return OS_EOK;
}

int
Rp1EthernetResetFailed(
    _In_ const struct Rp1Child* child)
{
    return child->Ethernet != NULL && child->Ethernet->Phy == Rp1PhyResetFailed;
}

oserr_t
Rp1EthernetResetRelease(
    _InOut_ struct Rp1Child* child)
{
    struct Rp1Ethernet* state = child->Ethernet;
    oserr_t             status;
    unsigned int        i;

    if (state == NULL) {
        return OS_EOK;
    }

    // Restore the saved registers in reverse order and verify each write. On
    // failure, keep the state and mappings so the next stop request can try
    // again. Both writes are repeated then, which is harmless.
    if (state->Phy != Rp1PhyResetUntouched) {
        for (i = Rp1ResetRegisterCount; i != 0; i--) {
            status = __EthernetWrite(state, (enum Rp1ResetRegister)(i - 1), state->Original[i - 1]);
            if (status != OS_EOK) {
                ERROR("Rp1EthernetResetRelease: device %u reset register %u could not be restored (%u)",
                    child->DeviceId, i - 1, status);
                return status;
            }
        }
        state->Phy = Rp1PhyResetUntouched;
    }

    // Register restoration still needs these mappings, so release them only
    // after every saved value has been written back.
    for (i = Rp1ResetRegisterCount; i != 0; i--) {
        status = Rp1BlockUnmap(&state->Io[i - 1], &state->Mapped[i - 1]);
        if (status != OS_EOK) {
            ERROR("Rp1EthernetResetRelease: device %u mapping %u could not be released (%u)",
                child->DeviceId, i - 1, status);
            return status;
        }
    }

    free(state);
    child->Ethernet = NULL;
    return OS_EOK;
}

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
 * RP1 UART setup on DevicePrepare, its undo on DeviceStop, and the clock rate
 * answer for the PL011 driver.
 *
 * The firmware resets RP1 before the kernel starts (unless enable_rp1_uart=1,
 * which only VALI_RPI5_EARLY_SERIAL builds set, and those never start the RP1
 * host). After that reset clk_uart is stopped and GPIO 14 and 15 have no
 * function, so nothing reaches the pins until both are set up here.
 *
 * Setup is a list of steps. Each step is one read-modify-write of one 32-bit
 * register: the bits in Clear are cleared, the bits in Set are set, and the
 * value read before the write is saved. A register can appear in more than
 * one step. Undo writes the saved values back in reverse order, so every
 * register ends with the value it had before the first step.
 */

//#define __TRACE

#include <bus/rp1/serial.h>
#include <bus/rp1/bus.h>
#include <bus/rp1/registers.h>
#include <bus/rp1/runtime.h>
#include <bus/pci/device.h>
#include <firmware/bindings/dependencies.h>
#include <core/io.h>
#include <ddk/devices/clock.h>
#include <ddk/utils.h>
#include <fdt/reader.h>
#include <stdlib.h>
#include <string.h>

// The UART node names two clocks: "uartclk" (clk_uart) first, then
// "apb_pclk" (the register clock). Only the first is set up here. The
// register clock runs whenever RP1 runs.
#define RP1_SERIAL_UART_CLOCK_INDEX 0U

// One fixed clock reference (a 4-byte phandle) is the only input of the
// clock controller node: the crystal.
#define RP1_SERIAL_CLOCKS_INPUT_LENGTH 4U

// The pin groups may set TX, RX, CTS and RTS. Each pin takes two steps (pad,
// then function), and the clock takes four.
#define RP1_SERIAL_MAX_PINS   4U
#define RP1_SERIAL_CLOCK_STEPS 4U
#define RP1_SERIAL_MAX_STEPS  (RP1_SERIAL_CLOCK_STEPS + 2U * RP1_SERIAL_MAX_PINS)

// The "pins" property names lines as "gpio" followed by the number.
#define RP1_SERIAL_PIN_PREFIX "gpio"

// Register mappings held by the UART setup.
enum Rp1SerialMapping {
    Rp1SerialClockMap,
    Rp1SerialGpioMap,
    Rp1SerialPadsMap,
    Rp1SerialMapCount
};

/**
 * @brief One read-modify-write of a register. Original holds the value read
 * just before the write, and is valid once the step has been counted in
 * Rp1Serial.Changed.
 */
struct Rp1SerialStep {
    enum Rp1SerialMapping Map;
    uint32_t              Offset;
    uint32_t              Clear;
    uint32_t              Set;
    uint32_t              Original;
};

/**
 * @brief Bias resistor that a pin entry asks for. Unset leaves the PULL
 * field of the pad as it is.
 */
enum Rp1SerialBias {
    Rp1SerialBiasUnset = 0,
    Rp1SerialBiasNone,
    Rp1SerialBiasPullUp,
    Rp1SerialBiasPullDown
};

/**
 * @brief One line of the pin group, as decoded from the firmware.
 */
struct Rp1SerialPin {
    uint32_t           Gpio;
    enum Rp1SerialBias Bias;
};

/**
 * @brief UART setup for one driver, with saved registers for cleanup.
 * Io holds one mapping per enum Rp1SerialMapping. Steps lists every planned
 * register change in the order they are made. Changed counts the steps from
 * the start that may need restoring, including a write whose readback
 * failed. ClockRate is the clk_uart rate in Hz once the clock runs.
 * Whether setup has completed is the child's Resources.State: it is
 * Rp1ChildPrepared exactly while this setup is complete and usable.
 */
struct Rp1Serial {
    uuid_t               Principal;
    uint64_t             ClockRate;
    DeviceIo_t           Io[Rp1SerialMapCount];
    int                  Mapped[Rp1SerialMapCount];
    struct Rp1SerialStep Steps[RP1_SERIAL_MAX_STEPS];
    uint32_t             StepCount;
    uint32_t             Changed;
};

/**
 * @brief Pin groups decoded by __SerialVisitPinGroup. Pins collects the lines
 * of every group of the node. Group is the group being read, and GroupDepth
 * its depth in the tree, so its direct children are at GroupDepth + 1.
 * Status holds the first error.
 */
struct __SerialPinWalk {
    uint32_t            Group;
    int                 GroupDepth;
    struct Rp1SerialPin Pins[RP1_SERIAL_MAX_PINS];
    uint32_t            PinCount;
    oserr_t             Status;
};

int
Rp1SerialIsDevice(
    _In_ const struct Rp1Child* child)
{
    return FdtStringListContains(child->Firmware.Compatible, child->Firmware.CompatibleLength, "arm,pl011-axi");
}

oserr_t
Rp1SerialStatus(
    _In_ const struct Rp1Child* child,
    _In_ uuid_t                 principal)
{
    // Other RP1 children do not use this preparation path.
    if (!Rp1SerialIsDevice(child)) {
        return OS_EOK;
    }

    // A bus that is shutting down, or a UART that is not prepared yet, is a
    // normal answer. The driver prepares first.
    if (Rp1BusIsShuttingDown(child->Bus)) {
        TRACE("Rp1SerialStatus: device %u bus is shutting down", child->DeviceId);
        return OS_EBUSY;
    }

    // Rp1ChildPrepared implies that child->Serial holds completed setup.
    if (!Rp1BusIsSetUp(child->Bus) || child->Resources.State != Rp1ChildPrepared) {
        TRACE("Rp1SerialStatus: device %u is not prepared", child->DeviceId);
        return OS_EBUSY;
    }

    // Internal queries may omit the process ID. Requests from a driver must
    // come from the process that prepared the UART.
    if (principal != UUID_INVALID && principal != child->Serial->Principal) {
        WARNING("Rp1SerialStatus: device %u was prepared by process %u, not by process %u",
            child->DeviceId, child->Serial->Principal, principal);
        return OS_EPERMISSIONS;
    }
    return OS_EOK;
}

// Writes one register and reads it back through the same mapping.
// DeviceIoWrite returning OS_EOK only confirms the I/O write.
static oserr_t
__SerialWrite(
    _In_ struct Rp1Serial*           state,
    _In_ const struct Rp1SerialStep* step,
    _In_ uint32_t                    value)
{
    DeviceIo_t* io = &state->Io[step->Map];
    uint32_t    readback;
    oserr_t     status;

    status = DeviceIoWrite(io, step->Offset, value, 4);
    if (status != OS_EOK) {
        ERROR("__SerialWrite: mapping %u offset 0x%x write of 0x%x failed (%u)",
            step->Map, step->Offset, value, status);
        return status;
    }

    readback = (uint32_t)DeviceIoRead(io, step->Offset, 4);
    if (readback != value) {
        ERROR("__SerialWrite: mapping %u offset 0x%x reads back 0x%x after writing 0x%x",
            step->Map, step->Offset, readback, value);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

oserr_t
Rp1SerialRelease(
    _InOut_ struct Rp1Child* child)
{
    struct Rp1Serial* state = child->Serial;
    oserr_t           status;
    uint32_t          i;

    if (state == NULL) {
        return OS_EOK;
    }

    // The interrupt source must go before the clock stops, or a late
    // interrupt would reach a port without a clock. Until then the request
    // fails and can be retried.
    if (Rp1RuntimeChildHoldsSource(child)) {
        WARNING("Rp1SerialRelease: device %u still holds an interrupt source", child->DeviceId);
        return OS_EBUSY;
    }

    // Block further use before the clock and pins change back.
    child->Resources.State = Rp1ChildNotPrepared;

    // Restore in reverse order. On failure, keep the state and mappings so
    // the next stop request continues from this step.
    while (state->Changed != 0) {
        i = state->Changed - 1;
        status = __SerialWrite(state, &state->Steps[i], state->Steps[i].Original);
        if (status != OS_EOK) {
            ERROR("Rp1SerialRelease: device %u could not restore step %u (%u)", child->DeviceId, i, status);
            return status;
        }
        state->Changed--;
    }

    // The restore above still needs the mappings, so they go last.
    for (i = Rp1SerialMapCount; i != 0; i--) {
        status = DmIoRelease(&state->Io[i - 1], &state->Mapped[i - 1]);
        if (status != OS_EOK) {
            ERROR("Rp1SerialRelease: device %u mapping %u could not be released (%u)",
                child->DeviceId, i - 1, status);
            return status;
        }
    }

    free(state);
    child->Serial = NULL;
    return OS_EOK;
}

static struct Rp1Child*
__SerialFindChild(
    _In_ struct Rp1Bus* bus,
    _In_ uint32_t       node)
{
    struct Rp1Child* child;

    // The caller must hold Bus->Lock. The clock and GPIO blocks are sibling
    // children of the same RP1, found by their firmware node offset.
    for (child = bus->Children; child != NULL; child = child->Next) {
        if (child->Firmware.NodeOffset == node) {
            return child;
        }
    }
    return NULL;
}

static oserr_t
__SerialMap(
    _InOut_ struct Rp1Serial*     state,
    _In_    enum Rp1SerialMapping index,
    _In_    struct Rp1Child*      sibling,
    _In_    unsigned int          reg,
    _In_    uint64_t              minimum)
{
    const struct FdtRp1Range* range;
    oserr_t                   status;

    // Register offsets used here are fixed for each block. Reject a missing
    // or short firmware range before mapping it.
    if (sibling == NULL) {
        ERROR("__SerialMap: mapping %u has no RP1 device in the firmware description", index);
        return OS_ENOENT;
    }

    if (reg >= sibling->Firmware.RegisterCount) {
        ERROR("__SerialMap: node %u has %u register ranges, range %u is needed",
            sibling->Firmware.NodeOffset, sibling->Firmware.RegisterCount, reg);
        return OS_ENOENT;
    }

    range = &sibling->Firmware.Registers[reg];
    if (range->Length < minimum) {
        ERROR("__SerialMap: node %u range %u is 0x%llx bytes, at least 0x%llx are needed",
            sibling->Firmware.NodeOffset, reg, (unsigned long long)range->Length,
            (unsigned long long)minimum);
        return OS_EINVALPARAMS;
    }

    status = DmIoCreateMemory(&state->Io[index], range->Base, range->Length);
    if (status != OS_EOK) {
        ERROR("__SerialMap: node %u range %u at 0x%llx could not be registered (%u)",
            sibling->Firmware.NodeOffset, reg, (unsigned long long)range->Base, status);
        return status;
    }

    // Keep the registration if mapping fails. Release uses the handle and
    // the Mapped flag to find what needs cleanup.
    status = DeviceIoAcquire(&state->Io[index]);
    if (status != OS_EOK) {
        ERROR("__SerialMap: node %u range %u at 0x%llx could not be mapped (%u)",
            sibling->Firmware.NodeOffset, reg, (unsigned long long)range->Base, status);
        return status;
    }
    state->Mapped[index] = 1;
    return OS_EOK;
}

static void
__SerialAddStep(
    _InOut_ struct Rp1Serial*     state,
    _In_    enum Rp1SerialMapping map,
    _In_    uint32_t              offset,
    _In_    uint32_t              clear,
    _In_    uint32_t              set)
{
    // The step limit covers the largest group __SerialReadPins accepts, so
    // the list cannot fill up here.
    state->Steps[state->StepCount++] = (struct Rp1SerialStep) {
        .Map = map,
        .Offset = offset,
        .Clear = clear,
        .Set = set
    };
}

// Checks that clock 0 of the node is clk_uart of an RP1 clock controller,
// named "uartclk", and that the controller's only input is a fixed clock
// that clk_uart may pass through undivided. Stores that rate as the UART
// clock rate. Changes nothing.
static oserr_t
__SerialCheckClock(
    _In_    const struct FdtTree*               tree,
    _In_    const struct FdtResources*          node,
    _In_    const struct FdtPlatformDependencies* dependencies,
    _Out_   const struct FdtResources**         controllerOut,
    _InOut_ struct Rp1Serial*                   state)
{
    const struct FdtPlatformDependency* uartClock = NULL;
    const struct FdtResources*          controller;
    struct FdtResources                 oscillator;
    uint32_t                            position = 0;
    uint32_t                            index;
    uint32_t                            count;
    uint32_t                            rate;
    oserr_t                             status;

    // Dependencies list the node's clocks in the order of its "clocks"
    // property, mixed with its other dependencies.
    for (uint32_t i = 0; i < dependencies->Count; i++) {
        if (dependencies->Entries[i].Kind != FdtPlatformClock) {
            continue;
        }
        if (position++ == RP1_SERIAL_UART_CLOCK_INDEX) {
            uartClock = &dependencies->Entries[i];
        }
    }

    if (uartClock == NULL) {
        WARNING("__SerialCheckClock: node %u names no clocks", node->NodeOffset);
        return OS_ENOTSUPPORTED;
    }

    status = FdtNameIndex(node->ClockNames, node->ClockNamesLength, "uartclk", &index, &count);
    if (status != OS_EOK || index != RP1_SERIAL_UART_CLOCK_INDEX) {
        WARNING("__SerialCheckClock: node %u has no \"uartclk\" as its first clock name (%u)",
            node->NodeOffset, status);
        return OS_ENOTSUPPORTED;
    }

    if (uartClock->ArgumentCount != 1 || uartClock->Arguments[0] != RP1_CLOCK_ID_UART) {
        WARNING("__SerialCheckClock: node %u clock 0 has %u arguments (first %u), clock ID %u is supported",
            node->NodeOffset, uartClock->ArgumentCount,
            uartClock->ArgumentCount != 0 ? uartClock->Arguments[0] : 0, RP1_CLOCK_ID_UART);
        return OS_ENOTSUPPORTED;
    }

    controller = FdtTreeNode(tree, uartClock->NodeOffset);
    if (controller == NULL) {
        ERROR("__SerialCheckClock: node %u clock controller %u is not in the device tree",
            node->NodeOffset, uartClock->NodeOffset);
        return OS_ENOENT;
    }

    if (!FdtCompatible(&controller->View, "raspberrypi,rp1-clocks")) {
        WARNING("__SerialCheckClock: node %u clock controller %u is not raspberrypi,rp1-clocks",
            node->NodeOffset, controller->NodeOffset);
        return OS_ENOTSUPPORTED;
    }

    if (controller->ClocksLength != RP1_SERIAL_CLOCKS_INPUT_LENGTH) {
        WARNING("__SerialCheckClock: clock controller %u input list is %u bytes, one reference (%u bytes) "
            "is supported", controller->NodeOffset, controller->ClocksLength, RP1_SERIAL_CLOCKS_INPUT_LENGTH);
        return OS_ENOTSUPPORTED;
    }

    status = FdtFindResources(tree, FdtReadBe32(controller->Clocks), &oscillator);
    if (status != OS_EOK) {
        ERROR("__SerialCheckClock: clock controller %u input 0x%x could not be found (%u)",
            controller->NodeOffset, FdtReadBe32(controller->Clocks), status);
        return status;
    }

    status = FdtFixedClockRate(&oscillator.View, &rate);
    if (status != OS_EOK) {
        WARNING("__SerialCheckClock: clock controller %u input %u is not a fixed clock (%u)",
            controller->NodeOffset, oscillator.NodeOffset, status);
        return OS_ENOTSUPPORTED;
    }

    // clk_uart runs from the crystal with a divider of 1, so its rate is the
    // crystal rate. Linux never runs it faster than 100 MHz.
    if (rate == 0 || rate > RP1_CLK_UART_MAX_RATE_HZ) {
        WARNING("__SerialCheckClock: clock controller %u input runs at %u Hz, 1 to %u Hz is supported",
            controller->NodeOffset, rate, RP1_CLK_UART_MAX_RATE_HZ);
        return OS_ENOTSUPPORTED;
    }

    state->ClockRate = rate;
    *controllerOut = controller;
    return OS_EOK;
}

// Reads a pin name such as "gpio14" and checks that it is a UART0 line.
static oserr_t
__SerialPinNumber(
    _In_  const char* name,
    _In_  uint32_t    group,
    _Out_ uint32_t*   gpio)
{
    size_t   prefix = strlen(RP1_SERIAL_PIN_PREFIX);
    uint32_t number = 0;

    if (strncmp(name, RP1_SERIAL_PIN_PREFIX, prefix) != 0 || name[prefix] == '\0') {
        WARNING("__SerialPinNumber: pin group %u names pin \"%s\", expected gpio<number>", group, name);
        return OS_ENOTSUPPORTED;
    }

    // At most two digits, which covers every RP1 line.
    for (size_t i = prefix; name[i] != '\0'; i++) {
        if (name[i] < '0' || name[i] > '9' || i - prefix >= 2) {
            WARNING("__SerialPinNumber: pin group %u names pin \"%s\", expected gpio<number>", group, name);
            return OS_ENOTSUPPORTED;
        }
        number = number * 10U + (uint32_t)(name[i] - '0');
    }

    if (number < RP1_GPIO_UART0_FIRST || number > RP1_GPIO_UART0_LAST) {
        WARNING("__SerialPinNumber: pin group %u names GPIO %u, only UART0 on GPIO %u to %u is supported",
            group, number, RP1_GPIO_UART0_FIRST, RP1_GPIO_UART0_LAST);
        return OS_ENOTSUPPORTED;
    }

    *gpio = number;
    return OS_EOK;
}

// Reads the bias properties of one pin entry. More than one is invalid.
static oserr_t
__SerialPinBias(
    _In_  const struct FdtResources* entry,
    _Out_ enum Rp1SerialBias*        bias)
{
    static const struct {
        const char*        Name;
        enum Rp1SerialBias Bias;
    } properties[] = {
        { "bias-disable", Rp1SerialBiasNone },
        { "bias-pull-up", Rp1SerialBiasPullUp },
        { "bias-pull-down", Rp1SerialBiasPullDown }
    };
    uint32_t length;

    // assume no bias is set unless a property indicates otherwise
    *bias = Rp1SerialBiasUnset;

    for (size_t i = 0; i < sizeof(properties) / sizeof(properties[0]); i++) {
        if (FdtProperty(&entry->View, properties[i].Name, &length) == NULL) {
            continue;
        }
        if (*bias != Rp1SerialBiasUnset) {
            WARNING("__SerialPinBias: pin entry %u names more than one bias", entry->NodeOffset);
            return OS_EINVALPARAMS;
        }
        *bias = properties[i].Bias;
    }
    return OS_EOK;
}

// Decodes one pin entry: "function" must be "uart0", and "pins" lists one or
// more lines from GPIO 14 to 17. Each line is added once.
static oserr_t
__SerialPinEntry(
    _InOut_ struct __SerialPinWalk*    walk,
    _In_    const struct FdtResources* entry)
{
    const char*        function;
    const char*        pins;
    uint32_t           functionLength;
    uint32_t           pinsLength;
    uint32_t           offset = 0;
    uint32_t           gpio;
    enum Rp1SerialBias bias;
    oserr_t            status;

    function = (const char*)FdtProperty(&entry->View, "function", &functionLength);
    if (function == NULL || functionLength == 0 || function[functionLength - 1] != '\0' ||
        strcmp(function, "uart0") != 0) {
        WARNING("__SerialPinEntry: pin entry %u has no function \"uart0\", other functions are not supported",
            entry->NodeOffset);
        return OS_ENOTSUPPORTED;
    }

    pins = (const char*)FdtProperty(&entry->View, "pins", &pinsLength);
    if (pins == NULL || pinsLength == 0 || pins[pinsLength - 1] != '\0') {
        WARNING("__SerialPinEntry: pin entry %u has no valid \"pins\" list", entry->NodeOffset);
        return OS_EINVALPARAMS;
    }

    status = __SerialPinBias(entry, &bias);
    if (status != OS_EOK) {
        return status;
    }

    // "pins" holds zero-terminated names back to back. The last byte is a
    // zero, checked above, so every name ends inside the property.
    while (offset < pinsLength) {
        status = __SerialPinNumber(pins + offset, walk->Group, &gpio);
        if (status != OS_EOK) {
            return status;
        }

        for (uint32_t i = 0; i < walk->PinCount; i++) {
            if (walk->Pins[i].Gpio == gpio) {
                WARNING("__SerialPinEntry: pin group %u names GPIO %u, which is already set by this node",
                    walk->Group, gpio);
                return OS_EINVALPARAMS;
            }
        }

        // Four distinct lines from 14 to 17 fill the table exactly, so a
        // fifth line is always a repeat and was refused above.
        walk->Pins[walk->PinCount++] = (struct Rp1SerialPin) { .Gpio = gpio, .Bias = bias };
        offset += (uint32_t)strlen(pins + offset) + 1U;
    }
    return OS_EOK;
}

// FdtVisitSubtree callback for the pin group. The group node comes first.
// Its direct children are the pin entries. Deeper nodes are not supported.
// A group node that holds "function" and "pins" itself, with no children, is
// a valid layout too, but no RP1 tree uses it, so it is refused as a group
// without pins.
static void
__SerialVisitPinGroup(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ void*                      context)
{
    struct __SerialPinWalk* walk = context;

    if (walk->Status != OS_EOK) {
        return;
    }

    if (nodes[depth].NodeOffset == walk->Group) {
        walk->GroupDepth = depth;
        return;
    }

    if (depth != walk->GroupDepth + 1) {
        WARNING("__SerialVisitPinGroup: pin group %u has nested node %u, which is not supported",
            walk->Group, nodes[depth].NodeOffset);
        walk->Status = OS_ENOTSUPPORTED;
        return;
    }
    walk->Status = __SerialPinEntry(walk, &nodes[depth]);
}

// Checks that the controller of one pin group is the RP1 GPIO block, and
// that every group of the node has the same one.
static oserr_t
__SerialCheckPinController(
    _In_    const struct FdtTree*               tree,
    _In_    const struct FdtResources*          node,
    _In_    const struct FdtPlatformDependency* pins,
    _InOut_ const struct FdtResources**         controller)
{
    const struct FdtResources* groupController;

    groupController = FdtTreeNode(tree, pins->NodeOffset);
    if (groupController == NULL) {
        ERROR("__SerialCheckPinController: node %u pin controller %u is not in the device tree",
            node->NodeOffset, pins->NodeOffset);
        return OS_ENOENT;
    }

    if (!FdtCompatible(&groupController->View, "raspberrypi,rp1-gpio")) {
        WARNING("__SerialCheckPinController: node %u pin controller %u is not raspberrypi,rp1-gpio",
            node->NodeOffset, groupController->NodeOffset);
        return OS_ENOTSUPPORTED;
    }

    if (*controller != NULL && (*controller)->NodeOffset != groupController->NodeOffset) {
        WARNING("__SerialCheckPinController: node %u pin groups use controllers %u and %u, one is supported",
            node->NodeOffset, (*controller)->NodeOffset, groupController->NodeOffset);
        return OS_ENOTSUPPORTED;
    }
    *controller = groupController;
    return OS_EOK;
}

// Decodes every group of the node's default pin state. The uart0-pi5 overlay
// names one group for TX and RX, and a second one for CTS and RTS when its
// ctsrts option is used. A node without a pin state needs no pin setup, and
// the walk then holds no pins.
static oserr_t
__SerialReadPins(
    _In_  const struct FdtTree*                 tree,
    _In_  const struct FdtResources*            node,
    _In_  const struct FdtPlatformDependencies* dependencies,
    _Out_ struct __SerialPinWalk*               walk,
    _Out_ const struct FdtResources**           controllerOut)
{
    const struct FdtResources* controller = NULL;
    oserr_t                    status;

    memset(walk, 0, sizeof(struct __SerialPinWalk));

    // zero the controller always
    *controllerOut = NULL;

    for (uint32_t i = 0; i < dependencies->Count; i++) {
        const struct FdtPlatformDependency* pins = &dependencies->Entries[i];

        if (pins->Kind != FdtPlatformPins) {
            continue;
        }

        status = __SerialCheckPinController(tree, node, pins, &controller);
        if (status != OS_EOK) {
            return status;
        }

        // The pin list of the walk carries over between groups, so a line
        // named by two groups is refused as a repeat.
        walk->Group = pins->Arguments[0];
        walk->GroupDepth = 0;
        walk->Status = OS_EOK;
        status = FdtVisitSubtree(tree, walk->Group, __SerialVisitPinGroup, walk);
        if (status != OS_EOK) {
            ERROR("__SerialReadPins: node %u pin group %u could not be read (%u)",
                node->NodeOffset, walk->Group, status);
            return status;
        }

        if (walk->Status != OS_EOK) {
            return walk->Status;
        }
    }

    if (controller == NULL) {
        NOTICE("__SerialReadPins: node %u names no pin group, the pins are left as they are", node->NodeOffset);
        return OS_EOK;
    }

    if (walk->PinCount == 0) {
        WARNING("__SerialReadPins: node %u pin groups name no pins", node->NodeOffset);
        return OS_EINVALPARAMS;
    }
    
    *controllerOut = controller;
    return OS_EOK;
}

// Plans the clock steps. The clock stops before its input changes, because
// the auxiliary input switch is not glitch-free, and starts again last.
static void
__SerialPlanClock(
    _InOut_ struct Rp1Serial* state)
{
    __SerialAddStep(state, Rp1SerialClockMap, RP1_CLK_UART_CTRL, RP1_CLK_CTRL_ENABLE, 0);
    __SerialAddStep(state, Rp1SerialClockMap, RP1_CLK_UART_CTRL, RP1_CLK_CTRL_AUXSRC_MASK, RP1_CLK_UART_AUXSRC_XOSC);
    __SerialAddStep(state, Rp1SerialClockMap, RP1_CLK_UART_DIV_INT, RP1_CLK_UART_DIV_INT_MASK, RP1_CLK_DIV_INT_ONE);
    __SerialAddStep(state, Rp1SerialClockMap, RP1_CLK_UART_CTRL, 0, RP1_CLK_CTRL_ENABLE);
}

// Plans the pin steps. The pad is set before the function, so the line
// already has its input enabled and its bias set when UART0 takes it over.
// This matches what Linux does when it selects a pin function: input on,
// output driver on, output and output-enable overrides back to the function.
static void
__SerialPlanPins(
    _InOut_ struct Rp1Serial*             state,
    _In_    const struct __SerialPinWalk* walk)
{
    static const uint32_t pulls[] = {
        [Rp1SerialBiasNone] = RP1_PADS_PULL_NONE,
        [Rp1SerialBiasPullUp] = RP1_PADS_PULL_UP,
        [Rp1SerialBiasPullDown] = RP1_PADS_PULL_DOWN
    };

    for (uint32_t i = 0; i < walk->PinCount; i++) {
        const struct Rp1SerialPin* pin = &walk->Pins[i];
        uint32_t                   clear = RP1_PADS_OUTPUT_DISABLE;
        uint32_t                   set = RP1_PADS_INPUT_ENABLE;

        if (pin->Bias != Rp1SerialBiasUnset) {
            clear |= RP1_PADS_PULL_MASK;
            set |= pulls[pin->Bias];
        }

        __SerialAddStep(state, Rp1SerialPadsMap, RP1_PADS_GPIO(0U, pin->Gpio), clear, set);
        __SerialAddStep(
            state,
            Rp1SerialGpioMap,
            RP1_GPIO_CTRL(0U, pin->Gpio),
            RP1_GPIO_CTRL_FUNCSEL_MASK | RP1_GPIO_CTRL_OUTOVER_MASK | RP1_GPIO_CTRL_OEOVER_MASK,
            RP1_GPIO_CTRL_FUNCSEL_UART0
        );
    }
}

// Steps:
// 1. Read the node's dependencies.
// 2. Check the UART clock (__SerialCheckClock) and the pin groups
//    (__SerialReadPins). Nothing is mapped before both are accepted.
// 3. Map the clock block, and the GPIO blocks when there are pins.
// 4. Plan the register steps.
static oserr_t
__SerialDependencies(
    _In_    struct Rp1Child*  child,
    _InOut_ struct Rp1Serial* state)
{
    const struct FdtTree*          tree = child->Bus->Host->Tree;
    const struct FdtResources*     node;
    const struct FdtResources*     clockController;
    const struct FdtResources*     pinController;
    struct FdtPlatformDependencies dependencies;
    struct __SerialPinWalk         pins;
    struct Rp1Child*               gpioChild;
    oserr_t                        status;

    node = FdtTreeNode(tree, child->Firmware.NodeOffset);
    if (node == NULL) {
        ERROR("__SerialDependencies: device %u node %u is not in the device tree",
            child->DeviceId, child->Firmware.NodeOffset);
        return OS_ENOENT;
    }

    status = FdtPlatformLocalDependencies(tree, node->NodeOffset, &dependencies);
    if (status != OS_EOK) {
        ERROR("__SerialDependencies: node %u dependencies could not be read (%u)", node->NodeOffset, status);
        return status;
    }

    status = __SerialCheckClock(tree, node, &dependencies, &clockController, state);
    if (status != OS_EOK) {
        return status;
    }

    status = __SerialReadPins(tree, node, &dependencies, &pins, &pinController);
    if (status != OS_EOK) {
        return status;
    }

    status = __SerialMap(
        state,
        Rp1SerialClockMap,
        __SerialFindChild(child->Bus, clockController->NodeOffset),
        RP1_CLOCKS_RANGE,
        RP1_CLOCKS_UART_MINIMUM_LENGTH
    );
    if (status != OS_EOK) {
        return status;
    }
    __SerialPlanClock(state);

    if (pins.PinCount == 0) {
        return OS_EOK;
    }

    gpioChild = __SerialFindChild(child->Bus, pinController->NodeOffset);
    status = __SerialMap(
        state,
        Rp1SerialGpioMap,
        gpioChild,
        RP1_GPIO_CONTROL_RANGE,
        RP1_GPIO_UART0_CTRL_MINIMUM_LENGTH
    );
    if (status != OS_EOK) {
        return status;
    }

    status = __SerialMap(state, Rp1SerialPadsMap, gpioChild, RP1_GPIO_PADS_RANGE, RP1_GPIO_UART0_PAD_MINIMUM_LENGTH);
    if (status != OS_EOK) {
        return status;
    }
    __SerialPlanPins(state, &pins);
    return OS_EOK;
}

// Runs the planned steps in order. Each step is counted in Changed before
// its write, because a failed readback can follow a write that did land.
static oserr_t
__SerialApply(
    _InOut_ struct Rp1Serial* state)
{
    struct Rp1SerialStep* step;
    uint32_t              value;
    oserr_t               status;

    for (uint32_t i = 0; i < state->StepCount; i++) {
        step = &state->Steps[i];
        step->Original = (uint32_t)DeviceIoRead(&state->Io[step->Map], step->Offset, 4);
        value = (step->Original & ~step->Clear) | step->Set;

        state->Changed = i + 1;
        status = __SerialWrite(state, step, value);
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

// Undoes a prepare that failed at one step. If the undo also fails, its
// error is returned, since the caller must retry the cleanup first. The
// error of the failed step is logged here so it is not lost.
static oserr_t
__SerialAbortPrepare(
    _InOut_ struct Rp1Child* child,
    _In_    const char*      step,
    _In_    oserr_t          status)
{
    oserr_t cleanup;

    cleanup = Rp1SerialRelease(child);
    if (cleanup != OS_EOK) {
        ERROR("Rp1SerialControl: device %u %s failed (%u), and undoing the setup failed (%u)",
            child->DeviceId, step, status, cleanup);
        return cleanup;
    }
    return status;
}

// Refuses the setup when another UART of the bus holds clk_uart. The caller
// must hold Bus->Lock.
static oserr_t
__SerialCheckClockFree(
    _In_ struct Rp1Child* child)
{
    struct Rp1Child* sibling;

    for (sibling = child->Bus->Children; sibling != NULL; sibling = sibling->Next) {
        if (sibling != child && sibling->Serial != NULL) {
            WARNING("__SerialCheckClockFree: device %u cannot be prepared while device %u uses clk_uart, "
                "one RP1 UART at a time is supported", child->DeviceId, sibling->DeviceId);
            return OS_EBUSY;
        }
    }
    return OS_EOK;
}

// Checks the RP1 revision and runs the setup of DevicePrepare. A prepared
// UART is left as it is. Any earlier setup is undone first.
static oserr_t
__SerialPrepare(
    _InOut_ struct Rp1Child* child,
    _In_    uuid_t           principal)
{
    struct Rp1Serial* state;
    oserr_t           status;

    if (child->Resources.State == Rp1ChildPrepared) {
        return OS_EOK;
    }

    // Finish cleanup of an earlier attempt before starting again. The saved
    // register values must stay until that cleanup succeeds.
    status = Rp1SerialRelease(child);
    if (status != OS_EOK) {
        return status;
    }

    // All RP1 UARTs share clk_uart, and each setup saves the clock registers
    // as it found them. A second setup would save the first one's running
    // clock, and the two restores would then switch it off under the other
    // port. Until the clock is shared by count, one UART at a time is set up.
    status = __SerialCheckClockFree(child);
    if (status != OS_EOK) {
        return status;
    }

    // The clock and pin registers used here are only known for C0.
    if (child->Bus->Parent->Header->Revision != RP1_REVISION_C0) {
        WARNING("__SerialPrepare: device %u RP1 revision %u is not supported, revision %u is",
            child->DeviceId, child->Bus->Parent->Header->Revision, RP1_REVISION_C0);
        return OS_ENOTSUPPORTED;
    }

    state = calloc(1, sizeof(struct Rp1Serial));
    if (state == NULL) {
        ERROR("__SerialPrepare: device %u setup state could not be allocated", child->DeviceId);
        return OS_EOOM;
    }
    state->Principal = principal;
    child->Serial = state;

    status = __SerialDependencies(child, state);
    if (status != OS_EOK) {
        return __SerialAbortPrepare(child, "dependency check", status);
    }

    status = __SerialApply(state);
    if (status != OS_EOK) {
        return __SerialAbortPrepare(child, "clock and pin setup", status);
    }

    // Grant interrupt access and clock rate answers only after every step
    // has succeeded.
    child->Resources.State = Rp1ChildPrepared;
    TRACE("__SerialPrepare: device %u clock runs at %llu Hz, %u register steps",
        child->DeviceId, (unsigned long long)state->ClockRate, state->StepCount);
    return OS_EOK;
}

// Handles a DeviceStop, DeviceStart or DevicePrepare request. Stop stays
// available while the bus shuts down. Start only checks that setup has
// completed.
static oserr_t
__SerialStageRequest(
    _InOut_ struct Rp1Child* child,
    _In_    uuid_t           principal,
    _In_    const void*      buffer,
    _In_    size_t           length)
{
    enum DeviceStage stage;
    oserr_t          status;

    if (buffer == NULL || length != sizeof(stage)) {
        WARNING("__SerialStageRequest: device %u stage request has an invalid argument (length %zu)",
            child->DeviceId, length);
        return OS_EINVALPARAMS;
    }

    stage = *(const enum DeviceStage*)buffer;
    if (stage == DeviceStop) {
        status = Rp1SerialRelease(child);
        if (status != OS_EOK) {
            return status;
        }
        child->Resources.State = Rp1ChildNotPrepared;
        return OS_EOK;
    }

    if (Rp1BusIsShuttingDown(child->Bus)) {
        TRACE("__SerialStageRequest: device %u bus is shutting down", child->DeviceId);
        return OS_EBUSY;
    }

    if (stage == DeviceStart) {
        if (child->Resources.State != Rp1ChildPrepared) {
            TRACE("__SerialStageRequest: device %u start before prepare", child->DeviceId);
            return OS_EBUSY;
        }
        return OS_EOK;
    }

    if (stage != DevicePrepare) {
        WARNING("__SerialStageRequest: device %u stage %u is not supported", child->DeviceId, stage);
        return OS_EINVALPARAMS;
    }
    return __SerialPrepare(child, principal);
}

// Answers the rate of clock 0 (clk_uart). The register clock at position 1
// has no rate known here, which the DDK reports as OS_ENOTSUPPORTED.
static oserr_t
__SerialClockRateRequest(
    _In_    struct Rp1Child* child,
    _InOut_ void*            buffer,
    _In_    size_t           length)
{
    struct DeviceClockRequest* request = buffer;

    if (buffer == NULL || length != sizeof(struct DeviceClockRequest) ||
        request->Reserved != 0 || request->Rate != 0) {
        WARNING("__SerialClockRateRequest: device %u has an invalid request (length %zu)",
            child->DeviceId, length);
        return OS_EINVALPARAMS;
    }

    if (child->Resources.State != Rp1ChildPrepared) {
        TRACE("__SerialClockRateRequest: device %u clock rate before prepare", child->DeviceId);
        return OS_EBUSY;
    }

    if (request->Index != RP1_SERIAL_UART_CLOCK_INDEX) {
        TRACE("__SerialClockRateRequest: device %u clock %u has no known rate", child->DeviceId, request->Index);
        return OS_ENOTSUPPORTED;
    }
    request->Rate = child->Serial->ClockRate;
    return OS_EOK;
}

// The process check comes first for every request, so a request from
// another process changes nothing, also during a retry of failed cleanup.
oserr_t
Rp1SerialControl(
    _InOut_ struct Rp1Child*    child,
    _In_    uuid_t              principal,
    _In_    enum OSIOCtlRequest request,
    _InOut_ void*               buffer,
    _In_    size_t              length)
{
    struct Rp1Serial* state = child->Serial;

    if (principal == UUID_INVALID) {
        WARNING("Rp1SerialControl: device %u request 0x%x has no process ID", child->DeviceId, request);
        return OS_EPERMISSIONS;
    }

    if (state != NULL && state->Principal != principal) {
        WARNING("Rp1SerialControl: device %u was prepared by process %u, not by process %u",
            child->DeviceId, state->Principal, principal);
        return OS_EPERMISSIONS;
    }

    if (request == OSIOCTLREQUEST_CLOCK_RATE) {
        return __SerialClockRateRequest(child, buffer, length);
    }
    return __SerialStageRequest(child, principal, buffer, length);
}

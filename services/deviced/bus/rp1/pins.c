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
 * The pin state owner of the RP1 GPIO block ("raspberrypi,rp1-gpio").
 *
 * After the firmware reset of RP1, GPIO 14 and 15 have no function, so
 * nothing of a UART reaches the pins until its pin state is applied here.
 * The uart0-pi5 overlay names one pin state for TX and RX, and a second one
 * for CTS and RTS when its ctsrts option is used. On the Compute Module 5 the
 * Ethernet MAC names eth0_irq_pins, which makes GPIO 37 (the PHY interrupt)
 * a plain GPIO input with a pull-up.
 *
 * A pin state is a group node with one entry per line or set of lines. The
 * owner accepts only what it can apply: entries with the function "uart0"
 * on GPIO 14 to 17, or the function "gpio" on any RP1 line (GPIO 0 to 53),
 * with an optional bias. "input-enable" may be given, and changes nothing,
 * as every applied line has its input enabled. Applying a state is a list
 * of register steps (steps.h), two per line: the pad first, then the
 * function. Releasing it writes the saved values back. A line belongs to
 * one applied state at a time.
 *
 * When applying a state fails part way and the registers cannot be restored
 * either, the state stays in the list with its saved values. Acquiring it
 * again or removing the owner restores them first.
 *
 * Every callback runs with the dependency lock held, which protects all of
 * this state. The two register ranges are mapped when the first state needs
 * them and stay mapped until the owner is removed.
 */

//#define __TRACE

#include <bus/rp1/bus.h>
#include <bus/rp1/pins.h>
#include <bus/rp1/registers.h>
#include <bus/rp1/steps.h>
#include <ddk/utils.h>
#include <dependency/owners.h>
#include <fdt/reader.h>
#include <firmware/bindings/dependencies.h>
#include <stdlib.h>
#include <string.h>

// A pin state may set TX, RX, CTS and RTS. Each line takes two steps (pad,
// then function).
#define RP1_PINS_MAX_LINES 4U
#define RP1_PINS_MAX_STEPS (2U * RP1_PINS_MAX_LINES)

// The "pins" property names lines as "gpio" followed by the number.
#define RP1_PIN_PREFIX "gpio"

/**
 * @brief Bias resistor that a pin entry asks for. Unset leaves the PULL
 * field of the pad as it is.
 */
enum Rp1PinBias {
    Rp1PinBiasUnset = 0,
    Rp1PinBiasNone,
    Rp1PinBiasPullUp,
    Rp1PinBiasPullDown
};

/**
 * @brief One line of a pin state, as decoded from the firmware. Function is
 * the FUNCSEL value of the line (RP1_GPIO_CTRL_FUNCSEL_UART0 or
 * RP1_GPIO_CTRL_FUNCSEL_GPIO).
 */
struct Rp1Pin {
    uint32_t        Gpio;
    uint32_t        Function;
    enum Rp1PinBias Bias;
};

/**
 * @brief The lines of one pin state, decoded by __PinVisitGroup. Group is
 * the state node, and GroupDepth its depth in the tree, so its direct
 * children are at GroupDepth + 1. Status holds the first error.
 */
struct __PinWalk {
    uint32_t      Group;
    int           GroupDepth;
    struct Rp1Pin Pins[RP1_PINS_MAX_LINES];
    uint32_t      PinCount;
    oserr_t       Status;
};

/**
 * @brief One applied pin state, which is also the token of its users. Node
 * is the state node. Users counts the tokens handed out for it. Lines holds
 * the LineCount GPIO numbers of the state. Steps holds the StepCount
 * register changes, and Changed counts the steps from the start whose saved
 * values still have to be written back. A state with no users and Changed
 * not zero is one that a failed setup left half applied.
 */
struct Rp1PinState {
    struct Rp1PinState*    Next;
    uint32_t               Node;
    uint32_t               Users;
    uint32_t               Lines[RP1_PINS_MAX_LINES];
    uint32_t               LineCount;
    struct Rp1RegisterStep Steps[RP1_PINS_MAX_STEPS];
    uint32_t               StepCount;
    uint32_t               Changed;
};

/**
 * @brief Owner state of one GPIO block. Block is the firmware description of
 * the block, kept by the RP1 bus. Control and Pads map its control and pad
 * register ranges once their flags are set. States lists the pin states that
 * are applied or half applied.
 */
struct Rp1Pins {
    const struct FdtTree*      Tree;
    const struct FdtRp1Device* Block;
    DeviceIo_t                 Control;
    int                        ControlMapped;
    DeviceIo_t                 Pads;
    int                        PadsMapped;
    struct Rp1PinState*        States;
};

// Returns the bank of an RP1 line and the line's number inside that bank.
static void
__PinBank(
    _In_  uint32_t  gpio,
    _Out_ uint32_t* bank,
    _Out_ uint32_t* pin)
{
    if (gpio >= RP1_GPIO_BANK2_FIRST) {
        *bank = 2;
        *pin = gpio - RP1_GPIO_BANK2_FIRST;
    } else if (gpio >= RP1_GPIO_BANK1_FIRST) {
        *bank = 1;
        *pin = gpio - RP1_GPIO_BANK1_FIRST;
    } else {
        *bank = 0;
        *pin = gpio;
    }
}

// Reads a pin name such as "gpio14", and checks that the line exists and
// can carry the function: UART0 only on GPIO 14 to 17, plain GPIO on any line.
static oserr_t
__PinNumber(
    _In_  const char* name,
    _In_  uint32_t    group,
    _In_  uint32_t    function,
    _Out_ uint32_t*   gpio)
{
    size_t   prefix = strlen(RP1_PIN_PREFIX);
    uint32_t number = 0;

    if (strncmp(name, RP1_PIN_PREFIX, prefix) != 0 || name[prefix] == '\0') {
        WARNING("__PinNumber: pin group %u names pin \"%s\", expected gpio<number>", group, name);
        return OS_ENOTSUPPORTED;
    }

    // At most two digits, which covers every RP1 line.
    for (size_t i = prefix; name[i] != '\0'; i++) {
        if (name[i] < '0' || name[i] > '9' || i - prefix >= 2) {
            WARNING("__PinNumber: pin group %u names pin \"%s\", expected gpio<number>", group, name);
            return OS_ENOTSUPPORTED;
        }
        number = number * 10U + (uint32_t)(name[i] - '0');
    }

    if (number >= RP1_GPIO_COUNT) {
        WARNING("__PinNumber: pin group %u names GPIO %u, RP1 has GPIO 0 to %u",
            group, number, RP1_GPIO_COUNT - 1U);
        return OS_ENOTSUPPORTED;
    }

    if (function == RP1_GPIO_CTRL_FUNCSEL_UART0 &&
        (number < RP1_GPIO_UART0_FIRST || number > RP1_GPIO_UART0_LAST)) {
        WARNING("__PinNumber: pin group %u names GPIO %u, only UART0 on GPIO %u to %u is supported",
            group, number, RP1_GPIO_UART0_FIRST, RP1_GPIO_UART0_LAST);
        return OS_ENOTSUPPORTED;
    }

    *gpio = number;
    return OS_EOK;
}

// Reads the bias properties of one pin entry. More than one is invalid.
static oserr_t
__PinBias(
    _In_  const struct FdtResources* entry,
    _Out_ enum Rp1PinBias*           bias)
{
    static const struct {
        const char*     Name;
        enum Rp1PinBias Bias;
    } properties[] = {
        { "bias-disable", Rp1PinBiasNone },
        { "bias-pull-up", Rp1PinBiasPullUp },
        { "bias-pull-down", Rp1PinBiasPullDown }
    };
    uint32_t length;

    // assume no bias is set unless a property indicates otherwise
    *bias = Rp1PinBiasUnset;

    for (size_t i = 0; i < sizeof(properties) / sizeof(properties[0]); i++) {
        if (FdtProperty(&entry->View, properties[i].Name, &length) == NULL) {
            continue;
        }
        if (*bias != Rp1PinBiasUnset) {
            WARNING("__PinBias: pin entry %u names more than one bias", entry->NodeOffset);
            return OS_EINVALPARAMS;
        }
        *bias = properties[i].Bias;
    }
    return OS_EOK;
}

// Decodes one pin entry: "function" must be "uart0" or "gpio", and "pins"
// lists one or more lines that can carry it. Each line is added once.
static oserr_t
__PinEntry(
    _InOut_ struct __PinWalk*          walk,
    _In_    const struct FdtResources* entry)
{
    const char*     function;
    const char*     pins;
    uint32_t        functionLength;
    uint32_t        pinsLength;
    uint32_t        funcsel;
    uint32_t        offset = 0;
    uint32_t        gpio;
    enum Rp1PinBias bias;
    oserr_t         status;

    function = (const char*)FdtProperty(&entry->View, "function", &functionLength);
    if (function == NULL || functionLength == 0 || function[functionLength - 1] != '\0') {
        WARNING("__PinEntry: pin entry %u has no valid \"function\"", entry->NodeOffset);
        return OS_ENOTSUPPORTED;
    }

    if (strcmp(function, "uart0") == 0) {
        funcsel = RP1_GPIO_CTRL_FUNCSEL_UART0;
    } else if (strcmp(function, "gpio") == 0) {
        funcsel = RP1_GPIO_CTRL_FUNCSEL_GPIO;
    } else {
        WARNING("__PinEntry: pin entry %u has function \"%s\", only \"uart0\" and \"gpio\" are supported",
            entry->NodeOffset, function);
        return OS_ENOTSUPPORTED;
    }

    pins = (const char*)FdtProperty(&entry->View, "pins", &pinsLength);
    if (pins == NULL || pinsLength == 0 || pins[pinsLength - 1] != '\0') {
        WARNING("__PinEntry: pin entry %u has no valid \"pins\" list", entry->NodeOffset);
        return OS_EINVALPARAMS;
    }

    status = __PinBias(entry, &bias);
    if (status != OS_EOK) {
        return status;
    }

    // "pins" holds zero-terminated names back to back. The last byte is a
    // zero, checked above, so every name ends inside the property.
    while (offset < pinsLength) {
        status = __PinNumber(pins + offset, walk->Group, funcsel, &gpio);
        if (status != OS_EOK) {
            return status;
        }

        for (uint32_t i = 0; i < walk->PinCount; i++) {
            if (walk->Pins[i].Gpio == gpio) {
                WARNING("__PinEntry: pin group %u names GPIO %u, which this pin state names twice",
                    walk->Group, gpio);
                return OS_EINVALPARAMS;
            }
        }

        if (walk->PinCount == RP1_PINS_MAX_LINES) {
            WARNING("__PinEntry: pin group %u names more than %u lines, which is not supported",
                walk->Group, RP1_PINS_MAX_LINES);
            return OS_ENOTSUPPORTED;
        }
        walk->Pins[walk->PinCount++] = (struct Rp1Pin) { .Gpio = gpio, .Function = funcsel, .Bias = bias };
        offset += (uint32_t)strlen(pins + offset) + 1U;
    }
    return OS_EOK;
}

// FdtVisitSubtree callback for the pin group. The group node comes first.
// Its direct children are the pin entries. Deeper nodes are not supported.
// A group node that holds "function" and "pins" itself is an entry too. The
// Compute Module 5 tree describes eth0_irq_pins that way, with no children.
static void
__PinVisitGroup(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ void*                      context)
{
    struct __PinWalk* walk = context;

    if (walk->Status != OS_EOK) {
        return;
    }

    if (nodes[depth].NodeOffset == walk->Group) {
        uint32_t length;

        walk->GroupDepth = depth;
        if (FdtProperty(&nodes[depth].View, "pins", &length) != NULL) {
            walk->Status = __PinEntry(walk, &nodes[depth]);
        }
        return;
    }

    if (depth != walk->GroupDepth + 1) {
        WARNING("__PinVisitGroup: pin group %u has nested node %u, which is not supported",
            walk->Group, nodes[depth].NodeOffset);
        walk->Status = OS_ENOTSUPPORTED;
        return;
    }
    walk->Status = __PinEntry(walk, &nodes[depth]);
}

// Decodes the lines of one pin state. Changes nothing.
static oserr_t
__PinsDecode(
    _In_  const struct Rp1Pins* pins,
    _In_  uint32_t              stateNode,
    _Out_ struct __PinWalk*     walk)
{
    oserr_t status;

    memset(walk, 0, sizeof(struct __PinWalk));
    walk->Group = stateNode;
    walk->Status = OS_EOK;
    status = FdtVisitSubtree(pins->Tree, stateNode, __PinVisitGroup, walk);
    if (status != OS_EOK) {
        ERROR("__PinsDecode: pin state %u could not be read (%u)", stateNode, status);
        return status;
    }

    if (walk->Status != OS_EOK) {
        return walk->Status;
    }

    if (walk->PinCount == 0) {
        WARNING("__PinsDecode: pin state %u names no pins", stateNode);
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

static struct Rp1PinState*
__PinStateFind(
    _In_ struct Rp1Pins* pins,
    _In_ uint32_t        stateNode)
{
    struct Rp1PinState* state;

    for (state = pins->States; state != NULL; state = state->Next) {
        if (state->Node == stateNode) {
            return state;
        }
    }
    return NULL;
}

// Takes a state out of the list and frees it. Its registers are restored.
static void
__PinStateFree(
    _InOut_ struct Rp1Pins*     pins,
    _In_    struct Rp1PinState* state)
{
    struct Rp1PinState** link;

    for (link = &pins->States; *link != NULL; link = &(*link)->Next) {
        if (*link == state) {
            *link = state->Next;
            break;
        }
    }
    free(state);
}

// Refuses a line that another state in the list has set. Two states that
// drive the same line would each restore over the other.
static oserr_t
__PinsCheckFree(
    _In_ const struct Rp1Pins*   pins,
    _In_ const struct __PinWalk* walk)
{
    const struct Rp1PinState* state;

    for (state = pins->States; state != NULL; state = state->Next) {
        for (uint32_t i = 0; i < state->LineCount; i++) {
            for (uint32_t j = 0; j < walk->PinCount; j++) {
                if (state->Lines[i] == walk->Pins[j].Gpio) {
                    WARNING("__PinsCheckFree: pin state %u names GPIO %u, which pin state %u has set already",
                        walk->Group, walk->Pins[j].Gpio, state->Node);
                    return OS_EINVALPARAMS;
                }
            }
        }
    }
    return OS_EOK;
}

static void
__PinAddStep(
    _InOut_ struct Rp1PinState* state,
    _In_    DeviceIo_t*         io,
    _In_    uint32_t            offset,
    _In_    uint32_t            clear,
    _In_    uint32_t            set)
{
    // RP1_PINS_MAX_STEPS covers the most lines __PinEntry accepts, so the
    // list cannot fill up here.
    state->Steps[state->StepCount++] = (struct Rp1RegisterStep) {
        .Io = io,
        .Offset = offset,
        .Clear = clear,
        .Set = set
    };
}

// Plans the pin steps. The pad is set before the function, so the line
// already has its input enabled and its bias set when the function takes it
// over. This matches what Linux does when it selects a pin function: input
// on, output driver on, output and output-enable overrides back to the
// function. A line with the GPIO function stays an input until something
// enables its output through RIO.
static void
__PinsPlan(
    _InOut_ struct Rp1Pins*         pins,
    _InOut_ struct Rp1PinState*     state,
    _In_    const struct __PinWalk* walk)
{
    static const uint32_t pulls[] = {
        [Rp1PinBiasNone] = RP1_PADS_PULL_NONE,
        [Rp1PinBiasPullUp] = RP1_PADS_PULL_UP,
        [Rp1PinBiasPullDown] = RP1_PADS_PULL_DOWN
    };

    for (uint32_t i = 0; i < walk->PinCount; i++) {
        const struct Rp1Pin* pin = &walk->Pins[i];
        uint32_t             clear = RP1_PADS_OUTPUT_DISABLE;
        uint32_t             set = RP1_PADS_INPUT_ENABLE;
        uint32_t             bank;
        uint32_t             line;

        if (pin->Bias != Rp1PinBiasUnset) {
            clear |= RP1_PADS_PULL_MASK;
            set |= pulls[pin->Bias];
        }

        __PinBank(pin->Gpio, &bank, &line);
        state->Lines[state->LineCount++] = pin->Gpio;
        __PinAddStep(state, &pins->Pads, RP1_PADS_GPIO(bank, line), clear, set);
        __PinAddStep(
            state,
            &pins->Control,
            RP1_GPIO_CTRL(bank, line),
            RP1_GPIO_CTRL_FUNCSEL_MASK | RP1_GPIO_CTRL_OUTOVER_MASK | RP1_GPIO_CTRL_OEOVER_MASK,
            pin->Function
        );
    }
}

// Returns the bytes of the control range (control is nonzero) or of the pad
// range that must be mapped to reach every line of the state.
static uint64_t
__PinsMinimumLength(
    _In_ const struct __PinWalk* walk,
    _In_ int                     control)
{
    uint64_t minimum = 0;
    uint32_t bank;
    uint32_t line;
    uint64_t end;

    for (uint32_t i = 0; i < walk->PinCount; i++) {
        __PinBank(walk->Pins[i].Gpio, &bank, &line);
        end = (control ? RP1_GPIO_CTRL(bank, line) : RP1_PADS_GPIO(bank, line)) + 4U;
        if (end > minimum) {
            minimum = end;
        }
    }
    return minimum;
}

// Steps:
// 1. Decode the state (__PinsDecode) and check that its lines are free.
// 2. Map the control and pad registers, far enough for every line.
// 3. Plan and run the register steps.
// Nothing is mapped or changed before the state is accepted. When a step
// fails, the steps before it are restored. If that fails as well, the state
// stays in the list for a later restore, and its error is returned, since
// the registers must be restored before anything else.
static oserr_t
__PinsApply(
    _InOut_ struct Rp1Pins*      pins,
    _In_    uint32_t             stateNode,
    _Out_   struct Rp1PinState** stateOut)
{
    struct Rp1PinState* state;
    struct __PinWalk    walk;
    oserr_t             status;
    oserr_t             cleanup;

    status = __PinsDecode(pins, stateNode, &walk);
    if (status != OS_EOK) {
        return status;
    }

    status = __PinsCheckFree(pins, &walk);
    if (status != OS_EOK) {
        return status;
    }

    status = Rp1BlockMap(
        &pins->Control,
        &pins->ControlMapped,
        pins->Block,
        RP1_GPIO_CONTROL_RANGE,
        __PinsMinimumLength(&walk, 1)
    );
    if (status != OS_EOK) {
        return status;
    }

    status = Rp1BlockMap(
        &pins->Pads,
        &pins->PadsMapped,
        pins->Block,
        RP1_GPIO_PADS_RANGE,
        __PinsMinimumLength(&walk, 0)
    );
    if (status != OS_EOK) {
        return status;
    }

    state = calloc(1, sizeof(struct Rp1PinState));
    if (state == NULL) {
        ERROR("__PinsApply: pin state %u could not be allocated (%u)", stateNode, OS_EOOM);
        return OS_EOOM;
    }

    state->Node = stateNode;
    state->Next = pins->States;
    pins->States = state;
    __PinsPlan(pins, state, &walk);

    status = Rp1StepsApply(
        &state->Steps[0],
        state->StepCount,
        &state->Changed
    );
    if (status != OS_EOK) {
        cleanup = Rp1StepsRestore(&state->Steps[0], &state->Changed);
        if (cleanup != OS_EOK) {
            ERROR("__PinsApply: pin state %u setup failed (%u), and undoing it failed (%u)",
                stateNode, status, cleanup);
            return cleanup;
        }
        __PinStateFree(pins, state);
        return status;
    }

    TRACE("__PinsApply: pin state %u applied with %u register steps", stateNode, state->StepCount);
    *stateOut = state;
    return OS_EOK;
}

static oserr_t
__PinsAcquire(
    _In_  void*                               context,
    _In_  const struct FdtPlatformDependency* dependency,
    _Out_ void**                              token)
{
    struct Rp1Pins*     pins = context;
    struct Rp1PinState* state;
    oserr_t             status;

    // The argument of a pin entry is the state node, see __PlatformPins in
    // firmware/bindings/dependencies.c.
    if (dependency->Kind != FdtPlatformPins || dependency->ArgumentCount != 1) {
        WARNING("__PinsAcquire: pin controller %u got a dependency of kind %u with %u arguments (%u)",
            pins->Block->NodeOffset, (uint32_t)dependency->Kind, dependency->ArgumentCount, OS_ENOTSUPPORTED);
        return OS_ENOTSUPPORTED;
    }

    state = __PinStateFind(pins, dependency->Arguments[0]);
    if (state != NULL && state->Users != 0) {
        if (state->Users == UINT32_MAX) {
            ERROR("__PinsAcquire: pin state %u has too many users", state->Node);
            return OS_EOVERFLOW;
        }
        state->Users++;
        *token = state;
        return OS_EOK;
    }

    // A state without users is one that an earlier setup left half applied.
    // Restore it before it is applied again.
    if (state != NULL) {
        status = Rp1StepsRestore(&state->Steps[0], &state->Changed);
        if (status != OS_EOK) {
            ERROR("__PinsAcquire: pin state %u is still half applied from an earlier setup (%u)",
                state->Node, status);
            return status;
        }
        __PinStateFree(pins, state);
    }

    status = __PinsApply(pins, dependency->Arguments[0], &state);
    if (status != OS_EOK) {
        return status;
    }

    state->Users = 1;
    *token = state;
    return OS_EOK;
}

static oserr_t
__PinsRelease(
    _In_ void* context,
    _In_ void* token)
{
    struct Rp1Pins*     pins = context;
    struct Rp1PinState* state = token;
    oserr_t             status;

    if (state->Users > 1) {
        state->Users--;
        return OS_EOK;
    }

    // The last user puts the registers back as they were found. On failure
    // the token stays, and a later release continues the restore.
    status = Rp1StepsRestore(&state->Steps[0], &state->Changed);
    if (status != OS_EOK) {
        ERROR("__PinsRelease: pin state %u could not be restored (%u)", state->Node, status);
        return status;
    }
    __PinStateFree(pins, state);
    return OS_EOK;
}

static const struct DmDependencyOperations g_rp1PinOperations = {
    .Acquire = __PinsAcquire,
    .Release = __PinsRelease
};

oserr_t
Rp1PinsRegister(
    _InOut_ struct Rp1Bus* bus)
{
    struct Rp1Pins*  pins;
    struct Rp1Child* child;
    oserr_t          status;

    for (child = bus->Children; child != NULL; child = child->Next) {
        if (FdtStringListContains(child->Firmware.Compatible, child->Firmware.CompatibleLength,
                "raspberrypi,rp1-gpio")) {
            break;
        }
    }

    if (child == NULL) {
        TRACE("Rp1PinsRegister: the bus has no GPIO block");
        return OS_EOK;
    }

    pins = calloc(1, sizeof(struct Rp1Pins));
    if (pins == NULL) {
        ERROR("Rp1PinsRegister: pin state owner of node %u could not be allocated (%u)",
            child->Firmware.NodeOffset, OS_EOOM);
        return OS_EOOM;
    }

    pins->Tree = bus->Host->Tree;
    pins->Block = &child->Firmware;

    DmDependencyLock();
    status = DmDependencyRegister(child->Firmware.NodeOffset, &g_rp1PinOperations, pins);
    DmDependencyUnlock();

    // A node has one owner. When the GPIO block has one already, that owner
    // serves the devices of this bus as well, and nothing is registered here.
    if (status == OS_EEXISTS) {
        WARNING("Rp1PinsRegister: GPIO block node %u has an owner already, it is used as it is",
            child->Firmware.NodeOffset);
        free(pins);
        return OS_EOK;
    }

    if (status != OS_EOK) {
        ERROR("Rp1PinsRegister: pin state owner of node %u could not be registered (%u)",
            child->Firmware.NodeOffset, status);
        free(pins);
        return status;
    }

    bus->Pins = pins;
    return OS_EOK;
}

// Checks that no pin state is held, restores what a failed setup left behind
// and unregisters the owner. Call with the dependency lock held.
static oserr_t
__PinsUnregister(
    _InOut_ struct Rp1Pins* pins)
{
    struct Rp1PinState* state;
    oserr_t             status;

    for (state = pins->States; state != NULL; state = state->Next) {
        if (state->Users != 0) {
            WARNING("__PinsUnregister: pin state %u still has %u users (%u)", state->Node, state->Users, OS_EBUSY);
            return OS_EBUSY;
        }
    }

    while (pins->States != NULL) {
        state = pins->States;
        status = Rp1StepsRestore(&state->Steps[0], &state->Changed);
        if (status != OS_EOK) {
            ERROR("__PinsUnregister: pin state %u could not be restored (%u)", state->Node, status);
            return status;
        }
        __PinStateFree(pins, state);
    }

    // OS_ENOENT means an earlier call unregistered the owner and then failed
    // to release a mapping. That call is being repeated.
    status = DmDependencyUnregister(pins->Block->NodeOffset);
    if (status != OS_EOK && status != OS_ENOENT) {
        ERROR("__PinsUnregister: pin state owner of node %u could not be unregistered (%u)",
            pins->Block->NodeOffset, status);
        return status;
    }
    return OS_EOK;
}

oserr_t
Rp1PinsMapBlock(
    _In_  struct Rp1Bus* bus,
    _In_  uint32_t       node,
    _In_  uint64_t       controlLength,
    _In_  uint64_t       padsLength,
    _Out_ DeviceIo_t**   controlOut,
    _Out_ DeviceIo_t**   padsOut)
{
    struct Rp1Pins* pins = bus->Pins;
    oserr_t         status;

    if (pins == NULL || pins->Block == NULL || pins->Block->NodeOffset != node) {
        ERROR("Rp1PinsMapBlock: GPIO block %u has no pin state owner on this bus", node);
        return OS_ENOENT;
    }

    status = Rp1BlockMap(&pins->Control, &pins->ControlMapped, pins->Block, RP1_GPIO_CONTROL_RANGE, controlLength);
    if (status != OS_EOK) {
        ERROR("Rp1PinsMapBlock: GPIO block %u control registers could not be mapped (%u)", node, status);
        return status;
    }

    status = Rp1BlockMap(&pins->Pads, &pins->PadsMapped, pins->Block, RP1_GPIO_PADS_RANGE, padsLength);
    if (status != OS_EOK) {
        ERROR("Rp1PinsMapBlock: GPIO block %u pad registers could not be mapped (%u)", node, status);
        return status;
    }

    *controlOut = &pins->Control;
    *padsOut = &pins->Pads;
    return OS_EOK;
}

oserr_t
Rp1PinsRemove(
    _InOut_ struct Rp1Bus* bus)
{
    struct Rp1Pins* pins = bus->Pins;
    oserr_t         status;

    if (pins == NULL) {
        return OS_EOK;
    }

    DmDependencyLock();
    status = __PinsUnregister(pins);
    DmDependencyUnlock();
    if (status != OS_EOK) {
        return status;
    }

    // The restore above still needed the mappings, so they go last.
    status = Rp1BlockUnmap(&pins->Pads, &pins->PadsMapped);
    if (status != OS_EOK) {
        return status;
    }

    status = Rp1BlockUnmap(&pins->Control, &pins->ControlMapped);
    if (status != OS_EOK) {
        return status;
    }

    free(pins);
    bus->Pins = NULL;
    return OS_EOK;
}

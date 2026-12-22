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
 * PL011 port list: setup and teardown of ports, and the interrupt work.
 *
 * Setup of a port, in this order:
 * 1. DevicePrepare. deviced starts the port's reference clock and gives its
 *    pins the UART function. No register may be touched before this.
 * 2. Map the register window and read the reference clock rate. A port the
 *    ACPI device bus describes has no clock, and runs at a fixed rate. A
 *    Device Tree port finds its reference clock by the name "uartclk" in
 *    "clock-names", as the PL011 binding names it. A node without
 *    "clock-names" uses clock 0.
 * 3. Turn the port off and mask it, so the interrupt cannot fire early.
 * 4. Install the interrupt.
 * 5. Start the port with the default line settings.
 * 6. Register the serial contract and start serving clients.
 *
 * There is no DeviceStart. That stage is what lets a device master DMA, and
 * deviced allows it only with a DMA context open for the device. The PL011 is
 * moved by the CPU and never masters DMA, so it stays at DevicePrepare, which
 * already gives full register access.
 *
 * Teardown runs the other way: turn the port off, remove the interrupt,
 * DeviceStop (deviced stops the clock and gives the pins back), unmap. The
 * interrupt must go before DeviceStop, because deviced refuses to stop a
 * device that still holds an interrupt source.
 */

#include <ddk/devices/clock.h>
#include <ddk/devices/firmware-node.h>
#include <ddk/devices/resources.h>
#include <ddk/utils.h>
#include <os/usched/mutex.h>
#include <stdlib.h>

#include "pl011.h"
#include "registers.h"

static list_t            g_ports = LIST_INIT;
static struct usched_mtx g_lock;

// g_lock must be held.
static Pl011Port_t*
__FindPort(
    _In_ uuid_t deviceId)
{
    return list_find_value(&g_ports, (void*)(uintptr_t)deviceId);
}

// The name of the reference clock (UARTCLK) in "clock-names". Its rate is
// what the baud rate divides.
#define PL011_REFERENCE_CLOCK_NAME "uartclk"

// Finds the position of the reference clock in the "clocks" of a Device Tree
// port: the position of "uartclk" in "clock-names", or 0 when the node has
// no "clock-names". A node that names its clocks but not "uartclk" is refused.
static oserr_t
__ReferenceClockIndex(
    _In_  Pl011Port_t* port,
    _Out_ uint32_t*    index)
{
    DeviceFirmwareNode_t node;
    uint32_t             count;
    oserr_t              status;

    status = DeviceFirmwareNodeRead(port->DeviceId, &node);
    if (status != OS_EOK) {
        ERROR("PL011 %u: reading the firmware node failed: %u", port->DeviceId, status);
        return status;
    }

    if (DeviceFirmwareNodeProperty(&node, "clock-names", NULL) == NULL) {
        DeviceFirmwareNodeDestroy(&node);
        *index = 0;
        return OS_EOK;
    }

    status = DeviceFirmwareNodeStringIndex(&node, "clock-names", PL011_REFERENCE_CLOCK_NAME, index, &count);
    DeviceFirmwareNodeDestroy(&node);
    if (status != OS_EOK) {
        ERROR("PL011 %u: clock-names has no usable \"%s\" entry: %u",
            port->DeviceId, PL011_REFERENCE_CLOCK_NAME, status);
        return status;
    }
    return OS_EOK;
}

// Moves the port from PL011_PORT_NEW to PL011_PORT_MAPPED: prepare the
// device, map its register window and read its clock rate.
static oserr_t
__MapPort(
    _InOut_ Pl011Port_t* port)
{
    struct DeviceResources resources;
    DeviceIo_t*            window;
    uint32_t               clockIndex;
    oserr_t                status;

    status = DeviceSetStage(port->DeviceId, DevicePrepare);
    if (status != OS_EOK) {
        ERROR("PL011 %u: preparing the device failed: %u", port->DeviceId, status);
        port->State = PL011_PORT_PREPARE_FAILED;
        return status;
    }
    port->State = PL011_PORT_PREPARED;

    status = DeviceGetResources(port->DeviceId, &resources);
    if (status != OS_EOK) {
        ERROR("PL011 %u: reading the device resources failed: %u", port->DeviceId, status);
        return status;
    }

    // A PL011 has one register window, with all registers this driver uses
    // in its first PL011_WINDOW_MINIMUM_LENGTH bytes.
    window = &resources.Registers[0];
    if (resources.Count < 1 || window->Type != DeviceIoMemoryBased ||
        window->Access.Memory.Length < PL011_WINDOW_MINIMUM_LENGTH) {
        ERROR("PL011 %u: the device needs a memory register window of at least %u bytes "
            "(%u windows, type %u, length %zu)", port->DeviceId, PL011_WINDOW_MINIMUM_LENGTH,
            resources.Count, resources.Count > 0 ? window->Type : 0,
            resources.Count > 0 ? window->Access.Memory.Length : 0);
        return OS_ENOTSUPPORTED;
    }

    port->Registers = *window;
    status = DeviceIoAcquire(&port->Registers);
    if (status != OS_EOK) {
        ERROR("PL011 %u: mapping the register window failed: %u", port->DeviceId, status);
        return status;
    }
    port->State = PL011_PORT_MAPPED;
    port->Hardware.Registers = &port->Registers;

    // An ACPI port has no clock to ask for. It runs at its fixed rate.
    if (port->Hardware.Rate == PL011_RATE_FIXED) {
        port->Hardware.ClockRate = 0;
        return OS_EOK;
    }

    // __ReferenceClockIndex logs its own failures.
    status = __ReferenceClockIndex(port, &clockIndex);
    if (status != OS_EOK) {
        return status;
    }

    status = DeviceClockGetRate(port->DeviceId, clockIndex, &port->Hardware.ClockRate);
    if (status != OS_EOK) {
        ERROR("PL011 %u: reading the reference clock rate failed: %u", port->DeviceId, status);
        return status;
    }
    return OS_EOK;
}

// Runs setup steps 3 to 6 on a mapped port.
static oserr_t
__StartPort(
    _InOut_ Pl011Port_t* port)
{
    Pl011Line_t line;
    oserr_t     status;

    // A port left running by the firmware could raise its interrupt as soon
    // as the handler is installed.
    status = Pl011HardwareStop(&port->Hardware);
    if (status != OS_EOK) {
        ERROR("PL011 %u: turning the port off before setup failed: %u", port->DeviceId, status);
        return status;
    }

    status = Pl011InterruptRegister(&port->Interrupt, port->DeviceId, &port->Registers);
    if (status != OS_EOK) {
        return status;
    }

    Pl011LineDefault(&line);
    status = Pl011HardwareStart(&port->Hardware, &line);
    if (status != OS_EOK) {
        ERROR("PL011 %u: starting the port failed: %u", port->DeviceId, status);
        return status;
    }

    status = Pl011ServiceRegister();
    if (status != OS_EOK) {
        return status;
    }
    port->State = PL011_PORT_READY;
    return OS_EOK;
}

// Runs the teardown steps from the port's state on. A step that fails keeps
// its state and returns, so the next call starts from it again.
static oserr_t
__DestroyPort(
    _InOut_ Pl011Port_t* port)
{
    oserr_t status;

    if (port->State == PL011_PORT_NEW) {
        port->State = PL011_PORT_DESTROYED;
        return OS_EOK;
    }

    // deviced keeps the registers it saved when its undo of a failed prepare
    // fails too, and only a DeviceStop from this process retries that undo.
    // The driver itself holds nothing, so a failed stop is only logged.
    if (port->State == PL011_PORT_PREPARE_FAILED) {
        status = DeviceSetStage(port->DeviceId, DeviceStop);
        if (status != OS_EOK) {
            WARNING("PL011 %u: stopping the device after its failed prepare failed: %u", port->DeviceId, status);
        }
        port->State = PL011_PORT_DESTROYED;
        return OS_EOK;
    }

    if (port->State == PL011_PORT_PREPARED) {
        status = DeviceSetStage(port->DeviceId, DeviceStop);
        if (status != OS_EOK) {
            ERROR("PL011 %u: stopping the device failed: %u", port->DeviceId, status);
            return status;
        }
        port->State = PL011_PORT_DESTROYED;
        return OS_EOK;
    }

    // A mapped port may have been started by a setup that failed later, so
    // it is turned off as well. A failed write leaves the port maybe still
    // running. The interrupt removal below stops delivery anyway, so
    // teardown goes on.
    if (port->State == PL011_PORT_READY || port->State == PL011_PORT_MAPPED) {
        status = Pl011HardwareStop(&port->Hardware);
        if (status != OS_EOK) {
            WARNING("PL011 %u: turning the port off failed, removing its interrupt anyway: %u",
                port->DeviceId, status);
        }
        port->State = PL011_PORT_STOPPING;
    }

    if (port->State == PL011_PORT_STOPPING) {
        status = Pl011InterruptUnregister(&port->Interrupt, port->DeviceId);
        if (status != OS_EOK) {
            return status;
        }

        status = DeviceSetStage(port->DeviceId, DeviceStop);
        if (status != OS_EOK) {
            ERROR("PL011 %u: stopping the device failed: %u", port->DeviceId, status);
            return status;
        }
        port->State = PL011_PORT_UNMAPPING;
    }

    if (port->State == PL011_PORT_UNMAPPING) {
        status = DeviceIoRelease(&port->Registers);
        if (status != OS_EOK) {
            ERROR("PL011 %u: unmapping the register window failed: %u", port->DeviceId, status);
            return status;
        }
        port->State = PL011_PORT_DESTROYED;
    }
    return OS_EOK;
}

// Tears the port down and frees it, or keeps it listed when a step fails.
// g_lock must be held.
static oserr_t
__ReleasePort(
    _InOut_ Pl011Port_t* port)
{
    uuid_t  deviceId = port->DeviceId;
    oserr_t status;

    status = __DestroyPort(port);
    if (status != OS_EOK) {
        WARNING("PL011 %u: teardown stopped in state %u (%u), the port stays listed", deviceId, port->State, status);
        return status;
    }

    list_remove(&g_ports, &port->Header);
    free(port);
    NOTICE("PL011 %u: port released", deviceId);
    return OS_EOK;
}

void
Pl011PortsInitialize(void)
{
    usched_mtx_init(&g_lock, USCHED_MUTEX_PLAIN);
}

void
Pl011PortRegister(
    _In_ uuid_t               deviceId,
    _In_ enum Pl011RateSource rate,
    _In_ const char*          name)
{
    Pl011Port_t* port;
    oserr_t      status;

    usched_mtx_lock(&g_lock);
    if (__FindPort(deviceId) != NULL) {
        WARNING("PL011 %u: device is already registered", deviceId);
        usched_mtx_unlock(&g_lock);
        return;
    }

    port = calloc(1, sizeof(Pl011Port_t));
    if (port == NULL) {
        ERROR("PL011 %u: allocating the port failed", deviceId);
        usched_mtx_unlock(&g_lock);
        return;
    }

    ELEMENT_INIT(&port->Header, (void*)(uintptr_t)deviceId, port);
    port->DeviceId = deviceId;
    port->Hardware.Rate = rate;
    list_append(&g_ports, &port->Header);

    status = __MapPort(port);
    if (status != OS_EOK) {
        ERROR("PL011 %u: mapping failed: %u", deviceId, status);
        (void)__ReleasePort(port);
        usched_mtx_unlock(&g_lock);
        return;
    }

    status = __StartPort(port);
    if (status != OS_EOK) {
        ERROR("PL011 %u: start failed: %u", deviceId, status);
        (void)__ReleasePort(port);
        usched_mtx_unlock(&g_lock);
        return;
    }

    if (rate == PL011_RATE_FIXED) {
        NOTICE("PL011 %u: port of %s started at a fixed rate of %u baud", deviceId, name,
            port->Hardware.Line.BaudRate);
    } else {
        NOTICE("PL011 %u: ready, %u baud from a %llu Hz clock", deviceId,
            port->Hardware.Line.BaudRate, (unsigned long long)port->Hardware.ClockRate);
    }
    usched_mtx_unlock(&g_lock);
}

oserr_t
Pl011PortUnregister(
    _In_ uuid_t deviceId)
{
    Pl011Port_t* port;
    oserr_t      status = OS_ENOENT;

    usched_mtx_lock(&g_lock);
    port = __FindPort(deviceId);
    if (port != NULL) {
        status = __ReleasePort(port);
    }
    usched_mtx_unlock(&g_lock);
    return status;
}

void
Pl011PortsReleaseAll(void)
{
    element_t* element;
    element_t* next;

    // A freed port leaves the list, so the next element is taken first.
    usched_mtx_lock(&g_lock);
    for (element = g_ports.head; element != NULL; element = next) {
        next = element->next;
        (void)__ReleasePort(element->value);
    }
    _foreach(element, &g_ports) {
        Pl011Port_t* port = element->value;
        ERROR("PL011 %u: teardown did not finish, the port keeps its resources", port->DeviceId);
    }
    usched_mtx_unlock(&g_lock);
}

Pl011Port_t*
Pl011PortLock(
    _In_ uuid_t deviceId)
{
    Pl011Port_t* port;

    usched_mtx_lock(&g_lock);
    port = __FindPort(deviceId);
    if (port == NULL || port->State != PL011_PORT_READY) {
        return NULL;
    }
    return port;
}

void
Pl011PortUnlock(void)
{
    usched_mtx_unlock(&g_lock);
}

oserr_t
Pl011PortsHandleEvent(
    _In_ int descriptor)
{
    element_t* element;
    uint32_t   causes;

    // By the time a queued event is handled, its port may be gone or its
    // descriptor closed. Such an event is not ours any more.
    usched_mtx_lock(&g_lock);
    _foreach(element, &g_ports) {
        Pl011Port_t* port = element->value;

        if (!Pl011InterruptIsEvent(&port->Interrupt, descriptor)) {
            continue;
        }

        // The causes only say why the handler ran. The pass below looks at
        // the FIFOs directly, so it handles every cause the same way.
        causes = Pl011InterruptTakeCauses(&port->Interrupt, port->DeviceId);
        TRACE("PL011 %u: interrupt causes 0x%x", port->DeviceId, causes);
        (void)causes;

        // An event can arrive after teardown masked the port. The registers
        // must then stay untouched.
        if (port->State == PL011_PORT_READY) {
            Pl011PortService(port);
        }
        usched_mtx_unlock(&g_lock);
        return OS_EOK;
    }
    usched_mtx_unlock(&g_lock);
    return OS_ENOENT;
}

void
Pl011PortService(
    _InOut_ Pl011Port_t* port)
{
    oserr_t status;

    (void)Pl011HardwareReceive(&port->Hardware, &port->Receive);

    status = Pl011HardwareTransmit(&port->Hardware, &port->Transmit);
    if (status != OS_EOK) {
        ERROR("PL011 %u: filling the transmit FIFO failed: %u", port->DeviceId, status);
    }

    // The fast handler masked every cause. Without this write the port
    // would stay silent, so a failure is an error.
    status = Pl011HardwareUnmask(&port->Hardware);
    if (status != OS_EOK) {
        ERROR("PL011 %u: turning the interrupt causes back on failed: %u", port->DeviceId, status);
    }
    Pl011ServiceNotify(port);
}

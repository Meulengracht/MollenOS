/**
 * Copyright 2017, Philip Meulengracht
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
 *
 * X86 PS2 Controller (Controller) Driver
 * http://wiki.osdev.org/PS2
 */
//#define __TRACE

#include <ddk/devices/bus.h>
#include <os/syslog.h>
#include <threads.h>
#include <string.h>
#include <stdlib.h>
#include <event.h>
#include <ioset.h>
#include <gracht/server.h>
#include <ioctl.h>
#include "ps2.h"

extern gracht_server_t* __crt_get_module_server(void);

uint8_t
SendPS2PortCommand(
    _In_ int     Index,
    _In_ uint8_t Command)
{
    // Select the correct port
    if (Index != 0) {
        PS2SendCommand(PS2_SELECT_PORT2);
    }
    
    // Perform the self-test
    PS2WriteData(Command);
    return PS2ReadData(0);
}

// Runs the controller's test of the clock and data lines of a port. Response
// receives the answer, PS2_FAILED_COMMAND when nothing came.
static oserr_t
__TestInterface(
    _In_  int      portIndex,
    _Out_ uint8_t* response)
{
    PS2SendCommand(portIndex == 0 ? PS2_INTERFACETEST_PORT1 : PS2_INTERFACETEST_PORT2);
    *response = PS2ReadData(0);
    return (*response == PS2_INTERFACETEST_OK) ? OS_EOK : OS_EUNKNOWN;
}

// Resets the device on a port. Response receives its first answer,
// PS2_FAILED_COMMAND when nothing came.
static oserr_t
__ResetPort(
    _In_  int      portIndex,
    _Out_ uint8_t* response)
{
    *response = SendPS2PortCommand(portIndex, PS2_RESET_PORT);

    // Check the response byte
    // Two results are ok, AA and FA
    if (*response == PS2_SELFTEST || *response == PS2_ACK) {
        (void)PS2ReadData(0); // We can recieve up to 3 bytes
        (void)PS2ReadData(0); // so don't ignore anything, but ignore errors
        return OS_EOK;
    }
    return OS_EUNKNOWN;
}

// Logs a setup step that a port did not answer as expected. The second port has
// no device on many machines, so its line is at debug level. In the line, 0xff
// also stands for no answer at all (PS2ReadData).
static void
__LogPortStep(
    _In_ int         portIndex,
    _In_ const char* step,
    _In_ uint8_t     command,
    _In_ uint8_t     response)
{
    if (portIndex != 0) {
        DEBUG("PS2: port %i: %s (0x%x) got 0x%x", portIndex, step, command, response);
        return;
    }
    WARNING("PS2: port %i: %s (0x%x) got 0x%x", portIndex, step, command, response);
}

// Asks the device on a port for its ID. Returns 0xFFFFFFFF when none answers.
static unsigned int
__IdentifyPort(
    _In_ int portIndex)
{
    uint8_t responseExtra;
    uint8_t response;

    // A device that keeps scanning may still give its ID, so a failure here is
    // only logged. Linux does the same (atkbd_deactivate in atkbd.c).
    response = SendPS2PortCommand(portIndex, PS2_DISABLE_SCANNING);
    if (response != PS2_ACK) {
        __LogPortStep(portIndex, "disable scanning", PS2_DISABLE_SCANNING, response);
    }

    response = SendPS2PortCommand(portIndex, PS2_IDENTIFY_PORT);
    if (response != PS2_ACK) {
        __LogPortStep(portIndex, "identify", PS2_IDENTIFY_PORT, response);
        return 0xFFFFFFFF;
    }

    // Read response byte
GetResponse:
    response = PS2ReadData(0);
    if (response == PS2_ACK) {
        goto GetResponse;
    }

    // Read next response byte
    responseExtra = PS2ReadData(0);
    if (responseExtra == 0xFF) {
        responseExtra = 0;
    }
    return (response << 8) | responseExtra;
}

// Registers the device of a port as a child device. See ps2.h.
oserr_t
PS2RegisterDevice(
    _In_ PS2Port_t* port)
{
    BusDevice_t busDevice;

    memset(&busDevice, 0, sizeof(BusDevice_t));
    busDevice.Base.Id        = UUID_INVALID;
    busDevice.Base.ParentId  = UUID_INVALID;
    busDevice.Base.Kind      = DeviceDescriptionBus;
    busDevice.Base.Length    = sizeof(BusDevice_t);

    busDevice.Base.VendorId  = 0xFFEF;
    busDevice.Base.ProductId = 0x0030;
    busDevice.Base.Class     = 0xFF0F;
    busDevice.Base.Subclass  = 0xFF0F;
    busDevice.Base.Identification.Description = "PS2 Child Device";

    // Initialize the irq structure
    busDevice.InterruptPin         = INTERRUPT_NONE;
    busDevice.InterruptAcpiConform = 0;

    // Select source from port index
    if (port->Index == 0) {
        busDevice.InterruptLine = PS2_PORT1_IRQ;
    }
    else {
        busDevice.InterruptLine = PS2_PORT2_IRQ;
    }

    // Lastly just register the device under the controller (todo)
    {
        oserr_t registerStatus = DeviceRegister(
            &busDevice.Base,
            DEVICE_REGISTER_FLAG_LOADDRIVER,
            &port->DeviceId
        );
        if (registerStatus != OS_EOK) {
            ERROR("PS2RegisterDevice: deviced refused the device of port %i: %u", port->Index, registerStatus);
            return registerStatus;
        }
    }
    port->DeviceState = PS2PortDeviceRegistered;
    return OS_EOK;
}

/* PS2PortWrite 
 * Writes the given data-byte to the ps2-port */
oserr_t
PS2PortWrite(
    _In_ PS2Port_t* Port,
    _In_ uint8_t    Value)
{
    // Select port 2 if neccessary
    if (Port->Index != 0) {
        PS2SendCommand(PS2_SELECT_PORT2);
    }
    return PS2WriteData(Value);
}

/* PS2PortWaitForState
 * Waits for the port to enter the given state. The function can return OS_EUNKNOWN
 * if the state is not reached in a seconds time. */
oserr_t
PS2PortWaitForState(
    _In_ PS2Port_t*         Port,
    _In_ PS2Command_t*      Command,
    _In_ PS2CommandState_t  State)
{
    volatile PS2CommandState_t* ActiveState;
    int Timeout = 1000;

    ActiveState = (volatile PS2CommandState_t*)&Command->State;
    while (*ActiveState != State && Timeout > 0) {
        thrd_sleep(&(struct timespec) { .tv_nsec = 10 * NSEC_PER_MSEC }, NULL);
        Timeout -= 10;

        // If it returns OS_EOK all done
        if (PS2PortFinishCommand(Port) == OS_EOK) {
            break;
        }
    }
    if (Timeout == 0) {
        WARNING("PS2: port %i: command 0x%x timed out in state %i, %u answer bytes came",
            Port->Index, Command->Command, *ActiveState, Command->SyncObject);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

/* PS2PortExecuteCommand 
 * Executes the given ps2 command, handles both retries and commands that
 * require response. */
oserr_t
PS2PortExecuteCommand(
    _In_ PS2Port_t* port,
    _In_ uint8_t    commandValue,
    _In_ uint8_t*   response)
{
    PS2Command_t* command = &port->ActiveCommand;
    oserr_t    osStatus;

    // Initiate the packet data
    command->State      = PS2InQueue;
    command->RetryCount = 0;
    command->Command    = commandValue;
    command->Response   = response;
    command->SyncObject = 0;

    osStatus = PS2PortWrite(port, commandValue);
    if (osStatus != OS_EOK) {
        WARNING("PS2: port %i: command 0x%x was not sent, the controller takes no byte (%u)",
            port->Index, commandValue, osStatus);
        return osStatus;
    }
    return PS2PortWaitForState(port, command, PS2Free);
}

// Logs a command that the device did not acknowledge. The command still ends as
// done, so the setup of the device goes on with its next step.
static void
__LogRefusedCommand(
    _In_ const PS2Port_t* port)
{
    const PS2Command_t* command = &port->ActiveCommand;

    WARNING("PS2: port %i: command 0x%x got 0x%x after %i retries",
        port->Index, command->Command, command->Buffer[0], command->RetryCount);
}

/* PS2PortFinishCommand 
 * Finalizes the current command and executes the next command in queue (if any). */
oserr_t
PS2PortFinishCommand(
    _In_ PS2Port_t* port)
{
    PS2Command_t* command = &port->ActiveCommand;
    switch (command->State) {
        case PS2InQueue: {
            if (command->SyncObject == 0) {
                return OS_EUNKNOWN;
            }

            if (command->Buffer[0] == PS2_RESEND_COMMAND) {
                if (command->RetryCount < PS2_MAX_RETRIES) {
                    command->RetryCount++;
                    command->SyncObject = 0; // Reset
                    PS2PortWrite(port, command->Command);
                    return OS_EUNKNOWN;
                }
                __LogRefusedCommand(port);
                command->Command = PS2_FAILED_COMMAND;
                command->State   = PS2Free;
                // Go to next command
            }
            else if (command->Buffer[0] == PS2_ACK_COMMAND) {
                if (command->Response != NULL) {
                    command->State = PS2WaitingResponse;
                    return OS_EUNKNOWN;
                }
                command->State = PS2Free;
                // Go to next command
            }
            else {
                __LogRefusedCommand(port);
                command->Command = PS2_FAILED_COMMAND;
                command->State   = PS2Free;
                // Go to next command
            }
        } break;

        case PS2WaitingResponse: {
            if (command->SyncObject == 1) {
                return OS_EUNKNOWN;
            }
            *(command->Response) = command->Buffer[1];
            command->State = PS2Free;
        } break;

        // Reached on PS2Free, should not happen
        default: {

        } break;
    }
    return OS_EOK;
}

/* PS2PortInitialize
 * Initializes the given port and tries to identify the device on the port. See ps2.h. */
oserr_t
PS2PortInitialize(
    _In_ PS2Port_t* port)
{
    uint8_t tempValue;
    uint8_t response;
    int     opt = 1;

    TRACE("[PS2PortInitialize] %i", port->Index);

    // Legacy PS/2 ports have fixed lines rather than a bus descriptor.
    DeviceInterruptInitialize(&port->Interrupt, NULL);
    port->Interrupt.Line.Line = port->Index == 0 ? PS2_PORT1_IRQ : PS2_PORT2_IRQ;
    port->Interrupt.Flags = INTERRUPT_EXCLUSIVE;

    port->event_descriptor = eventd(0, EVT_RESET_EVENT);
    if (port->event_descriptor <= 0) {
        ERROR("[PS2PortInitialize] eventd failed %i", errno);
        return OS_EUNKNOWN;
    }

    // register the event descriptor with the our server set
    ioset_ctrl(gracht_server_get_aio_handle(__crt_get_module_server()),
               IOSET_ADD, port->event_descriptor,
               &(struct ioset_event){ .data.context = port, .events = IOSETSYN });
    ioctl(port->event_descriptor, FIONBIO, &opt);

    // Test the interface of the port. Controllers report errors for ports that
    // work, so a failure is only logged. Linux runs no such test on the first port,
    // and on the second one only when its loop test failed (i8042_check_aux).
    if (__TestInterface(port->Index, &response) != OS_EOK) {
        __LogPortStep(port->Index, "interface test",
            port->Index == 0 ? PS2_INTERFACETEST_PORT1 : PS2_INTERFACETEST_PORT2, response);
    }

    // Select the correct port
    PS2SendCommand(port->Index == 0 ? PS2_ENABLE_PORT1 : PS2_ENABLE_PORT2);

    // Get controller configuration
    PS2SendCommand(PS2_GET_CONFIGURATION);
    tempValue = PS2ReadData(0);

    // Check if the port is enabled. A controller without a second port keeps the
    // disabled bit of that port set.
    if (tempValue & (1 << (4 + port->Index))) {
        if (port->Index != 0) {
            DEBUG("PS2: the controller has no second port (configuration 0x%x)", tempValue);
            return OS_ENOENT;
        }
        ERROR("PS2: port %i stays disabled (configuration 0x%x)", port->Index, tempValue);
        return OS_EUNKNOWN;
    }

    // Keep the interrupts of both ports off. No port has a handler yet, and the
    // setup polls. Each answer would raise a line that may still belong to the
    // firmware. On a machine where the firmware handles it with an SMI, the CPU
    // is then busy in the firmware when the first real interrupt comes. The self
    // test may have turned them on again, so they are cleared here too. Linux also
    // polls with both off (i8042_controller_init, i8042_check_aux).
    tempValue &= ~(PS2_CONFIG_PORT1_IRQ | PS2_CONFIG_PORT2_IRQ);
    if (PS2WriteConfiguration(tempValue) != OS_EOK) {
        ERROR(" > ps2-port %i failed to update configuration", port->Index);
        return OS_EUNKNOWN;
    }

    // Reset the device. An empty second port does not answer, which ends its setup.
    // The keyboard may still answer the next command. Linux does not reset it
    // at all unless it is asked to (atkbd_probe).
    if (__ResetPort(port->Index, &response) != OS_EOK) {
        __LogPortStep(port->Index, "reset", PS2_RESET_PORT, response);
        if (port->Index != 0) {
            DEBUG("PS2: port %i has no device", port->Index);
            return OS_ENOENT;
        }
    }

    port->Signature = __IdentifyPort(port->Index);
    if (port->Signature == 0xFFFFFFFF) {
        DEBUG("PS2: port %i has no device", port->Index);
        return OS_ENOENT;
    }

    // A device is present. main.c registers it once the line of the port's
    // interrupt is known.
    DEBUG("PS2: port %i has a device with signature 0x%x", port->Index, port->Signature);
    port->State = PortStateConnected;
    return OS_EOK;
}

/**
 * @brief Prepares identical resources for keyboard and mouse fast handlers.
 * Reserve only when a device is present, so an unused port does not keep a line.
 * The controller raises the line from the last step on. Linux uses the same order
 * (i8042_setup_kbd). A byte that is in the buffer by then raises the line at once,
 * and the handler takes it.
 */
oserr_t
PS2PortRegisterInterrupt(
    _In_ PS2Port_t*         port,
    _In_ DeviceIo_t*        data,
    _In_ InterruptHandler_t handler)
{
    const char* step;
    uint32_t    count;
    oserr_t     status;
    oserr_t     cleanupStatus;

    // OS_EBUSY means that the line is reserved already, or that the kernel keeps
    // it for the firmware.
    status = DeviceInterruptAllocate(&port->Interrupt, 1, 1, &count);
    if (status != OS_EOK) {
        ERROR("PS2: port %i: reserving the interrupt failed: %u%s", port->Index, status,
            status == OS_EBUSY ? " (the line is taken)" : "");
        return status;
    }

    step = "setting the event";
    status = DeviceInterruptSetDescriptor(&port->Interrupt, 0, port->event_descriptor);
    if (status != OS_EOK) {
        goto cleanup;
    }

    step = "adding the port memory";
    status = DeviceInterruptAddMemoryResource(&port->Interrupt, 0, (uintptr_t)port, sizeof(*port), 0);
    if (status != OS_EOK) {
        goto cleanup;
    }

    step = "adding the data port";
    status = DeviceInterruptAddIoResource(&port->Interrupt, 0, data);
    if (status != OS_EOK) {
        goto cleanup;
    }

    step = "setting the handler";
    status = DeviceInterruptSetHandler(&port->Interrupt, 0, handler);
    if (status != OS_EOK) {
        goto cleanup;
    }

    step = "enabling";
    status = DeviceInterruptEnable(&port->Interrupt);
    if (status != OS_EOK) {
        goto cleanup;
    }

    step = "turning it on at the controller";
    status = PS2EnablePortInterrupt(port->Index);
    if (status == OS_EOK) {
        return OS_EOK;
    }

cleanup:
    ERROR("PS2: port %i: %s failed for the interrupt: %u", port->Index, step, status);

    // The interrupt keeps its state when this fails, so later cleanup can retry safely.
    cleanupStatus = DeviceInterruptDestroy(&port->Interrupt);
    if (cleanupStatus != OS_EOK) {
        ERROR("PS2: port %i: releasing the interrupt failed: %u", port->Index, cleanupStatus);
    }
    return status;
}

/**
 * MollenOS
 *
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

#ifndef _DRIVER_PS2_CONTROLLER_H_
#define _DRIVER_PS2_CONTROLLER_H_

#include <ddk/devices/acpi.h>
#include <ddk/devices/bus.h>
#include <ddk/interrupts/interrupt.h>
#include <gracht/link/socket.h>
#include <os/osdefs.h>
#include <ddk/io.h>

// Register offsets
#define PS2_REGISTER_DATA           0x00
#define PS2_REGISTER_STATUS         0x00
#define PS2_REGISTER_COMMAND        0x00

/* Some standard definitons for the PS2 controller 
 * like port count etc */
#define PS2_MAXPORTS                2
#define PS2_MAX_RETRIES             3
#define PS2_RINGBUFFER_SIZE         36      // Should be divisable between 3 and 4

/* Status definitons from reading the status
 * register in the PS2-Controller */
#define PS2_STATUS_OUTPUT_FULL      0x1
#define PS2_STATUS_INPUT_FULL       0x2

#define PS2_GET_CONFIGURATION       0x20
#define PS2_SET_CONFIGURATION       0x60
#define PS2_INTERFACETEST_PORT1     0xAB
#define PS2_INTERFACETEST_PORT2     0xA9
#define PS2_SELFTEST                0xAA
#define PS2_SELECT_PORT2            0xD4
#define PS2_ACK                     0xFA
#define PS2_RESET_PORT              0xFF
#define PS2_ENABLE_SCANNING         0xF4
#define PS2_DISABLE_SCANNING        0xF5
#define PS2_IDENTIFY_PORT           0xF2

#define PS2_SELFTEST_OK             0x55
#define PS2_INTERFACETEST_OK        0x00

#define PS2_DISABLE_PORT1           0xAD
#define PS2_ENABLE_PORT1            0xAE

#define PS2_DISABLE_PORT2           0xA7
#define PS2_ENABLE_PORT2            0xA8

/* Configuration definitions used by the above
 * commands to read/write the configuration of the PS 2 */
#define PS2_CONFIG_PORT1_IRQ        0x01
#define PS2_CONFIG_PORT2_IRQ        0x02
#define PS2_CONFIG_POST             0x04
#define PS2_CONFIG_PORT1_DISABLED   0x10
#define PS2_CONFIG_PORT2_DISABLED   0x20
#define PS2_CONFIG_TRANSLATION      0x40        /* First PS/2 port translation (1 = enabled, 0 = disabled) */

/* The IRQ lines the PS2 Controller uses, it's 
 * an ISA line so it's fixed */
#define PS2_PORT1_IRQ               0x01
#define PS2_PORT2_IRQ               0x0C

// The ACPI IDs of ps2.yaml (docs/acpi-device-bus-design.md, D27). The
// keyboard device describes the controller: its two I/O ports and the
// interrupt of the first port. The mouse device holds the interrupt of the
// second port.
#define PS2_ACPI_KEYBOARD_ID        "PNP0303"
#define PS2_ACPI_AUX_ID             "PNP0F13"

// The I/O ports of the controller, as the ACPI keyboard device lists them.
#define PS2_DATA_PORT               0x60
#define PS2_COMMAND_PORT            0x64

/* Command stack definitions */
#define PS2_FAILED_COMMAND          0xFF
#define PS2_RESEND_COMMAND          0xFE
#define PS2_ACK_COMMAND             0xFA

#define SIGNATURE_HAS_XLATION(sig) (sig == 0xAB41 || sig == 0xABC1)
#define SIGNATURE_IS_KEYBOARD(sig) (sig == 0xAB41 || sig == 0xABC1 || sig == 0xAB83)
#define SIGNATURE_IS_MOUSE(sig)    (sig != 0xFFFFFFFF && !SIGNATURE_IS_KEYBOARD(sig))

#define PS2_KEYMAP_SIZE ((256) / (sizeof(uint8_t) * 8))

typedef enum PS2CommandState {
    PS2Free             = 0,
    PS2InQueue          = 1,
    PS2WaitingResponse  = 2
} PS2CommandState_t;

typedef struct PS2Command {
    volatile PS2CommandState_t State;
    volatile uint8_t           SyncObject;
    int                        RetryCount;
    uint8_t                    Command;
    uint8_t                    Buffer[2];
    uint8_t*                   Response;
} PS2Command_t;

typedef enum PS2PortState {
    PortStateDisabled,
    PortStateEnabled,
    PortStateConnected,
    PortStateActive
} PS2PortState_t;

/**
 * Whether the device found on a port is registered with deviced. A port's
 * device is registered once the line of its interrupt is known. On an ACPI
 * machine that line belongs to a namespace device that may arrive later
 * (main.c).
 */
typedef enum PS2PortDeviceState {
    // No device was found on the port, or it is not registered yet.
    PS2PortDeviceNone,
    // A device was found, and waits for the ACPI device with its interrupt.
    PS2PortDeviceWaiting,
    // The device is registered, and DeviceId holds its ID.
    PS2PortDeviceRegistered
} PS2PortDeviceState_t;

typedef struct PS2Port {
    int                  Index;
    uuid_t               DeviceId;
    PS2PortDeviceState_t DeviceState;
    DeviceInterrupt_t    Interrupt;
    PS2Command_t         ActiveCommand;
    PS2PortState_t       State;
    unsigned int         Signature;
    int                  event_descriptor;

    // Device state information
    uint8_t      ResponseBuffer[PS2_RINGBUFFER_SIZE];
    unsigned int ResponseWriteIndex;
    unsigned int ResponseReadIndex;

    union {
        struct {
            uint8_t  xlation;
            uint8_t  scancode_set;
            uint8_t  repeat;
            uint8_t  delay;
            uint16_t modifiers;
            uint8_t  key_map[PS2_KEYMAP_SIZE];
        } keyboard;
        struct {
            uint8_t sampling;
            uint8_t mode;
            uint8_t buttonState;
        } mouse;
    } device_data;
} PS2Port_t;

/**
 * Which firmware described the controller, and so where the lines of its
 * ports come from.
 */
typedef enum PS2ControllerSource {
    // No controller was registered yet.
    PS2ControllerNotFound,
    // deviced registered a fixed BusDevice_t with the two ports
    // (bus/legacy/fixed.c). The ports use ISA IRQ 1 and 12.
    PS2ControllerLegacy,
    // The ACPI keyboard device (PS2_ACPI_KEYBOARD_ID) gave the ports and the
    // line of the first port. The ACPI mouse device (PS2_ACPI_AUX_ID) gives
    // the line of the second port.
    PS2ControllerAcpi
} PS2ControllerSource_t;

/**
 * @brief The controller. Device is the description it was found by, kept
 * until unload. DataSpace and CommandSpace are copies of its two I/O spaces,
 * which Data and Command point to once they are acquired. AuxDevice is the
 * ACPI mouse device, UUID_INVALID until it arrives. It may arrive before or
 * after the keyboard device. Configuration is the last configuration byte that
 * the controller took (PS2WriteConfiguration).
 */
typedef struct PS2Controller {
    PS2ControllerSource_t Source;
    Device_t*             Device;
    uuid_t                AuxDevice;
    DeviceIo_t            DataSpace;
    DeviceIo_t            CommandSpace;
    DeviceIo_t*           Command;
    DeviceIo_t*           Data;
    uint8_t               Configuration;
    PS2Port_t             Ports[PS2_MAXPORTS];
} PS2Controller_t;

/**
 * @brief Initializes the given port and tries to identify the device on the port.
 * The port's interrupt is set up for the legacy ISA line. The caller
 * registers the device it found (PS2RegisterDevice) once the line of the
 * port is known.
 *
 * @param port The port, with its Index set.
 * @return OS_EOK when a device was found, and its State is PortStateConnected.
 *         OS_ENOENT when the port is empty or does not exist, which is normal for
 *         the second port. OS_EUNKNOWN when the port could not be set up.
 */
__EXTERN oserr_t
PS2PortInitialize(
    _In_ PS2Port_t* port);

/**
 * @brief Registers the device found on a port with deviced, as a child of the
 * controller, so the driver gets it back and starts the keyboard or mouse.
 * Stores its ID in DeviceId.
 *
 * @param port A port whose State is PortStateConnected.
 * @return OS_EOK, or OS_EUNKNOWN when deviced refused the device.
 */
__EXTERN oserr_t
PS2RegisterDevice(
    _In_ PS2Port_t* port);

/**
 * @brief Installs the port's fast handler after identifying its attached device.
 * Both keyboard and mouse use the same event, I/O and port-memory layout.
 */
oserr_t
PS2PortRegisterInterrupt(
    _In_ PS2Port_t*        port,
    _In_ DeviceIo_t*       data,
    _In_ InterruptHandler_t handler);

/* PS2PortExecuteCommand 
 * Executes the given ps2 command, handles both retries and commands that
 * require response. */
__EXTERN oserr_t
PS2PortExecuteCommand(
    _In_ PS2Port_t* port,
    _In_ uint8_t    commandValue,
    _In_ uint8_t*   response);

/* PS2PortFinishCommand 
 * Finalizes the current command and executes the next command in queue (if any). */
__EXTERN oserr_t
PS2PortFinishCommand(
    _In_ PS2Port_t* port);

/* PS2ReadData
 * Reads a byte from the PS2 controller data port */
__EXTERN uint8_t
PS2ReadData(
    _In_ int Dummy);

/* PS2WriteData
 * Writes a data byte to the PS2 controller data port */
__EXTERN oserr_t
PS2WriteData(
    _In_ uint8_t Value);

/* PS2SendCommand
 * Writes the given command to the ps2-controller */
__EXTERN void
PS2SendCommand(
    _In_ uint8_t Command);

/**
 * @brief Writes the configuration byte of the controller and remembers it.
 *
 * @param configuration PS2_CONFIG_ flags.
 * @return OS_EOK, or OS_EUNKNOWN when the controller does not take the byte.
 */
__EXTERN oserr_t
PS2WriteConfiguration(
    _In_ uint8_t configuration);

/**
 * @brief Has the controller raise the interrupt of a port for each byte of its
 * device. Call this once the handler of the port is installed.
 *
 * @param portIndex 0 or 1.
 * @return OS_EOK, or OS_EUNKNOWN when the controller does not take its configuration.
 */
__EXTERN oserr_t
PS2EnablePortInterrupt(
    _In_ int portIndex);

/* PS2MouseInitialize 
 * Initializes an instance of an ps2-mouse on the given PS2-Controller port */
__EXTERN oserr_t
PS2MouseInitialize(
    _In_ PS2Controller_t* controller,
    _In_ int              index);

/* PS2MouseCleanup 
 * Cleans up the ps2-mouse instance on the given PS2-Controller port */
__EXTERN oserr_t
PS2MouseCleanup(
    _In_ PS2Controller_t* controller,
    _In_ int              index);

/* PS2MouseInterrupt 
 * Handles the ps2-mouse interrupt and processes the captured data */
__EXTERN void
PS2MouseInterrupt(
    _In_ PS2Port_t* Port);

/* PS2KeyboardInitialize 
 * Initializes an instance of an ps2-keyboard on the given PS2-Controller port */
__EXTERN oserr_t
PS2KeyboardInitialize(
    _In_ PS2Controller_t* controller,
    _In_ int              portIndex,
    _In_ int              translation);

/* PS2KeyboardCleanup 
 * Cleans up the ps2-keyboard instance on the given PS2-Controller port */
__EXTERN oserr_t
PS2KeyboardCleanup(
    _In_ PS2Controller_t* controller,
    _In_ int              portIndex);

/* PS2KeyboardInterrupt 
 * Handles the ps2-keyboard interrupt and processes the captured data */
__EXTERN void
PS2KeyboardInterrupt(
    _In_ PS2Port_t* port);

#endif //!_DRIVER_PS2_CONTROLLER_H_

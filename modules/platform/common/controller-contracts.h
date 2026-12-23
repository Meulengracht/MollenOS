/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * The chip functions of the controller contracts, one table per contract
 * (protocols/contracts/gpio.gr, clock.gr, pins.gr, reset.gr,
 * power_domain.gr, firmware.gr).
 *
 * A block type points to one table for each contract it serves. The adapter
 * of a contract (contract-<name>.c) handles the requests of deviced: it finds
 * the serving device and takes its ServeLock, takes the table of the
 * device's type, converts the arguments of the request and calls the chip
 * function with the device's State. A device of a type without the table,
 * or a table without the function, answers OS_ENOTSUPPORTED. The adapter
 * sends the answer after it released the lock.
 *
 * The table also names the gracht protocol of its contract, which the host
 * registers before the device serves. Set it with the PLATFORM_*_PROTOCOL
 * macro of the contract. The controller kinds a type enables in deviced
 * follow from the tables it sets: GPIO, clock, pins, reset, power domain
 * and firmware.
 *
 * Every chip function runs with the ServeLock of its device held, so two
 * requests of one device never run at the same time. Requests of different
 * devices can, so chip state that two devices share needs a lock of its own
 * in the driver (see controller-host.h). A chip function must never call
 * deviced: deviced holds the operation lock of the controller while it waits
 * for the answer.
 */

#ifndef __PLATFORM_CONTROLLER_CONTRACTS_H__
#define __PLATFORM_CONTROLLER_CONTRACTS_H__

#include <gracht/server.h>
#include <os/osdefs.h>
#include <stdbool.h>
#include <stdint.h>

// The protocols of the generated servers. A module that sets a table links
// the generated server of that contract.
extern gracht_protocol_t ctt_gpio_server_protocol;
extern gracht_protocol_t ctt_clock_server_protocol;
extern gracht_protocol_t ctt_pins_server_protocol;
extern gracht_protocol_t ctt_reset_server_protocol;
extern gracht_protocol_t ctt_power_domain_server_protocol;
extern gracht_protocol_t ctt_firmware_server_protocol;

#define PLATFORM_GPIO_PROTOCOL         .Protocol = &ctt_gpio_server_protocol
#define PLATFORM_CLOCK_PROTOCOL        .Protocol = &ctt_clock_server_protocol
#define PLATFORM_PINS_PROTOCOL         .Protocol = &ctt_pins_server_protocol
#define PLATFORM_RESET_PROTOCOL        .Protocol = &ctt_reset_server_protocol
#define PLATFORM_POWER_DOMAIN_PROTOCOL .Protocol = &ctt_power_domain_server_protocol
#define PLATFORM_FIRMWARE_PROTOCOL     .Protocol = &ctt_firmware_server_protocol

/**
 * @brief The bias of a pin state, as pins.gr sends it. The adapter refuses
 * any other value with OS_EINVALPARAMS before it calls the chip.
 */
enum PlatformPinBias {
    // Leave the bias as it is.
    PlatformPinBiasUnchanged = 0,
    // No pull resistor.
    PlatformPinBiasNone,
    PlatformPinBiasPullUp,
    PlatformPinBiasPullDown
};

/**
 * @brief gpio.gr. Lines are numbered as the controller's node numbers them.
 * SetDirection gets output true for an output, and the level of an output in
 * value. An input always gets value 0. InterruptRoute answers the index of
 * the device's own interrupt resource that carries the pin. The adapter
 * answers it as a direct route.
 */
typedef struct PlatformGpioOperations {
    gracht_protocol_t* Protocol;
    oserr_t (*SetDirection)(void* state, uint32_t line, bool output, uint32_t value);
    oserr_t (*SetValue)(void* state, uint32_t line, uint32_t value);
    oserr_t (*GetValue)(void* state, uint32_t line, uint32_t* valueOut);
    oserr_t (*InterruptRoute)(void* state, uint32_t pin, uint32_t flags, uint32_t* resourceOut);
    oserr_t (*InterruptConnect)(void* state, uint32_t pin, uint32_t flags, uint32_t line);
    oserr_t (*InterruptDisconnect)(void* state, uint32_t pin);
} PlatformGpioOperations_t;

/**
 * @brief clock.gr. Rates are in Hz. SetMinRate answers the rate the clock
 * runs at afterwards.
 */
typedef struct PlatformClockOperations {
    gracht_protocol_t* Protocol;
    oserr_t (*GetEnabled)(void* state, uint32_t clock, bool* enabledOut);
    oserr_t (*SetEnabled)(void* state, uint32_t clock, bool enabled);
    oserr_t (*GetRate)(void* state, uint32_t clock, uint64_t* rateOut);
    oserr_t (*SetMinRate)(void* state, uint32_t clock, uint64_t minimum, uint64_t* rateOut);
} PlatformClockOperations_t;

/**
 * @brief pins.gr. pin and function are device tree strings such as "gpio14"
 * and "uart0". An empty function changes only the pad.
 */
typedef struct PlatformPinsOperations {
    gracht_protocol_t* Protocol;
    oserr_t (*Apply)(void* state, const char* pin, const char* function, enum PlatformPinBias bias);
    oserr_t (*Restore)(void* state, const char* pin);
} PlatformPinsOperations_t;

/**
 * @brief reset.gr. Set puts a line into reset (asserted true) or lets the
 * device on it run (asserted false).
 */
typedef struct PlatformResetOperations {
    gracht_protocol_t* Protocol;
    oserr_t (*Set)(void* state, uint32_t line, bool asserted);
} PlatformResetOperations_t;

/**
 * @brief power_domain.gr.
 */
typedef struct PlatformPowerDomainOperations {
    gracht_protocol_t* Protocol;
    oserr_t (*SetEnabled)(void* state, uint32_t domain, bool enabled);
} PlatformPowerDomainOperations_t;

/**
 * @brief firmware.gr.
 */
typedef struct PlatformFirmwareOperations {
    gracht_protocol_t* Protocol;
    oserr_t (*StopDisplay)(void* state);
} PlatformFirmwareOperations_t;

#endif //!__PLATFORM_CONTROLLER_CONTRACTS_H__

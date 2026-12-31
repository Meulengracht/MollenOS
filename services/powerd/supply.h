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
 * Battery and AC adapter registry served by powerd (protocols/power.gr).
 * Callers hold their own string storage buffers so IPC serialization runs
 * outside the registry lock.
 */

#ifndef __POWERD_SUPPLY_H__
#define __POWERD_SUPPLY_H__

#include <os/osdefs.h>
#include <stdint.h>
#include <sys_power_service.h>

// Fixed table capacities and string buffer bounds (including NUL byte).
#define POWERD_MAX_BATTERIES    8U
#define POWERD_MAX_AC_ADAPTERS  4U
#define POWERD_MAX_SUPPLY_NAME  256U
#define POWERD_MAX_SUPPLY_TEXT  64U

// Unknown numeric telemetry value in battery_info.
#define POWERD_VALUE_UNKNOWN    0xFFFFFFFFU

/**
 * Lifecycle state for a slot in the battery or AC adapter table.
 */
enum PowerSupplySlotState {
    PowerSupplySlotEmpty = 0,
    PowerSupplySlotActive
};

/**
 * @brief Caller-owned backing buffers for one battery_info snapshot.
 * The string pointers inside struct sys_battery_info point into these arrays.
 */
typedef struct PowerBatteryStorage {
    char Name[POWERD_MAX_SUPPLY_NAME];
    char Model[POWERD_MAX_SUPPLY_TEXT];
    char Serial[POWERD_MAX_SUPPLY_TEXT];
    char BatteryType[POWERD_MAX_SUPPLY_TEXT];
    char OemInfo[POWERD_MAX_SUPPLY_TEXT];
} PowerBatteryStorage_t;

/**
 * @brief Caller-owned backing buffer for one ac_adapter_info snapshot.
 * The name pointer inside struct sys_ac_adapter_info points into this array.
 */
typedef struct PowerAcAdapterStorage {
    char Name[POWERD_MAX_SUPPLY_NAME];
} PowerAcAdapterStorage_t;

/**
 * @brief Initializes the battery and AC adapter registry lock and slots.
 * Must be called once before any lookup or report handler runs.
 */
__EXTERN void
PowerSupplyInitialize(void);

/**
 * @brief Inserts or updates a battery entry keyed by info->name.
 * Existing entries keep their assigned ID. New entries receive the next
 * monotonic ID starting at 1.
 *
 * @param info      Incoming battery snapshot from a caller.
 * @param idOut     Receives the assigned stable ID on success, or 0 on error.
 * @param storedOut Receives a snapshot pointing into storage for broadcasting.
 * @param storage   Caller-owned string buffers populated on success.
 * @return OS_EOK on success, OS_EINVALPARAMS for invalid inputs or enums,
 *         or OS_EBUFFER when the table is full.
 */
__EXTERN oserr_t
PowerSupplyReportBattery(
    _In_  const struct sys_battery_info* info,
    _Out_ uint32_t*                      idOut,
    _Out_ struct sys_battery_info*       storedOut,
    _Out_ PowerBatteryStorage_t*         storage);

/**
 * @brief Inserts or updates an AC adapter entry keyed by info->name.
 * Existing entries keep their assigned ID. New entries receive the next
 * monotonic ID starting at 1.
 *
 * @param info      Incoming AC adapter snapshot from a caller.
 * @param idOut     Receives the assigned stable ID on success, or 0 on error.
 * @param storedOut Receives a snapshot pointing into storage for broadcasting.
 * @param storage   Caller-owned string buffer populated on success.
 * @return OS_EOK on success, OS_EINVALPARAMS for invalid inputs or enum values,
 *         or OS_EBUFFER when the table is full.
 */
__EXTERN oserr_t
PowerSupplyReportAcAdapter(
    _In_  const struct sys_ac_adapter_info* info,
    _Out_ uint32_t*                         idOut,
    _Out_ struct sys_ac_adapter_info*       storedOut,
    _Out_ PowerAcAdapterStorage_t*          storage);

/**
 * @brief Returns the active battery with the lowest ID strictly greater than after.
 *
 * @param after   Last seen battery ID, or 0 to fetch the first battery.
 * @param infoOut Receives the snapshot pointing into storage on success.
 * @param storage Caller-owned string buffers populated on success.
 * @return OS_EOK when a battery is found, OS_EINVALPARAMS for NULL pointers,
 *         or OS_ENOENT when no active battery has a higher ID.
 */
__EXTERN oserr_t
PowerSupplyGetBattery(
    _In_  uint32_t                 after,
    _Out_ struct sys_battery_info* infoOut,
    _Out_ PowerBatteryStorage_t*   storage);

/**
 * @brief Returns the active AC adapter with the lowest ID strictly greater than after.
 *
 * @param after   Last seen adapter ID, or 0 to fetch the first adapter.
 * @param infoOut Receives the snapshot pointing into storage on success.
 * @param storage Caller-owned string buffer populated on success.
 * @return OS_EOK when an adapter is found, OS_EINVALPARAMS for NULL pointers,
 *         or OS_ENOENT when no active adapter has a higher ID.
 */
__EXTERN oserr_t
PowerSupplyGetAcAdapter(
    _In_  uint32_t                    after,
    _Out_ struct sys_ac_adapter_info* infoOut,
    _Out_ PowerAcAdapterStorage_t*    storage);

#endif //!__POWERD_SUPPLY_H__

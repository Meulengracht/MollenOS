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
 * ACPI Control Method Battery (PNP0C0A) and AC Adapter (ACPI0003) interface
 * internal to services/deviced/firmware/acpi/. power.c evaluates ACPI objects
 * and power-ipc.c publishes snapshots to powerd asynchronously.
 */

#ifndef __FIRMWARE_ACPI_POWER_H__
#define __FIRMWARE_ACPI_POWER_H__

#include <ddk/devices/acpi.h>
#include <firmware/acpi/acpica.h>
#include <os/osdefs.h>
#include <stdint.h>

// Maximum tracked devices and text field buffer lengths (including NUL byte).
#define ACPI_POWER_MAX_BATTERIES        8U
#define ACPI_POWER_MAX_AC_ADAPTERS      4U
#define ACPI_POWER_MAX_TEXT             64U

// Sentinel value for unknown numeric battery fields (ACPI 6.5, section 10.2.2).
#define ACPI_POWER_VALUE_UNKNOWN        0xFFFFFFFFU

// ACPI _BST state bitmask (ACPI 6.5, section 10.2.2.6).
#define ACPI_BATTERY_STATE_DISCHARGING      0x01U
#define ACPI_BATTERY_STATE_CHARGING         0x02U
#define ACPI_BATTERY_STATE_CRITICAL         0x04U
#define ACPI_BATTERY_STATE_CHARGE_LIMITING  0x08U

enum AcpiBatteryPresence {
    AcpiBatteryAbsent = 0,
    AcpiBatteryPresent
};

enum AcpiBatteryUnit {
    AcpiBatteryUnitMwh = 0,
    AcpiBatteryUnitMah = 1
};

enum AcpiBatteryTechnology {
    AcpiBatteryTechPrimary = 0,
    AcpiBatteryTechSecondary = 1
};

enum AcpiAcAdapterState {
    AcpiAcOffline = 0,
    AcpiAcOnline = 1,
    AcpiAcUnknown = 2
};

/**
 * @brief Snapshot of one ACPI Control Method Battery (PNP0C0A).
 * Numeric fields use ACPI_POWER_VALUE_UNKNOWN when unavailable.
 */
struct AcpiBatterySnapshot {
    char                       Path[ACPI_DEVICE_MAX_PATH];
    enum AcpiBatteryPresence   Presence;
    enum AcpiBatteryUnit       Unit;
    enum AcpiBatteryTechnology Technology;
    uint32_t                   State;
    uint32_t                   Percentage;
    uint32_t                   DesignCapacity;
    uint32_t                   LastFullCapacity;
    uint32_t                   DesignVoltageMv;
    uint32_t                   WarningCapacity;
    uint32_t                   LowCapacity;
    uint32_t                   CycleCount;
    uint32_t                   PresentRate;
    uint32_t                   RemainingCapacity;
    uint32_t                   PresentVoltageMv;
    char                       Model[ACPI_POWER_MAX_TEXT];
    char                       Serial[ACPI_POWER_MAX_TEXT];
    char                       BatteryType[ACPI_POWER_MAX_TEXT];
    char                       OemInfo[ACPI_POWER_MAX_TEXT];
};

/**
 * @brief Snapshot of one ACPI AC Adapter (ACPI0003).
 */
struct AcpiAcAdapterSnapshot {
    char                    Path[ACPI_DEVICE_MAX_PATH];
    enum AcpiAcAdapterState State;
};

/**
 * @brief Discovers present PNP0C0A batteries and ACPI0003 AC adapters,
 * evaluates their initial state, and reports snapshots to powerd.
 * Runs on the AML thread after EC setup completes.
 */
__EXTERN void
AcpiPowerInitialize(void);

/**
 * @brief Handles an ACPI Notify event for a tracked battery or AC adapter.
 * Runs on the AML thread inside the global notify handler.
 *
 * @param device     Target ACPI handle.
 * @param notifyType ACPI notification code (0x00, 0x01, 0x80, 0x81).
 * @return Non-zero if device matched a tracked battery or AC adapter, 0 otherwise.
 */
__EXTERN int
AcpiPowerHandleNotify(
    _In_ ACPI_HANDLE device,
    _In_ UINT32      notifyType);

/**
 * @brief Publishes a battery snapshot to powerd asynchronously (power-ipc.c).
 * Host tests replace this symbol with a recording stub.
 */
__EXTERN void
AcpiPowerReportBattery(
    _In_ const struct AcpiBatterySnapshot* snapshot);

/**
 * @brief Publishes an AC adapter snapshot to powerd asynchronously (power-ipc.c).
 * Host tests replace this symbol with a recording stub.
 */
__EXTERN void
AcpiPowerReportAcAdapter(
    _In_ const struct AcpiAcAdapterSnapshot* snapshot);

#endif //!__FIRMWARE_ACPI_POWER_H__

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
 * Generic AArch64 power-off and reset (ArchSystemPower) through PSCI
 * SYSTEM_OFF and SYSTEM_RESET. The firmware tells which call method (SMC or
 * HVC) to use in the ACPI FADT or the device tree.
 */
#define __MODULE "POWR"

#include <arch/interrupts.h>
#include <arch/utils.h>
#include <debug.h>
#include "private.h"

// PSCI status for a function the firmware does not implement.
#define __PSCI_NOT_SUPPORTED (-1)

oserr_t
ArchSystemPower(
    _In_ enum OSSystemPowerKind kind)
{
    const char* name;
    uint64_t    function;
    int64_t     status;

    switch (kind) {
        case OSSYSTEMPOWER_OFF:
            function = ARM64_PSCI_SYSTEM_OFF;
            name = "SYSTEM_OFF";
            break;
        case OSSYSTEMPOWER_REBOOT:
            function = ARM64_PSCI_SYSTEM_RESET;
            name = "SYSTEM_RESET";
            break;
        default:
            return OS_EINVALPARAMS;
    }

    if (g_arm64Platform.PsciConduit != VBOOT_PSCI_SMC && g_arm64Platform.PsciConduit != VBOOT_PSCI_HVC) {
        ERROR("ArchSystemPower: the firmware describes no PSCI call method, so %s cannot be sent", name);
        return OS_ENOTSUPPORTED;
    }

    // Both calls take no arguments, and only return when the firmware cannot
    // do what was asked. Interrupts stay disabled, as the caller halts this
    // core next.
    InterruptDisable();
    status = Arm64PsciCall(function, 0, 0, 0);
    ERROR("ArchSystemPower: PSCI %s failed: %lld", name, (long long)status);
    if (status == __PSCI_NOT_SUPPORTED) {
        return OS_ENOTSUPPORTED;
    }
    return OS_EUNKNOWN;
}

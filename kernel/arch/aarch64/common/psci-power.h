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
 * Power-off and reset through PSCI SYSTEM_OFF and SYSTEM_RESET. The
 * firmware tells which call method (SMC or HVC) to use in the ACPI FADT or
 * the device tree. Generic AArch64 builds use it for ArchSystemPower
 * (power-psci.c), and Raspberry Pi builds when the device tree describes
 * PSCI (rpi/power.c), as the Raspberry Pi 5 tree does.
 *
 * The functions are in this header so both builds share one copy without a
 * second source file in the Raspberry Pi build. Include it in one source
 * file of a build only.
 */

#ifndef __VALI_AARCH64_PSCI_POWER_H__
#define __VALI_AARCH64_PSCI_POWER_H__

#include <arch/interrupts.h>
#include <debug.h>
#include "private.h"

// PSCI status for a function the firmware does not implement.
#define ARM64_PSCI_STATUS_NOT_SUPPORTED (-1)

/**
 * @brief Tells whether the firmware described a PSCI call method.
 *
 * @return Nonzero when PSCI can be called (SMC or HVC).
 */
static inline int
Arm64PsciAvailable(void)
{
    return g_arm64Platform.PsciConduit == VBOOT_PSCI_SMC || g_arm64Platform.PsciConduit == VBOOT_PSCI_HVC;
}

/**
 * @brief Turns the machine off or resets it through PSCI. Interrupts are
 * disabled before the call, and stay disabled when it returns, as the
 * caller halts the core next.
 *
 * @param kind OSSYSTEMPOWER_OFF or OSSYSTEMPOWER_REBOOT.
 * @return Does not return when it works. OS_EINVALPARAMS for another kind,
 *         OS_ENOTSUPPORTED when the firmware described no call method or does
 *         not implement the function, OS_EUNKNOWN for any other failure.
 */
static inline oserr_t
Arm64PsciSystemPower(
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

    if (!Arm64PsciAvailable()) {
        ERROR("Arm64PsciSystemPower: the firmware describes no PSCI call method, so %s cannot be sent", name);
        return OS_ENOTSUPPORTED;
    }

    // Both calls take no arguments, and only return when the firmware cannot
    // do what was asked.
    InterruptDisable();
    status = Arm64PsciCall(function, 0, 0, 0);
    ERROR("Arm64PsciSystemPower: PSCI %s failed: %lld", name, (long long)status);
    if (status == ARM64_PSCI_STATUS_NOT_SUPPORTED) {
        return OS_ENOTSUPPORTED;
    }
    return OS_EUNKNOWN;
}

#endif //!__VALI_AARCH64_PSCI_POWER_H__

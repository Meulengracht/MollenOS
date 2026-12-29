/**
 * Copyright, Philip Meulengracht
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
 * Platform Lifecycle Interface
 * - Machine initialization, topology fallback, timer setup, and power control.
 */

#ifndef __VALI_ARCH_PLATFORM_H__
#define __VALI_ARCH_PLATFORM_H__

#include <os/osdefs.h>
#include <os/types/power.h>

DECL_STRUCT(SystemCpu);
DECL_STRUCT(SystemCpuCore);

/**
 * @brief Initializes the underlying platform and fills the boot processor and
 * core structures with architecture data.
 *
 * Called early during boot before memory management is initialized.
 *
 * @param cpu  Pointer to the primary processor structure.
 * @param core Pointer to the boot core structure.
 */
KERNELAPI void KERNELABI
ArchPlatformInitialize(
    _In_ SystemCpu_t*     cpu,
    _In_ SystemCpuCore_t* core);

/**
 * @brief Configures the machine for UMA mode (no NUMA domains).
 *
 * Called when firmware tables do not describe multiple memory domains.
 */
KERNELAPI void KERNELABI
ArchPlatformSetUmaMode(void);

/**
 * @brief Registers and starts the platform timers needed by the kernel.
 *
 * Called after interrupts are initialized.
 *
 * @return OS_EOK on success, or an error if required timer hardware is missing.
 */
KERNELAPI oserr_t KERNELABI
ArchPlatformInitializeTimers(void);

/**
 * @brief Turns the machine off or resets it through firmware or hardware.
 *
 * Called by the power system call (kernel/api/power.c) on the last running
 * core after all other cores have been asked to halt. Interrupts are enabled
 * on entry because some platforms run firmware code that requires them first.
 * The implementation disables interrupts before the final step.
 *
 * @param kind OSSYSTEMPOWER_OFF or OSSYSTEMPOWER_REBOOT.
 * @return Does not return on success. Returns OS_ENOTSUPPORTED when the
 *         platform has no power control path, OS_EINVALPARAMS for an unknown
 *         kind, or OS_EUNKNOWN when firmware or hardware did not act.
 */
KERNELAPI oserr_t KERNELABI
ArchPlatformPower(
    _In_ enum OSSystemPowerKind kind);

#endif //!__VALI_ARCH_PLATFORM_H__

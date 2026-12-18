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
 */

#ifndef __VALI_ARM64_DEVICETREE_H__
#define __VALI_ARM64_DEVICETREE_H__

#include <arch/aarch64/arch.h>
#include <arm64/device-pool-fdt.h>
#include <arm64/gic-interrupt.h>
#include <arm64/platform.h>
#include <arm64/serial-console.h>
#include <firmware/dt/devicetree.h>
#include <os/osdefs.h>

// Parsed description of one enabled processor node from the device tree.
struct Arm64DeviceTreeCpuDescription {
    uint64_t     Affinity;
    uint64_t     ReleaseAddress;
    // Method used to enable the CPU (spin-table or PSCI).
    unsigned int EnableMethod;
};

// Temporary platform state collected while reading the device tree.
struct Arm64DeviceTreePlatformDescription {
    struct Arm64DeviceTreeCpuDescription Cpus[ARM64_CPU_COUNT];
    struct Arm64Platform                 Platform;
    uint32_t                             GicPhandle;
    unsigned int                         Count;
    unsigned int                         BootIndex;
};

/**
 * @brief Reads CPU, GIC, timer, PSCI, and console configuration from the device tree.
 *
 * Validates all enabled CPUs, GIC register frames, physical timer interrupt,
 * secondary enable methods, and optional stdout-path serial console into
 * descriptionOut without modifying global state or initializing hardware.
 *
 * @param tree           Parsed device tree blob.
 * @param bootAffinity   MPIDR affinity bits of the running boot CPU.
 * @param descriptionOut Receives the validated platform and CPU description.
 * @return OS_EOK on success, or an error status if any required entry is invalid.
 */
__EXTERN oserr_t
Arm64DeviceTreeReadPlatform(
    _In_  const DeviceTree_t*                         tree,
    _In_  uint64_t                                    bootAffinity,
    _Out_ struct Arm64DeviceTreePlatformDescription*  descriptionOut);

#endif //!__VALI_ARM64_DEVICETREE_H__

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

#ifndef __VALI_ARM64_PLATFORM_H__
#define __VALI_ARM64_PLATFORM_H__

#include <arm64/its.h>
#include <os/osdefs.h>

// Firmware CPU enable methods, shared by discovery and secondary startup.
#define ARM64_CPU_ENABLE_SPIN_TABLE 1U
#define ARM64_CPU_ENABLE_PSCI       2U

// Spin-table release slots hold one naturally aligned 64-bit entry address.
#define ARM64_CPU_RELEASE_ALIGNMENT 8U

// Console discovery must cover through PL011 FR (offset 0x18, 4 bytes wide)
// and through GENI TX_FIFO_STATUS (offset 0x800, 4 bytes wide).
#define ARM64_UART_REGION_MINIMUM   0x1cU
#define ARM64_GENI_REGION_MINIMUM   0x804U

// The GIC programming interfaces the kernel drives. Version 2 uses the
// memory-mapped CPU interface, version 3 the ICC system registers. Firmware
// readers store one of these in Arm64GicDescription.Version. A GICv4 is
// stored as version 3, as the kernel only uses its GICv3 interface.
#define ARM64_GIC_VERSION_2 2U
#define ARM64_GIC_VERSION_3 3U

// Physical address range for one GIC hardware block, such as a redistributor.
struct Arm64GicRegion {
    uint64_t Base;
    uint64_t Length;
};

// Firmware-reported layout of the ARM Generic Interrupt Controller (GIC).
// Version is ARM64_GIC_VERSION_2 or ARM64_GIC_VERSION_3. Regions holds extra
// GICv3 blocks such as redistributors.
// ItsCount and ItsControllers hold any GICv3 ITS units listed in ACPI MADT,
// or zero and NULL on platforms without an ITS.
// GicId holds the firmware identifier of the GIC (the MADT GIC ID on ACPI
// platforms, or the device tree phandle on device tree platforms).
// GicId fills the 4-byte padding after ItsCount so the offsets of ItsCount,
// ItsControllers, and the fields after Arm64GicDescription stay unchanged.
struct Arm64GicDescription {
    uint64_t               Distributor;
    uint64_t               CpuInterface;
    uint64_t               DistributorLength;
    uint64_t               CpuInterfaceLength;
    unsigned int           Version;
    unsigned int           RegionCount;
    struct Arm64GicRegion* Regions;
    unsigned int           ItsCount;
    uint32_t               GicId;
    Arm64ItsDescription_t* ItsControllers;
};

// The kind of UART at Arm64Platform.Uart, which selects the early console
// backend. PL011 is zero, so the device tree platforms, which only describe
// PL011 consoles, select it without setting the field.
enum Arm64UartKind {
    Arm64UartPl011 = 0,
    // The Qualcomm GENI serial engine in UART mode.
    Arm64UartGeni
};

struct Arm64Platform {
    struct Arm64GicDescription Gic;
    uint64_t                   Uart;
    uint64_t                   UartLength;
    unsigned int               TimerInterrupt;
    unsigned int               TimerFlags; // INTERRUPT_ACPICONFORM_* flags
    unsigned int               PsciConduit;
    enum Arm64UartKind         UartKind;
};

extern struct Arm64Platform g_arm64Platform;

#endif //!__VALI_ARM64_PLATFORM_H__

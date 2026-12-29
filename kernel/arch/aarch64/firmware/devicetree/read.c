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

#include <arm64/layout.h>
#include <arm64/cpu.h>
#include <arm64/devicetree.h>
#include <arm64/gic-ids.h>
#include <arm64/platform.h>
#include <debug.h>
#include <os/types/interrupt.h>
#include <string.h>
#include <vboot/vboot.h>

// The unnamed timer binding lists the nonsecure physical timer second.
#define ARM64_DT_PHYSICAL_TIMER_INDEX 1U

// Intermediate parse state collecting node pointers alongside the output description.
struct __DeviceTreeScan {
    struct Arm64DeviceTreePlatformDescription* Output;
    const DeviceTreeNode_t*                    Gic;
    const DeviceTreeNode_t*                    Timer;
};

static oserr_t
__ReadCpu(
    _In_  const DeviceTreeNode_t*               node,
    _Out_ struct Arm64DeviceTreeCpuDescription* cpu)
{
    const char* method = DeviceTreeReadString(node, "enable-method");
    oserr_t     status;

    status = DeviceTreeReadInteger(node, "reg", &cpu->Affinity);
    if (status != OS_EOK || (cpu->Affinity & ~ARM64_MPIDR_AFFINITY_MASK)) {
        return OS_EINVALPARAMS;
    }

    cpu->EnableMethod = 0;
    cpu->ReleaseAddress = 0;

    if (method && !strcmp(method, "spin-table")) {
        cpu->EnableMethod = ARM64_CPU_ENABLE_SPIN_TABLE;
        status = DeviceTreeReadInteger(node, "cpu-release-addr", &cpu->ReleaseAddress);
        if (status != OS_EOK || !cpu->ReleaseAddress) {
            return OS_EINVALPARAMS;
        }
        if (cpu->ReleaseAddress & (ARM64_CPU_RELEASE_ALIGNMENT - 1)) {
            return OS_EINVALPARAMS;
        }
    } else if (method && !strcmp(method, "psci")) {
        cpu->EnableMethod = ARM64_CPU_ENABLE_PSCI;
    } else if (method) {
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

static oserr_t
__ReadGic(
    _In_  const DeviceTreeNode_t* node,
    _Out_ struct Arm64Platform*   platform)
{
    uint64_t                    cells;
    oserr_t                     status;
    const DeviceTreeProperty_t* controller;

    controller = DeviceTreeGetProperty(node, "interrupt-controller");
    if (!controller) {
        return OS_EINVALPARAMS;
    }

    status = DeviceTreeReadInteger(node, "#interrupt-cells", &cells);
    if (status != OS_EOK || cells != ARM64_DT_GIC_CELLS) {
        return OS_EINVALPARAMS;
    }

    platform->Gic.Version = ARM64_GIC_VERSION_2;
    platform->Gic.GicId = node->Phandle;

    // Read the GIC distributor and CPU interface registers from the device tree.
    status = DeviceTreeReadRegister(
        node,
        0,
        &platform->Gic.Distributor,
        &platform->Gic.DistributorLength
    );
    if (status != OS_EOK) {
        return status;
    }

    status = DeviceTreeReadRegister(
        node,
        1,
        &platform->Gic.CpuInterface,
        &platform->Gic.CpuInterfaceLength
    );
    if (status != OS_EOK) {
        return status;
    }

    if (platform->Gic.DistributorLength < ARM64_GIC_REGION_MINIMUM ||
        platform->Gic.CpuInterfaceLength < ARM64_GIC_REGION_MINIMUM) {
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

static oserr_t
__FindPhysicalTimerIndex(
    _In_  const DeviceTreeNode_t* node,
    _Out_ unsigned int*           indexOut)
{
    const DeviceTreeProperty_t* names;
    unsigned int                index = 0;
    uint32_t                    offset = 0;
    const char*                 name;
    const char*                 end;

    // Without names the binding orders secure physical, nonsecure physical,
    // virtual, then hypervisor timers. A named list may omit the secure timer.
    names = DeviceTreeGetProperty(node, "interrupt-names");
    if (!names) {
        *indexOut = ARM64_DT_PHYSICAL_TIMER_INDEX;
        return OS_EOK;
    }

    while (offset < names->Length) {
        name = (const char*)names->Value + offset;
        end = memchr(name, 0, names->Length - offset);
        if (!end) {
            return OS_EINVALPARAMS;
        }

        if (!strcmp(name, "phys")) {
            *indexOut = index;
            return OS_EOK;
        }

        offset += (uint32_t)(end - name) + 1;
        index++;
    }
    return OS_ENOTSUPPORTED;
}

static oserr_t
__ReadTimer(
    _In_  const DeviceTree_t*     tree,
    _In_  const DeviceTreeNode_t* node,
    _In_  const DeviceTreeNode_t* gic,
    _Out_ struct Arm64Platform*   platform)
{
    DeviceTreeReference_t reference;
    Arm64GicInterrupt_t   interrupt;
    unsigned int          index;
    unsigned int          trigger;
    oserr_t               status;

    status = __FindPhysicalTimerIndex(node, &index);
    if (status != OS_EOK) {
        return status;
    }

    status = DeviceTreeReadInterrupt(tree, node, index, &reference);
    if (status != OS_EOK) {
        return status;
    }

    if (reference.Node != gic) {
        return OS_ENOTSUPPORTED;
    }

    status = Arm64GicDecodeInterrupt(&reference, &interrupt);
    if (status != OS_EOK) {
        return status;
    }

    if (!interrupt.Private) {
        return OS_ENOTSUPPORTED;
    }

    trigger = interrupt.Flags & ARM64_DT_GIC_TRIGGER_MASK;
    if (trigger != ARM64_DT_GIC_LEVEL_HIGH && trigger != ARM64_DT_GIC_LEVEL_LOW) {
        return OS_ENOTSUPPORTED;
    }

    platform->TimerInterrupt = interrupt.Line;
    // Convert the DT cells to the kernel's interrupt flags, so the timer code
    // gets the same format as when booting with ACPI. The PPI polarity is
    // wired by the platform, and the GIC driver never programs it.
    platform->TimerFlags = INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_TRIGGERMODE;
    if (trigger == ARM64_DT_GIC_LEVEL_LOW) {
        platform->TimerFlags |= INTERRUPT_ACPICONFORM_POLARITY;
    }
    return OS_EOK;
}

static oserr_t
__ReadPsci(
    _In_    const DeviceTreeNode_t* node,
    _InOut_ struct Arm64Platform*   platform)
{
    const char* method;

    method = DeviceTreeReadString(node, "method");
    if (!method) {
        return OS_EINVALPARAMS;
    }

    if (!strcmp(method, "smc")) {
        platform->PsciConduit = VBOOT_PSCI_SMC;
    } else if (!strcmp(method, "hvc")) {
        platform->PsciConduit = VBOOT_PSCI_HVC;
    } else {
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

static oserr_t
__DiscoverPlatform(
    _In_    const DeviceTree_t*     tree,
    _In_    uint64_t                bootAffinity,
    _InOut_ struct __DeviceTreeScan* scan)
{
    struct Arm64DeviceTreePlatformDescription* output = scan->Output;
    const DeviceTreeNode_t*                    node;
    const DeviceTreeNode_t*                    cpuRoot;
    const char*                                type;
    unsigned int                               index;
    oserr_t                                    status;

    cpuRoot = DeviceTreeFindPath(tree, "/cpus");
    if (!cpuRoot) {
        return OS_ENOENT;
    }

    for (node = tree->Nodes; node; node = node->NextNode) {
        type = DeviceTreeReadString(node, "device_type");

        if (!DeviceTreeIsEnabled(node)) {
            continue;
        }

        if (node->Parent == cpuRoot && type && !strcmp(type, "cpu")) {
            if (output->Count == ARM64_CPU_COUNT) {
                return OS_EOVERFLOW;
            }

            status = __ReadCpu(node, &output->Cpus[output->Count]);
            if (status != OS_EOK) {
                return status;
            }

            for (index = 0; index < output->Count; index++) {
                if (output->Cpus[index].Affinity == output->Cpus[output->Count].Affinity) {
                    return OS_EINVALPARAMS;
                }
            }

            if (output->Cpus[output->Count].Affinity == bootAffinity) {
                output->BootIndex = output->Count;
            }
            output->Count++;
        } else if (DeviceTreeIsCompatible(node, "arm,gic-400") ||
                   DeviceTreeIsCompatible(node, "arm,cortex-a15-gic")) {
            if (scan->Gic) {
                return OS_ENOTSUPPORTED;
            }
            scan->Gic = node;
        } else if (DeviceTreeIsCompatible(node, "arm,armv8-timer")) {
            if (scan->Timer) {
                return OS_EINVALPARAMS;
            }
            scan->Timer = node;
        } else if (DeviceTreeIsCompatible(node, "arm,psci-0.2") ||
                   DeviceTreeIsCompatible(node, "arm,psci-1.0")) {
            status = __ReadPsci(node, &output->Platform);
            if (status != OS_EOK) {
                return status;
            }
        }
    }

    if (output->BootIndex == ARM64_CPU_COUNT || !scan->Gic || !scan->Timer) {
        return OS_ENOENT;
    }
    return OS_EOK;
}

/**
 * @brief Puts the serial console into the platform description.
 *
 * Where the console comes from depends on the build, see serial-console.h.
 * Uart and UartLength stay zero when there is no usable console. A console
 * behind a bus the kernel can't translate, such as PCI, counts as no console.
 *
 * A normal build returns the error from Arm64DeviceTreeFindConsole when the
 * stdout-path node's register range is broken: it can't be read, it doesn't
 * fit the bus ranges, or it is too short to hold FR. A VALI_RPI5_EARLY_SERIAL
 * build uses the address it was built with and never fails here.
 */
static oserr_t
__ReadConsole(
    _In_    const DeviceTree_t*   tree,
    _InOut_ struct Arm64Platform* platform)
{
    Arm64DeviceTreeConsole_t console;
    oserr_t                  status;

    // RP1 UART0 has 0x100 bytes of registers, and the SoC PL011s have 0x200
    // bytes. Both hold FR at 0x18, the last register the kernel uses.
    // Arm64MapDevice maps the one 4 KiB page that holds the range. On RP1 the
    // next peripheral starts 16 KiB further on, so that page holds no other
    // device.
    status = Arm64DeviceTreeFindConsole(
        tree,
        ARM64_UART_REGION_MINIMUM,
        &console
    );
    if (status != OS_EOK) {
        ERROR("DT: the /chosen stdout-path console has a broken register range: %u", status);
        return status;
    }

    platform->Uart = console.Address;
    platform->UartLength = console.Length;
    return OS_EOK;
}

oserr_t
Arm64DeviceTreeReadPlatform(
    _In_  const DeviceTree_t*                         tree,
    _In_  uint64_t                                    bootAffinity,
    _Out_ struct Arm64DeviceTreePlatformDescription*  descriptionOut)
{
    struct __DeviceTreeScan scan = { 0 };
    unsigned int            index;
    oserr_t                 status;

    if (tree == NULL || descriptionOut == NULL) {
        return OS_EINVALPARAMS;
    }

    memset(descriptionOut, 0, sizeof(*descriptionOut));
    // BootIndex starts outside the valid index range so discovery detects a
    // missing boot CPU node.
    descriptionOut->BootIndex = ARM64_CPU_COUNT;
    scan.Output = descriptionOut;

    status = __DiscoverPlatform(tree, bootAffinity, &scan);
    if (status != OS_EOK) {
        return status;
    }

    status = __ReadGic(scan.Gic, &descriptionOut->Platform);
    if (status != OS_EOK) {
        return status;
    }

    status = __ReadTimer(tree, scan.Timer, scan.Gic, &descriptionOut->Platform);
    if (status != OS_EOK) {
        return status;
    }

    // Every additional configured CPU needs a usable way to leave firmware
    // startup. Reject unsupported descriptions now, rather than advertising
    // CPUs that the later secondary-start path cannot bring online.
    for (index = 0; index < descriptionOut->Count; index++) {
        // Firmware has already started the boot CPU, so it does not need an
        // enable-method.
        if (index == descriptionOut->BootIndex) {
            continue;
        }

        if (!descriptionOut->Cpus[index].EnableMethod) {
            return OS_ENOTSUPPORTED;
        }

        if (descriptionOut->Cpus[index].EnableMethod == ARM64_CPU_ENABLE_PSCI &&
            !descriptionOut->Platform.PsciConduit) {
            return OS_ENOTSUPPORTED;
        }
    }

    status = __ReadConsole(tree, &descriptionOut->Platform);
    if (status != OS_EOK) {
        return status;
    }

    return OS_EOK;
}

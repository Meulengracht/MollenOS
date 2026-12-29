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
 * Raspberry Pi power-off and reset (ArchPlatformPower).
 *
 * Which way is used:
 * 1. PSCI, when the device tree describes it. The Raspberry Pi 5 tree has an
 *    "arm,psci-1.0" node with method "smc". Some Raspberry Pi 4 firmware,
 *    such as Trusted Firmware-A, describes PSCI as well. PSCI goes first, as
 *    the firmware then owns the reset and may have to act in the secure
 *    world first.
 * 2. For a reset without PSCI, or when the PSCI reset returned, the
 *    watchdog of the power management block (PM) of the BCM2835 family,
 *    which the BCM2711 of the Raspberry Pi 4 has. RpiPowerInitialize finds
 *    and maps it at boot.
 * 3. For a power-off without PSCI, the halt of the boot firmware, when the
 *    tree marks the block as "system-power-controller", as the Raspberry
 *    Pi 4 tree does. The hook writes boot partition 63 to PM_RSTS and then
 *    resets through the watchdog. After the reset the boot firmware reads
 *    partition 63, and instead of starting the system again it halts. The
 *    board then stays off until its power is cycled. The Raspberry Pi cannot
 *    cut its own power, so what the LED and the power chip do in that state
 *    is up to the firmware, not the kernel. Linux does the same,
 *    bcm2835_power_off in drivers/watchdog/bcm2835_wdt.c.
 * 4. Otherwise a power-off is not supported. The kernel then halts every
 *    core, and the power can be cut by hand.
 */
#define __MODULE "POWR"

#include <arch/platform.h>
#include <arch/irqstate.h>
#include <os/volatile.h>
#include <arm64/memory.h>
#include <arm64/psci.h>
#include "power.h"

// The registers of the power management block that a reset uses, and the
// values written to them. Source: the Linux driver
// drivers/watchdog/bcm2835_wdt.c, its defines and __bcm2835_restart.
// PM_RSTC is the reset control, PM_WDOG the watchdog counter. A write only
// takes effect when its top byte holds PM_PASSWORD.
#define __PM_RSTC                  0x1cU
#define __PM_RSTS                  0x20U
#define __PM_WDOG                  0x24U
#define __PM_LENGTH                0x28U
#define __PM_PASSWORD              0x5a000000U
#define __PM_RSTC_WRCFG_CLR        0xffffffcfU
#define __PM_RSTC_WRCFG_FULL_RESET 0x00000020U

// The boot partition the firmware reads from PM_RSTS after a reset. Its six
// bits are spread over bits 0, 2, 4, 6, 8 and 10, so partition 63 is 0x555.
// The firmware takes partition 63 as a halt. Source: the Linux driver
// drivers/watchdog/bcm2835_wdt.c, PM_RSTS_RASPBERRYPI_HALT and
// bcm2835_power_off. Linux sets the bits on top of the value it reads, so the
// other bits of PM_RSTS stay, and so does this hook.
#define __PM_RSTS_RASPBERRYPI_HALT 0x555U

// Watchdog ticks until the reset. Linux uses 10, about 150 us.
#define __PM_WDOG_RESET_TICKS      10U

// How many reads of PM_RSTC the reset waits for the watchdog. Reads are
// counted, not timer ticks, as interrupts are disabled. A read of a device
// register takes far longer than the 150 us of the watchdog in total.
#define __PM_RESET_WAIT_READS      1000000U

// The device tree compatibles of the power management block, from the Linux
// driver drivers/mfd/bcm2835-pm.c. The BCM2712 of the Raspberry Pi 5 has
// "brcm,bcm2712-pm", which is left out: that board resets through PSCI.
static const char* const g_pmCompatibles[] = {
    "brcm,bcm2835-pm-wdt",
    "brcm,bcm2835-pm",
    "brcm,bcm2711-pm"
};

// What the power management block can be used for.
enum __PmUse {
    // A reset only. The tree does not mark the block as the system's power
    // controller, so a power-off is not supported.
    __PmResetOnly = 0,
    // A reset, and a power-off through the halt of the boot firmware.
    __PmResetAndHalt
};

// The mapped registers of the power management block, or zero when the tree
// has none or they could not be mapped, and what it can be used for.
static uintptr_t    g_pmRegisters;
static enum __PmUse g_pmUse = __PmResetOnly;

static const DeviceTreeNode_t*
__FindPowerManagement(
    _In_ const DeviceTree_t* tree)
{
    const DeviceTreeNode_t* node;

    for (node = tree->Nodes; node; node = node->NextNode) {
        if (!DeviceTreeIsEnabled(node)) {
            continue;
        }
        for (size_t i = 0; i < sizeof(g_pmCompatibles) / sizeof(g_pmCompatibles[0]); i++) {
            if (DeviceTreeIsCompatible(node, g_pmCompatibles[i])) {
                return node;
            }
        }
    }
    return NULL;
}

oserr_t
RpiPowerInitialize(
    _In_ const DeviceTree_t* tree)
{
    const DeviceTreeNode_t* node;
    uintptr_t               registers;
    uint64_t                address;
    uint64_t                length;
    bool                    powerController = false;
    oserr_t                 oserr;

    node = __FindPowerManagement(tree);
    if (node == NULL) {
        WARNING("RpiPowerInitialize: the device tree has no power management block, "
                "a reset needs PSCI");
        return OS_ENOENT;
    }

    // The first reg entry is the PM block. Its bus address (0x7e100000 on the
    // BCM2711) is translated through the ranges of /soc to the CPU address.
    oserr = DeviceTreeReadRegister(node, 0, &address, &length);
    if (oserr != OS_EOK) {
        WARNING("RpiPowerInitialize: the power management block has no usable register range: %u", oserr);
        return oserr;
    }
    if (length < __PM_LENGTH) {
        WARNING("RpiPowerInitialize: the power management block is 0x%llx bytes, too short for PM_WDOG",
                (unsigned long long)length);
        return OS_EINVALPARAMS;
    }

    // Linux only turns the machine off through this block when its node
    // says it controls the system's power. A malformed property counts as
    // absent, so the block is still used for a reset.
    oserr = DeviceTreeReadBoolean(node, "system-power-controller", &powerController);
    if (oserr != OS_EOK) {
        WARNING("RpiPowerInitialize: the system-power-controller property of the power management block "
                "is malformed (%u), the block is only used for a reset", oserr);
        powerController = false;
    }

    registers = Arm64MapDevice(address, __PM_LENGTH);
    if (registers == 0) {
        WARNING("RpiPowerInitialize: the power management block at 0x%llx could not be mapped",
                (unsigned long long)address);
        return OS_EOOM;
    }

    g_pmRegisters = registers;
    g_pmUse = powerController ? __PmResetAndHalt : __PmResetOnly;
    DEBUG("RpiPowerInitialize: power management block at 0x%llx, used for a reset%s", (unsigned long long)address,
          g_pmUse == __PmResetAndHalt ? " and a power-off" : "");
    return OS_EOK;
}

static void
__PmWrite(
    _In_ uint32_t offset,
    _In_ uint32_t value)
{
    WriteVolatileMemory((volatile void*)(g_pmRegisters + offset), &value, sizeof(value));
}

static uint32_t
__PmRead(
    _In_ uint32_t offset)
{
    uint32_t value;

    ReadVolatileMemory((const volatile void*)(g_pmRegisters + offset), &value, sizeof(value));
    return value;
}

// The full reset of __bcm2835_restart in the Linux driver: start the
// watchdog with a short count, then set the reset configuration to a full
// reset when it runs out. Returns only when the reset did not happen.
static oserr_t
__WatchdogReset(void)
{
    uint32_t control;

    ArchIrqStateDisable();
    __PmWrite(__PM_WDOG, __PM_PASSWORD | __PM_WDOG_RESET_TICKS);
    control = __PmRead(__PM_RSTC);
    control &= __PM_RSTC_WRCFG_CLR;
    control |= __PM_PASSWORD | __PM_RSTC_WRCFG_FULL_RESET;
    __PmWrite(__PM_RSTC, control);

    for (uint32_t i = 0; i < __PM_RESET_WAIT_READS; i++) {
        (void)__PmRead(__PM_RSTC);
    }
    ERROR("ArchPlatformPower: the watchdog did not reset the machine");
    return OS_ETIMEOUT;
}

// The power-off of bcm2835_power_off in the Linux driver: boot partition 63
// in PM_RSTS, then the same full reset as a reboot. Returns only when the
// reset did not happen.
static oserr_t
__WatchdogHalt(void)
{
    uint32_t status;

    ArchIrqStateDisable();
    status = __PmRead(__PM_RSTS);
    status |= __PM_PASSWORD | __PM_RSTS_RASPBERRYPI_HALT;
    __PmWrite(__PM_RSTS, status);
    DEBUG("ArchPlatformPower: PM_RSTS is 0x%x, the firmware halts after the watchdog reset "
          "and the board stays off until its power is cycled", status);
    return __WatchdogReset();
}

oserr_t
ArchPlatformPower(
    _In_ enum OSSystemPowerKind kind)
{
    oserr_t oserr;

    if (kind != OSSYSTEMPOWER_OFF && kind != OSSYSTEMPOWER_REBOOT) {
        return OS_EINVALPARAMS;
    }

    if (Arm64PsciAvailable()) {
        oserr = Arm64PsciSystemPower(kind);
        if (kind == OSSYSTEMPOWER_OFF || g_pmRegisters == 0) {
            return oserr;
        }
        WARNING("ArchPlatformPower: the PSCI reset returned (%u), trying the watchdog", oserr);
        return __WatchdogReset();
    }

    if (kind == OSSYSTEMPOWER_OFF) {
        if (g_pmRegisters != 0 && g_pmUse == __PmResetAndHalt) {
            return __WatchdogHalt();
        }
        ERROR("ArchPlatformPower: the Raspberry Pi cannot turn itself off without PSCI, "
              "the cores halt and the power can be cut now");
        return OS_ENOTSUPPORTED;
    }

    if (g_pmRegisters == 0) {
        ERROR("ArchPlatformPower: no power management block and no PSCI, the reset is not supported");
        return OS_ENOTSUPPORTED;
    }
    return __WatchdogReset();
}

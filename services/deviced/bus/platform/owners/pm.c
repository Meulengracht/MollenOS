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
 * Owners of the V3D power domain and reset on the power management (pm)
 * nodes of the BCM2711 (Raspberry Pi 4) and BCM2712 (Raspberry Pi 5).
 *
 * The V3D node names "power-domains = <&pm 1>" (GRAFX_V3D) and
 * "resets = <&pm 0>" (V3D). Every enabled pm node gets an owner when the
 * platform bus starts. The owner handles only those two selectors. Every
 * other domain and reset of the node has no owner, so a device that names
 * one keeps waiting. deviced is the only process that touches the pm block:
 * lifecycle/managed-nodes.c keeps the node away from drivers.
 *
 * The hardware:
 * - One bit switches the GPU: bit 6 (V3DRSTN) of the GRAFX register of the
 *   pm block. Set lets the GPU out of reset, clear holds it in reset. The
 *   register is at 0x10c on the BCM2711 and at 0x304 on the BCM2712.
 * - Every write to the pm block and to a bridge block must carry the
 *   password 0x5a000000 in its top byte. The hardware ignores a write
 *   without it. The value written is (value & 0x00ffffff) | 0x5a000000.
 * - On the BCM2711 the GPU reaches the rest of the chip through a bus bridge
 *   in the "rpivid_asb" range. The bridge has a master side (control
 *   register at 0x0c) and a slave side (0x08). In a control register, bit 0
 *   asks the side to stop and bit 1 reports that it has stopped. The
 *   register at 0x20 reads 0x62726467 ("brdg") when the bridge is there.
 *   The tree gives this range 0x20 bytes, so the identity register sits
 *   just after its end, in the same 4 KiB page. The owner maps 0x24 bytes.
 * - The BCM2712 has no such bridge.
 *
 * Power on, done by the acquire of reset 0:
 * 1. Set bit 6 of the GRAFX register.
 * 2. BCM2711: clear the stop request of the master side, then wait until it
 *    reports that it runs (bit 1 reads 0).
 * 3. BCM2711: the same for the slave side.
 * Power off, done by the release of reset 0, is the reverse: stop the slave
 * side and wait until bit 1 reads 1, the same for the master side, then
 * clear bit 6.
 *
 * Linux waits at most 1 microsecond for a bridge to answer. The owner reads
 * the control register up to __BRIDGE_ACKNOWLEDGE_READS times without
 * sleeping. Each read crosses the bus, so this waits far longer than Linux
 * would and still never blocks deviced for long.
 *
 * Order that this owner relies on:
 * The GPU's clock (firmware clock 5) must run while bit 6 changes and while
 * the bridge stops or starts. deviced gives that order without any help from
 * this file. firmware/bindings/dependencies.c (__PlatformRecordDependencies)
 * records the dependencies of a node by kind: power domains, supplies,
 * clocks, resets. dependency/consumer/prepare.c acquires the plan in that
 * order and releases it in reverse order. So the clock is switched on before
 * the reset is acquired, and switched off only after the reset is released.
 * The power domain is acquired before the clock, which is why it does no
 * work. testing/pm_owner_test.py checks the plan order of the V3D node.
 *
 * Power domain 1 is accepted and does nothing. The only switch this domain
 * has is the reset bit, which the reset handles. On the BCM2711 the parent
 * GRAFX domain needs no work either: when "rpivid_asb" exists, the firmware
 * has already powered it. Any number of devices may hold the domain.
 *
 * Reset 0 is held by one device at a time. A reset of the GPU is the domain
 * switched off and on, which would cut off any other holder, so a second
 * device that asks for it gets OS_EBUSY. A driver resets the GPU with
 * DeviceStop followed by DevicePrepare.
 *
 * Failures:
 * - A bridge whose identity register reads anything else than 0x62726467
 *   fails the acquire with OS_EDEVFAULT before anything is written. QEMU's
 *   raspi4b machine reads zero there.
 * - A bridge side that does not answer in time fails the step with
 *   OS_ETIMEOUT. The owner then undoes, in reverse order, every step it has
 *   done, the failed step included, because its write may have reached the
 *   hardware. A failed power on ends with the GPU powered off, and a failed
 *   power off ends with the GPU powered on and the token still valid, so
 *   deviced can try the release again.
 * - When a step of that undo fails as well, the owner logs it, still runs
 *   the remaining undo steps, and marks the GPU as faulted. The owner then
 *   no longer knows the state of the bridge, and an access through a bridge
 *   that is half stopped can hang the bus. A faulted GPU is never powered on
 *   again. Every later acquire of the reset fails with OS_EDEVFAULT. Only a
 *   power off that completes in full clears the fault.
 *
 * Every callback runs with the dependency lock held, and the lock of the
 * consumer's bus as well.
 */

//#define __TRACE

#include <ddk/utils.h>
#include <stdlib.h>

#include <core/io.h>
#include <dependency/owners.h>
#include <firmware/tree/resources.h>

#include <bus/platform/records.h>
#include <bus/platform/owners/pm.h>

// The password every write to the pm block and to a bridge block carries in
// its top byte. A write without it is ignored. Only the low 24 bits of a
// value reach the register.
#define __PM_PASSWORD      0x5a000000U
#define __PM_PASSWORD_MASK 0x00ffffffU

// Offset of the GRAFX register in the pm block of each chip.
#define __PM_GRAFX_BCM2711 0x10cU
#define __PM_GRAFX_BCM2712 0x304U

// Bit 6 (V3DRSTN) of the GRAFX register. Set lets the GPU out of reset.
#define __PM_GRAFX_V3D_RUN (1U << 6)

// Registers of the bus bridge of the GPU, inside the "rpivid_asb" range.
#define __BRIDGE_SLAVE_CONTROL  0x08U
#define __BRIDGE_MASTER_CONTROL 0x0cU
#define __BRIDGE_IDENTITY       0x20U

// Value of the identity register: "brdg" in ASCII.
#define __BRIDGE_IDENTITY_VALUE 0x62726467U

// Bits of a bridge control register. Bit 0 asks the side to stop, bit 1
// reports that it has stopped.
#define __BRIDGE_STOP_REQUEST     (1U << 0)
#define __BRIDGE_STOP_ACKNOWLEDGE (1U << 1)

// The bridge range must reach the master control register. The owner maps
// it up to the end of the identity register.
#define __BRIDGE_MINIMUM_LENGTH (__BRIDGE_MASTER_CONTROL + 4U)
#define __BRIDGE_MAP_LENGTH     (__BRIDGE_IDENTITY + 4U)

// How many times a bridge control register is read before a missing answer
// fails the step. See the file description.
#define __BRIDGE_ACKNOWLEDGE_READS 1000U

// The selectors this owner handles: the cell after the pm node's handle in
// "power-domains" and in "resets".
#define __PM_DOMAIN_GRAFX_V3D 1U
#define __PM_RESET_V3D        0U

/**
 * @brief The chip of a pm node, from its compatible string.
 */
enum PlatformPmChip {
    // "brcm,bcm2711-pm": GRAFX at 0x10c and a bus bridge in "rpivid_asb".
    PlatformPmBcm2711,
    // "brcm,bcm2712-pm": GRAFX at 0x304 and no bridge.
    PlatformPmBcm2712
};

/**
 * @brief How far the owner has set up one register range.
 */
enum PlatformPmRegisters {
    // Nothing is registered with the kernel. A zeroed record starts here.
    PlatformPmRegistersAbsent = 0,
    // The range is registered but not mapped. A failed map leaves it here.
    PlatformPmRegistersRegistered,
    // The range is registered and mapped into deviced.
    PlatformPmRegistersMapped
};

/**
 * @brief One register range of a pm node. Base is the CPU physical address
 * from the tree. MapLength is the number of bytes the owner maps, at least
 * the length the tree gives. Io and State follow enum PlatformPmRegisters.
 */
struct PlatformPmRange {
    uint64_t                 Base;
    uint64_t                 MapLength;
    DeviceIo_t               Io;
    enum PlatformPmRegisters State;
};

/**
 * @brief What the owner knows about the GPU.
 */
enum PlatformPmGpu {
    // The owner has not powered the GPU on, or has powered it off. The
    // firmware may have left it on before deviced started. A zeroed record
    // starts here.
    PlatformPmGpuOff = 0,
    // The reset bit is set and both bridge sides run.
    PlatformPmGpuOn,
    // An undo step failed. See the file description.
    PlatformPmGpuFaulted
};

/**
 * @brief Whether a device holds reset 0.
 */
enum PlatformPmReset {
    PlatformPmResetFree = 0,
    PlatformPmResetHeld
};

/**
 * @brief Which selector a token stands for.
 */
enum PlatformPmSelector {
    PlatformPmSelectorDomain,
    PlatformPmSelectorReset
};

/**
 * @brief The token handed out for one selector. Each owner has one per
 * selector, so Release can tell them apart.
 */
struct PlatformPmToken {
    enum PlatformPmSelector Selector;
};

/**
 * @brief Owner state of one pm node. Pm is the "pm" range. Bridge is the
 * "rpivid_asb" range on the BCM2711 and unused on the BCM2712. Reset says
 * whether a device holds reset 0, and Gpu what the owner knows about the
 * GPU. DomainToken goes to every holder of power domain 1, ResetToken to the
 * one holder of reset 0.
 */
struct PlatformPowerManager {
    struct PlatformPowerManager* Next;
    uint32_t                     Node;
    const char*                  Name;
    enum PlatformPmChip          Chip;
    uint32_t                     GrafxOffset;
    struct PlatformPmRange       Pm;
    struct PlatformPmRange       Bridge;
    enum PlatformPmReset         Reset;
    enum PlatformPmGpu           Gpu;
    struct PlatformPmToken       DomainToken;
    struct PlatformPmToken       ResetToken;
};

/**
 * @brief The steps of a power on, in the order a power on runs them. A power
 * off runs them from last to first. The BCM2712 skips the bridge steps.
 */
enum __PmStep {
    __PmStepResetBit = 0,
    __PmStepMaster,
    __PmStepSlave,
    __PmStepCount
};

static const char* const g_pmStepNames[__PmStepCount] = {
    "reset bit",
    "bridge master side",
    "bridge slave side"
};

/**
 * @brief The direction of a step: towards a running GPU, or towards a GPU
 * held in reset.
 */
enum __PmDirection {
    __PmDirectionOff,
    __PmDirectionOn
};

static uint32_t
__PmRead(
    _In_ struct PlatformPmRange* range,
    _In_ uint32_t                offset)
{
    return (uint32_t)DeviceIoRead(&range->Io, offset, sizeof(uint32_t));
}

// Writes value with the password in its top byte.
static oserr_t
__PmWrite(
    _In_ struct PlatformPowerManager* manager,
    _In_ struct PlatformPmRange*      range,
    _In_ uint32_t                     offset,
    _In_ uint32_t                     value)
{
    oserr_t status;

    status = DeviceIoWrite(
        &range->Io,
        offset,
        (value & __PM_PASSWORD_MASK) | __PM_PASSWORD,
        sizeof(uint32_t)
    );
    if (status != OS_EOK) {
        ERROR("__PmWrite: %s register 0x%x could not be written (%u)", manager->Name, offset, status);
        return status;
    }
    return OS_EOK;
}

// Sets (on) or clears (off) bit 6 of the GRAFX register. The other bits
// are written back as they were read.
static oserr_t
__PmResetBit(
    _In_ struct PlatformPowerManager* manager,
    _In_ enum __PmDirection           direction)
{
    uint32_t value;

    value = __PmRead(&manager->Pm, manager->GrafxOffset);
    if (direction == __PmDirectionOn) {
        value |= __PM_GRAFX_V3D_RUN;
    } else {
        value &= ~__PM_GRAFX_V3D_RUN;
    }
    return __PmWrite(manager, &manager->Pm, manager->GrafxOffset, value);
}

// Starts (on) or stops (off) one side of the bus bridge, then waits until
// the side reports the new state: bit 1 reads 0 for a running side and 1 for
// a stopped side.
static oserr_t
__PmBridgeSide(
    _In_ struct PlatformPowerManager* manager,
    _In_ uint32_t                     control,
    _In_ enum __PmDirection           direction)
{
    uint32_t value;
    oserr_t  status;

    value = __PmRead(&manager->Bridge, control);
    if (direction == __PmDirectionOn) {
        value &= ~__BRIDGE_STOP_REQUEST;
    } else {
        value |= __BRIDGE_STOP_REQUEST;
    }

    status = __PmWrite(manager, &manager->Bridge, control, value);
    if (status != OS_EOK) {
        return status;
    }

    for (uint32_t i = 0; i < __BRIDGE_ACKNOWLEDGE_READS; i++) {
        value = __PmRead(&manager->Bridge, control);
        if (direction == __PmDirectionOn && !(value & __BRIDGE_STOP_ACKNOWLEDGE)) {
            return OS_EOK;
        }
        if (direction == __PmDirectionOff && (value & __BRIDGE_STOP_ACKNOWLEDGE)) {
            return OS_EOK;
        }
    }
    return OS_ETIMEOUT;
}

// Runs one step in one direction. Logs a failure with the step's name.
static oserr_t
__PmStep(
    _In_ struct PlatformPowerManager* manager,
    _In_ enum __PmStep                step,
    _In_ enum __PmDirection           direction)
{
    oserr_t status;

    switch (step) {
        case __PmStepResetBit:
            status = __PmResetBit(manager, direction);
            break;
        case __PmStepMaster:
            if (manager->Chip != PlatformPmBcm2711) {
                return OS_EOK;
            }
            status = __PmBridgeSide(manager, __BRIDGE_MASTER_CONTROL, direction);
            break;
        case __PmStepSlave:
            if (manager->Chip != PlatformPmBcm2711) {
                return OS_EOK;
            }
            status = __PmBridgeSide(manager, __BRIDGE_SLAVE_CONTROL, direction);
            break;
        default:
            status = OS_EINVALPARAMS;
            break;
    }

    if (status != OS_EOK) {
        ERROR("__PmStep: %s V3D %s could not be switched %s (%u)",
              manager->Name, g_pmStepNames[step],
              direction == __PmDirectionOn ? "on" : "off", status);
        return status;
    }
    return OS_EOK;
}

// Undoes a power on that failed at step failed: steps failed down to the
// first, switched off. Every undo step runs even if an earlier one failed.
static void
__PmUndoPowerOn(
    _In_ struct PlatformPowerManager* manager,
    _In_ int                          failed)
{
    int faulted = 0;

    for (int step = failed; step >= 0; step--) {
        if (__PmStep(manager, (enum __PmStep)step, __PmDirectionOff) != OS_EOK) {
            faulted = 1;
        }
    }

    if (faulted) {
        ERROR("__PmUndoPowerOn: %s V3D could not be powered off again, it will not be powered on until a power off completes (%u)",
              manager->Name, OS_EDEVFAULT);
        manager->Gpu = PlatformPmGpuFaulted;
        return;
    }
    manager->Gpu = PlatformPmGpuOff;
}

// Undoes a power off that failed at step failed: steps failed up to the
// last, switched on again. Every undo step runs even if an earlier one failed.
static void
__PmUndoPowerOff(
    _In_ struct PlatformPowerManager* manager,
    _In_ int                          failed)
{
    int faulted = 0;

    for (int step = failed; step < __PmStepCount; step++) {
        if (__PmStep(manager, (enum __PmStep)step, __PmDirectionOn) != OS_EOK) {
            faulted = 1;
        }
    }

    if (faulted) {
        ERROR("__PmUndoPowerOff: %s V3D could not be powered on again, it will not be powered on until a power off completes (%u)",
              manager->Name, OS_EDEVFAULT);
        manager->Gpu = PlatformPmGpuFaulted;
        return;
    }
    manager->Gpu = PlatformPmGpuOn;
}

// Steps of a power on: reset bit, master side, slave side. The GPU's clock
// already runs, see the file description.
static oserr_t
__PmPowerOn(
    _In_ struct PlatformPowerManager* manager)
{
    oserr_t status;

    for (int step = 0; step < __PmStepCount; step++) {
        status = __PmStep(manager, (enum __PmStep)step, __PmDirectionOn);
        if (status != OS_EOK) {
            __PmUndoPowerOn(manager, step);
            return status;
        }
    }
    manager->Gpu = PlatformPmGpuOn;
    return OS_EOK;
}

// Steps of a power off: slave side, master side, reset bit. Each bridge side
// stops before the GPU goes into reset.
static oserr_t
__PmPowerOff(
    _In_ struct PlatformPowerManager* manager)
{
    oserr_t status;

    for (int step = __PmStepCount - 1; step >= 0; step--) {
        status = __PmStep(manager, (enum __PmStep)step, __PmDirectionOff);
        if (status != OS_EOK) {
            __PmUndoPowerOff(manager, step);
            return status;
        }
    }
    manager->Gpu = PlatformPmGpuOff;
    return OS_EOK;
}

static oserr_t
__PmRangeMap(
    _In_ struct PlatformPowerManager* manager,
    _In_ struct PlatformPmRange*      range,
    _In_ const char*                  name)
{
    oserr_t status;

    if (range->State == PlatformPmRegistersMapped) {
        return OS_EOK;
    }

    if (range->State == PlatformPmRegistersAbsent) {
        status = DmIoCreateMemory(&range->Io, range->Base, range->MapLength);
        if (status != OS_EOK) {
            ERROR("__PmRangeMap: %s range %s at 0x%llx could not be registered (%u)",
                  manager->Name, name, (unsigned long long)range->Base, status);
            return status;
        }
        range->State = PlatformPmRegistersRegistered;
    }

    // A registration that could not be mapped is kept, and the next acquire
    // maps it again. PlatformPowerManagersRemove destroys it.
    status = DeviceIoAcquire(&range->Io);
    if (status != OS_EOK) {
        ERROR("__PmRangeMap: %s range %s at 0x%llx could not be mapped (%u)",
              manager->Name, name, (unsigned long long)range->Base, status);
        return status;
    }
    range->State = PlatformPmRegistersMapped;
    return OS_EOK;
}

static oserr_t
__PmRangeUnmap(
    _In_ struct PlatformPowerManager* manager,
    _In_ struct PlatformPmRange*      range,
    _In_ const char*                  name)
{
    int     mapped;
    oserr_t status;

    if (range->State == PlatformPmRegistersAbsent) {
        return OS_EOK;
    }

    // DmIoRelease clears mapped once the mapping is gone, even when the
    // registration cannot be destroyed afterwards.
    mapped = range->State == PlatformPmRegistersMapped;
    status = DmIoRelease(&range->Io, &mapped);
    if (status != OS_EOK) {
        if (!mapped) {
            range->State = PlatformPmRegistersRegistered;
        }
        ERROR("__PmRangeUnmap: %s range %s could not be released (%u)", manager->Name, name, status);
        return status;
    }
    range->State = PlatformPmRegistersAbsent;
    return OS_EOK;
}

// Maps the ranges the chip needs. A range mapped here stays mapped until the
// owner is removed. On the BCM2711 the bridge must answer with its identity
// before anything is written.
static oserr_t
__PmPrepareRegisters(
    _In_ struct PlatformPowerManager* manager)
{
    uint32_t identity;
    oserr_t  status;

    status = __PmRangeMap(manager, &manager->Pm, "pm");
    if (status != OS_EOK) {
        return status;
    }

    if (manager->Chip != PlatformPmBcm2711) {
        return OS_EOK;
    }

    status = __PmRangeMap(manager, &manager->Bridge, "rpivid_asb");
    if (status != OS_EOK) {
        return status;
    }

    identity = __PmRead(&manager->Bridge, __BRIDGE_IDENTITY);
    if (identity != __BRIDGE_IDENTITY_VALUE) {
        ERROR("__PmPrepareRegisters: %s V3D bus bridge reads identity 0x%x, expected 0x%x, the GPU stays off (%u)",
              manager->Name, identity, __BRIDGE_IDENTITY_VALUE, OS_EDEVFAULT);
        return OS_EDEVFAULT;
    }
    return OS_EOK;
}

static int
__PmAccepts(
    _In_ void*                               context,
    _In_ const struct FdtPlatformDependency* dependency)
{
    (void)context;

    if (dependency->ArgumentCount != 1) {
        return 0;
    }
    if (dependency->Kind == FdtPlatformPower) {
        return dependency->Arguments[0] == __PM_DOMAIN_GRAFX_V3D;
    }
    if (dependency->Kind == FdtPlatformReset) {
        return dependency->Arguments[0] == __PM_RESET_V3D;
    }
    return 0;
}

// Acquire of reset 0: the GPU is powered on for its one holder.
static oserr_t
__PmAcquireReset(
    _In_  struct PlatformPowerManager* manager,
    _Out_ void**                       token)
{
    oserr_t status;

    if (manager->Reset == PlatformPmResetHeld) {
        ERROR("__PmAcquireReset: %s V3D reset is held by another device (%u)", manager->Name, OS_EBUSY);
        return OS_EBUSY;
    }

    if (manager->Gpu == PlatformPmGpuFaulted) {
        ERROR("__PmAcquireReset: %s V3D faulted earlier and stays off (%u)", manager->Name, OS_EDEVFAULT);
        return OS_EDEVFAULT;
    }

    status = __PmPrepareRegisters(manager);
    if (status != OS_EOK) {
        return status;
    }

    // Logs and undoes its own failure.
    status = __PmPowerOn(manager);
    if (status != OS_EOK) {
        return status;
    }

    TRACE("__PmAcquireReset: %s V3D is out of reset", manager->Name);
    manager->Reset = PlatformPmResetHeld;
    *token = &manager->ResetToken;
    return OS_EOK;
}

static oserr_t
__PmAcquire(
    _In_  void*                               context,
    _In_  const struct FdtPlatformDependency* dependency,
    _Out_ void**                              token)
{
    struct PlatformPowerManager* manager = context;

    // The registry asks Accepts before Acquire. Check again, so a selector
    // this owner does not handle is never reported as set up.
    if (!__PmAccepts(context, dependency)) {
        ERROR("__PmAcquire: %s has no driver for this selector (%u)", manager->Name, OS_ENOTSUPPORTED);
        return OS_ENOTSUPPORTED;
    }

    if (dependency->Kind == FdtPlatformReset) {
        return __PmAcquireReset(manager, token);
    }

    // Power domain 1 changes nothing, see the file description.
    *token = &manager->DomainToken;
    return OS_EOK;
}

static oserr_t
__PmRelease(
    _In_ void* context,
    _In_ void* token)
{
    struct PlatformPowerManager* manager = context;
    struct PlatformPmToken*      handed = token;
    oserr_t                      status;

    if (handed != &manager->DomainToken && handed != &manager->ResetToken) {
        ERROR("__PmRelease: %s got a token it did not hand out (%u)", manager->Name, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    // Power domain 1 changed nothing when it was acquired.
    if (handed->Selector == PlatformPmSelectorDomain) {
        return OS_EOK;
    }

    if (manager->Reset != PlatformPmResetHeld) {
        ERROR("__PmRelease: %s V3D reset token released while nobody holds it (%u)",
              manager->Name, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    // Logs and undoes its own failure. The token stays valid then, and the
    // GPU stays powered on unless the undo failed too.
    status = __PmPowerOff(manager);
    if (status != OS_EOK) {
        return status;
    }

    TRACE("__PmRelease: %s V3D is held in reset", manager->Name);
    manager->Reset = PlatformPmResetFree;
    return OS_EOK;
}

static const struct DmDependencyOperations g_pmOperations = {
    .Acquire = __PmAcquire,
    .Release = __PmRelease,
    .Accepts = __PmAccepts
};

// Finds the register range called name in "reg-names" and translates it to
// a CPU address. The range must be at least minimum bytes long. The owner
// maps at least mapLength bytes of it.
static oserr_t
__PmDecodeRange(
    _In_  const struct FdtResources* nodes,
    _In_  int                        depth,
    _In_  const char*                name,
    _In_  uint64_t                   minimum,
    _In_  uint64_t                   mapLength,
    _Out_ struct PlatformPmRange*    range)
{
    const struct FdtResources* node = &nodes[depth];
    const uint8_t*             names;
    uint32_t                   namesLength;
    uint32_t                   index;
    uint32_t                   count;
    uint64_t                   base;
    uint64_t                   length;
    oserr_t                    status;

    names = FdtProperty(&node->View, "reg-names", &namesLength);
    status = FdtNameIndex(names, namesLength, name, &index, &count);
    if (status != OS_EOK) {
        WARNING("__PmDecodeRange: %s has no register range named %s (%u)", node->Name, name, status);
        return status;
    }

    status = FdtRawRegister(node, index, &base, &length);
    if (status != OS_EOK) {
        WARNING("__PmDecodeRange: %s range %s could not be decoded (%u)", node->Name, name, status);
        return status;
    }

    if (length < minimum) {
        WARNING("__PmDecodeRange: %s range %s is 0x%llx bytes, at least 0x%llx are needed (%u)",
                node->Name, name, (unsigned long long)length, (unsigned long long)minimum,
                OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    if (length < mapLength) {
        length = mapLength;
    }

    if (!FdtTranslateAddress(nodes, depth - 1, length, &base, 0)) {
        WARNING("__PmDecodeRange: %s range %s could not be translated (%u)", node->Name, name, OS_ENOTSUPPORTED);
        return OS_ENOTSUPPORTED;
    }

    range->Base = base;
    range->MapLength = length;
    return OS_EOK;
}

// Fills manager from a pm node. Returns OS_ENOENT for a node that is not a
// pm node, or the error of a range that does not decode.
static oserr_t
__PmDescribe(
    _In_  const struct FdtResources*   nodes,
    _In_  int                          depth,
    _Out_ struct PlatformPowerManager* manager)
{
    const struct FdtResources* node = &nodes[depth];
    oserr_t                    status;

    if (FdtCompatible(&node->View, "brcm,bcm2711-pm")) {
        manager->Chip = PlatformPmBcm2711;
        manager->GrafxOffset = __PM_GRAFX_BCM2711;
    } else if (FdtCompatible(&node->View, "brcm,bcm2712-pm")) {
        manager->Chip = PlatformPmBcm2712;
        manager->GrafxOffset = __PM_GRAFX_BCM2712;
    } else {
        return OS_ENOENT;
    }

    status = __PmDecodeRange(nodes, depth, "pm", manager->GrafxOffset + 4U, 0, &manager->Pm);
    if (status != OS_EOK) {
        return status;
    }

    // Without "rpivid_asb" the GPU's bridge sits elsewhere and the parent
    // domain needs work of its own. Vali supports only the trees that have it.
    if (manager->Chip == PlatformPmBcm2711) {
        status = __PmDecodeRange(
            nodes,
            depth,
            "rpivid_asb",
            __BRIDGE_MINIMUM_LENGTH,
            __BRIDGE_MAP_LENGTH,
            &manager->Bridge
        );
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

/**
 * @brief State of the registration walk. Status holds the first error that
 * must stop bus creation, which is only an allocation failure.
 */
struct __PmWalk {
    struct PlatformBus* Bus;
    oserr_t             Status;
};

static void
__PmVisit(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ void*                      context)
{
    struct __PmWalk*             walk = context;
    const struct FdtResources*   node = &nodes[depth];
    struct PlatformPowerManager  description = { 0 };
    struct PlatformPowerManager* manager;
    oserr_t                      status;

    if (walk->Status != OS_EOK || depth == 0 || node->Disabled || node->ParentDisabled ||
        node->Malformed || node->ParentMalformed) {
        return;
    }

    status = __PmDescribe(nodes, depth, &description);
    if (status == OS_ENOENT) {
        return;
    }

    // A pm node that does not decode gets no owner. The V3D keeps waiting,
    // which is safer than writing to registers the tree does not describe.
    if (status != OS_EOK) {
        WARNING("Platform: power manager %s is not supported and gets no owner (%u)", node->Name, status);
        return;
    }

    manager = calloc(1, sizeof(struct PlatformPowerManager));
    if (manager == NULL) {
        ERROR("__PmVisit: power manager %s could not be allocated (%u)", node->Name, OS_EOOM);
        walk->Status = OS_EOOM;
        return;
    }

    *manager = description;
    manager->Node = node->NodeOffset;
    manager->Name = node->Name;
    manager->DomainToken.Selector = PlatformPmSelectorDomain;
    manager->ResetToken.Selector = PlatformPmSelectorReset;

    usched_mtx_lock(&walk->Bus->Lock);
    DmDependencyLock();
    status = DmDependencyRegister(node->NodeOffset, &g_pmOperations, manager);
    DmDependencyUnlock();
    if (status == OS_EOK) {
        manager->Next = walk->Bus->PowerManagers;
        walk->Bus->PowerManagers = manager;
    }
    usched_mtx_unlock(&walk->Bus->Lock);

    if (status != OS_EOK) {
        ERROR("__PmVisit: power manager %s could not be registered (%u)", node->Name, status);
        free(manager);
        if (status == OS_EOOM) {
            walk->Status = status;
        }
        return;
    }
    NOTICE("Platform: power manager %s handles the V3D power domain and reset (%s)",
           node->Name, manager->Chip == PlatformPmBcm2711 ? "BCM2711" : "BCM2712");
}

oserr_t
PlatformPowerManagersRegister(
    _In_ struct PlatformBus* bus)
{
    struct __PmWalk walk = { .Bus = bus, .Status = OS_EOK };
    oserr_t         status;

    status = FdtWalkResources(bus->Tree, __PmVisit, &walk);
    if (status != OS_EOK) {
        ERROR("PlatformPowerManagersRegister: tree walk failed (%u)", status);
        return status;
    }
    return walk.Status;
}

oserr_t
PlatformPowerManagersRemove(
    _In_ struct PlatformBus* bus)
{
    struct PlatformPowerManager* manager;
    oserr_t                      status;

    // Check every owner first, so a busy one leaves all of them in place.
    for (manager = bus->PowerManagers; manager != NULL; manager = manager->Next) {
        if (DmDependencyUsers(manager->Node) != 0) {
            TRACE("PlatformPowerManagersRemove: power manager %s still has users", manager->Name);
            return OS_EBUSY;
        }
    }

    // The registers go first. An owner whose registers stay mapped stays
    // registered, so the next call finds it again.
    while (bus->PowerManagers != NULL) {
        manager = bus->PowerManagers;
        status = __PmRangeUnmap(manager, &manager->Bridge, "rpivid_asb");
        if (status != OS_EOK) {
            return status;
        }

        status = __PmRangeUnmap(manager, &manager->Pm, "pm");
        if (status != OS_EOK) {
            return status;
        }

        status = DmDependencyUnregister(manager->Node);
        if (status != OS_EOK) {
            ERROR("PlatformPowerManagersRemove: power manager %s could not be unregistered (%u)",
                  manager->Name, status);
            return status;
        }
        bus->PowerManagers = manager->Next;
        free(manager);
    }
    return OS_EOK;
}

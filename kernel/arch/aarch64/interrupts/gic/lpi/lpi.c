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
 * GICv3 LPI tables and the set of free LPIs (see <arm64/lpi.h>)
 *
 * Both tables come from the device memory pool, as the SMMU tables do. The
 * CPU reaches pool memory through its physical address (Arm64RamKernelAddress),
 * as the pool always lies below the identity limit (device-pool.c).
 */

#include <arch/cache.h>
#include <arm64/layout.h>
#include <component/memory.h>
#include <debug.h>
#include <machine.h>
#include <spinlock.h>
#include <string.h>

#include <arch/aarch64/arch.h>
#include <arm64/gic-ids.h>
#include <arm64/lpi.h>
#include <arm64/memory.h>

// Interrupt IDs the tables cover: 2^14 IDs, of which IDs 8192 and up are LPIs.
#define LPI_ID_LIMIT (1U << ARM64_GIC_LPI_ID_BITS)

// Property table: one byte per LPI, so 8192 bytes for LPIs 8192 to 16383.
// Byte n belongs to LPI 8192 + n. The GIC needs the table 4 KiB aligned.
#define LPI_PROPERTY_TABLE_SIZE      (LPI_ID_LIMIT - INTERRUPT_LPI_BASE)
#define LPI_PROPERTY_TABLE_ALIGNMENT 0x1000U

// Pending table: one bit per interrupt ID, so 2048 bytes for 2^14 IDs. The
// first 1 KiB covers IDs below 8192, which are never LPIs, and the GIC may
// use it for its own data. The GIC needs the table 64 KiB aligned.
#define LPI_PENDING_TABLE_SIZE      (LPI_ID_LIMIT / 8)
#define LPI_PENDING_TABLE_ALIGNMENT 0x10000U

// Property byte fields. Bit 0 enables the LPI. Bit 1 is reserved and must be
// written as one. Bits 7:2 are the top six bits of an 8-bit priority, where a
// lower value means a higher priority.
#define LPI_PROPERTY_ENABLE   (1U << 0)
#define LPI_PROPERTY_RESERVED (1U << 1)

// Every LPI starts disabled, with the priority that every SPI gets (0xa0, see
// ARM64_GIC_DEFAULT_PRIORITIES). That priority has its low two bits clear,
// so it fits in bits 7:2 as it is.
#define LPI_DEFAULT_PRIORITY (ARM64_GIC_DEFAULT_PRIORITIES & ARM64_GIC_BYTE_MASK)
#define LPI_DEFAULT_PROPERTY (LPI_DEFAULT_PRIORITY | LPI_PROPERTY_RESERVED)

_Static_assert((LPI_DEFAULT_PRIORITY & 3U) == 0, "The LPI priority must fit in bits 7:2");
_Static_assert(INTERRUPT_LPI_BASE + INTERRUPT_LPI_SLOT_COUNT <= LPI_ID_LIMIT,
    "The LPIs that are handed out must be covered by the tables");

// The free set has one bit per LPI that can be handed out, set while the LPI
// is taken. Bit n of the set is LPI INTERRUPT_LPI_BASE + n.
#define LPI_SET_WORD_BITS 64U
#define LPI_SET_WORDS     (INTERRUPT_LPI_SLOT_COUNT / LPI_SET_WORD_BITS)

_Static_assert(INTERRUPT_LPI_SLOT_COUNT % LPI_SET_WORD_BITS == 0,
    "The LPI block must fill whole words of the free set");

// Where the tables are in their life.
enum __LpiTableState {
    // No tables exist. LPIs are off and every LPI call is refused.
    LpiTablesMissing = 0,
    // The tables exist, but the redistributor does not read them yet. They
    // can still be freed.
    LpiTablesReady,
    // The redistributor reads the tables. They are kept until shutdown, and
    // LPIs can be handed out.
    LpiTablesInUse
};

// g_lpiLock protects the free set and the property bytes. It is taken with
// interrupts disabled, as the interrupt core calls in with its own spinlocks
// held. The state and the table records only change on the boot CPU before
// LPIs are on, so readers after that need no lock for them.
static Spinlock_t                    g_lpiLock = OS_SPINLOCK_INIT;
static enum __LpiTableState          g_lpiState;
static struct SystemMemoryAllocation g_propertyMemory;
static struct SystemMemoryAllocation g_pendingMemory;
static uint8_t*                      g_propertyTable;
static uint64_t                      g_lpiTaken[LPI_SET_WORDS];

// Give both tables back to the device pool. A table that was never allocated
// has a zeroed record, which the pool accepts as nothing to do. A table that
// cannot be given back keeps its record, so its memory is never handed out
// to the GIC again. Returns the first failure.
static oserr_t
__ReleaseTables(void)
{
    oserr_t result = OS_EOK;
    oserr_t status;

    g_propertyTable = NULL;
    status = SystemMemoryReleaseAllocation(&g_pendingMemory);
    if (status != OS_EOK) {
        ERROR("__ReleaseTables: releasing the pending table at 0x%llx failed: %u",
            (uint64_t)g_pendingMemory.PhysicalBase, status);
        result = status;
    }

    status = SystemMemoryReleaseAllocation(&g_propertyMemory);
    if (status != OS_EOK) {
        ERROR("__ReleaseTables: releasing the property table at 0x%llx failed: %u",
            (uint64_t)g_propertyMemory.PhysicalBase, status);
        if (result == OS_EOK) {
            result = status;
        }
    }
    return result;
}

oserr_t
Arm64GicLpiCreateTables(
    _Out_ struct Arm64GicLpiTables* tablesOut)
{
    uint8_t* pendingTable;
    oserr_t  status;

    if (g_lpiState != LpiTablesMissing) {
        ERROR("Arm64GicLpiCreateTables: the LPI tables already exist (state %u)", g_lpiState);
        return OS_EBUSY;
    }

    status = SystemMemoryAllocateDevice(
        &GetMachine()->PhysicalMemory,
        LPI_PROPERTY_TABLE_SIZE,
        LPI_PROPERTY_TABLE_ALIGNMENT,
        0,
        &g_propertyMemory
    );
    if (status != OS_EOK) {
        ERROR("Arm64GicLpiCreateTables: allocating the property table (%u bytes) failed: %u",
            LPI_PROPERTY_TABLE_SIZE, status);
        return status;
    }

    status = SystemMemoryAllocateDevice(
        &GetMachine()->PhysicalMemory,
        LPI_PENDING_TABLE_SIZE,
        LPI_PENDING_TABLE_ALIGNMENT,
        0,
        &g_pendingMemory
    );
    if (status != OS_EOK) {
        ERROR("Arm64GicLpiCreateTables: allocating the pending table (%u bytes, %u aligned) failed: %u",
            LPI_PENDING_TABLE_SIZE, LPI_PENDING_TABLE_ALIGNMENT, status);

        // __ReleaseTables logs its own failure. The allocation error is the
        // one the caller needs.
        (void)__ReleaseTables();
        return status;
    }

    // Each property byte starts disabled with the default priority. The
    // pending table must be zero, as the redistributor is told so (PTZ)
    // and does not read it. The whole page is cleared, not only the part the
    // GIC uses.
    g_propertyTable = (uint8_t*)Arm64RamKernelAddress(g_propertyMemory.PhysicalBase);
    pendingTable = (uint8_t*)Arm64RamKernelAddress(g_pendingMemory.PhysicalBase);
    memset(g_propertyTable, LPI_DEFAULT_PROPERTY, LPI_PROPERTY_TABLE_SIZE);
    memset(pendingTable, 0, g_pendingMemory.Length);

    // When the CPU caches pool memory, write the property bytes back to RAM,
    // so the GIC reads them even if it does not see the CPU cache. The pending
    // table is also thrown out of the cache. Otherwise a cached line of zeros
    // could later be written back over pending bits that the GIC has set.
    if (g_propertyMemory.Cached) {
        ArchDataCacheClean(g_propertyMemory.PhysicalBase, LPI_PROPERTY_TABLE_SIZE);
        ArchDataCacheCleanInvalidate(g_pendingMemory.PhysicalBase, g_pendingMemory.Length);
    }

    memset(g_lpiTaken, 0, sizeof(g_lpiTaken));
    g_lpiState = LpiTablesReady;
    tablesOut->PropertyTable = g_propertyMemory.PhysicalBase;
    tablesOut->PendingTable  = g_pendingMemory.PhysicalBase;
    tablesOut->Cached        = g_propertyMemory.Cached;
    return OS_EOK;
}

oserr_t
Arm64GicLpiDestroyTables(void)
{
    if (g_lpiState != LpiTablesReady) {
        ERROR("Arm64GicLpiDestroyTables: the LPI tables cannot be freed (state %u)", g_lpiState);
        return OS_EBUSY;
    }

    g_lpiState = LpiTablesMissing;
    return __ReleaseTables();
}

oserr_t
Arm64GicLpiMarkTablesInUse(void)
{
    if (g_lpiState != LpiTablesReady) {
        ERROR("Arm64GicLpiMarkTablesInUse: the LPI tables are not ready (state %u)", g_lpiState);
        return OS_EINVALPARAMS;
    }

    g_lpiState = LpiTablesInUse;
    return OS_EOK;
}

bool
Arm64GicLpiTablesInUse(void)
{
    return g_lpiState == LpiTablesInUse;
}

// Check that lpi is in the block that can be handed out, and give its bit in
// the free set. Logs the caller's name when it is not.
static oserr_t
__FindLpiBit(
    _In_  const char*   function,
    _In_  unsigned int  lpi,
    _Out_ unsigned int* bitOut)
{
    if (lpi < INTERRUPT_LPI_BASE || lpi - INTERRUPT_LPI_BASE >= INTERRUPT_LPI_SLOT_COUNT) {
        ERROR("%s: ID %u is outside the LPI block %u-%u", function, lpi,
            INTERRUPT_LPI_BASE, INTERRUPT_LPI_BASE + INTERRUPT_LPI_SLOT_COUNT - 1);
        return OS_EINVALPARAMS;
    }
    *bitOut = lpi - INTERRUPT_LPI_BASE;
    return OS_EOK;
}

// Tell whether the LPI with bit in the free set is taken. Requires g_lpiLock.
static bool
__IsTaken(
    _In_ unsigned int bit)
{
    return (g_lpiTaken[bit / LPI_SET_WORD_BITS] & (1ULL << (bit % LPI_SET_WORD_BITS))) != 0;
}

oserr_t
Arm64GicLpiAllocate(
    _Out_ unsigned int* lpiOut)
{
    unsigned int word;
    unsigned int bit;

    if (g_lpiState != LpiTablesInUse) {
        return OS_ENOTSUPPORTED;
    }

    // The lowest word with a free bit holds the lowest free LPI. Within the
    // word, the lowest clear bit is the lowest set bit of its inverse.
    SpinlockAcquireIrq(&g_lpiLock);
    for (word = 0; word < LPI_SET_WORDS; word++) {
        if (g_lpiTaken[word] != UINT64_MAX) {
            break;
        }
    }
    if (word == LPI_SET_WORDS) {
        SpinlockReleaseIrq(&g_lpiLock);
        WARNING("Arm64GicLpiAllocate: all %u LPIs are taken", INTERRUPT_LPI_SLOT_COUNT);
        return OS_EOOM;
    }

    bit = (unsigned int)__builtin_ctzll(~g_lpiTaken[word]);
    g_lpiTaken[word] |= 1ULL << bit;
    SpinlockReleaseIrq(&g_lpiLock);

    *lpiOut = INTERRUPT_LPI_BASE + word * LPI_SET_WORD_BITS + bit;
    return OS_EOK;
}

oserr_t
Arm64GicLpiFree(
    _In_ unsigned int lpi)
{
    unsigned int bit;
    oserr_t      status;

    if (g_lpiState != LpiTablesInUse) {
        return OS_ENOTSUPPORTED;
    }

    status = __FindLpiBit("Arm64GicLpiFree", lpi, &bit);
    if (status != OS_EOK) {
        return status;
    }

    SpinlockAcquireIrq(&g_lpiLock);
    if (!__IsTaken(bit)) {
        SpinlockReleaseIrq(&g_lpiLock);
        ERROR("Arm64GicLpiFree: LPI %u is not taken", lpi);
        return OS_EINVALPARAMS;
    }
    g_lpiTaken[bit / LPI_SET_WORD_BITS] &= ~(1ULL << (bit % LPI_SET_WORD_BITS));
    SpinlockReleaseIrq(&g_lpiLock);
    return OS_EOK;
}

oserr_t
Arm64GicLpiSetEnabled(
    _In_ unsigned int lpi,
    _In_ bool         enable)
{
    unsigned int bit;
    oserr_t      status;

    if (g_lpiState != LpiTablesInUse) {
        return OS_ENOTSUPPORTED;
    }

    status = __FindLpiBit("Arm64GicLpiSetEnabled", lpi, &bit);
    if (status != OS_EOK) {
        return status;
    }

    // Byte n of the property table belongs to LPI 8192 + n, the same as bit
    // n of the free set. Only an LPI that is taken may be changed.
    SpinlockAcquireIrq(&g_lpiLock);
    if (!__IsTaken(bit)) {
        SpinlockReleaseIrq(&g_lpiLock);
        ERROR("Arm64GicLpiSetEnabled: LPI %u is not taken", lpi);
        return OS_EINVALPARAMS;
    }

    if (enable) {
        g_propertyTable[bit] |= LPI_PROPERTY_ENABLE;
    } else {
        g_propertyTable[bit] &= ~LPI_PROPERTY_ENABLE;
    }

    // With a cached pool, the GIC may not see the CPU cache (gicv3.c then
    // tells it the table is non-cacheable), so write the byte back to RAM.
    // The clean waits until the write has reached RAM.
    if (g_propertyMemory.Cached) {
        ArchDataCacheClean(g_propertyMemory.PhysicalBase + bit, 1);
    }
    SpinlockReleaseIrq(&g_lpiLock);
    return OS_EOK;
}

/**
 * MollenOS
 *
 * Copyright 2019, Philip Meulengracht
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
 *
 * Synchronization (Irq Spinlocks)
 * - Spinlock implementation that also disables interrupts.
 */

#include <arch/irqstate.h>
#include <assert.h>
#include <spinlock.h>
#include <memoryspace.h>

// For the X86 platform we need the _mm_pause intrinsinc to generate
// a pause in-between each cycle. This is recommended by the AMD manuals.
#if defined(__i386__) || defined(__x86_64__)
#include <immintrin.h>
#define SPINLOCK_PAUSE() _mm_pause()
#elif defined(__aarch64__)
#define SPINLOCK_PAUSE() __asm__ volatile("yield" ::: "memory")
#endif

void
SpinlockConstruct(
        _In_ Spinlock_t* spinlock)
{
    assert(spinlock != NULL);

    spinlock->IrqState = 0;
    atomic_store(&spinlock->Current, 0);
    atomic_store(&spinlock->Next,    0);
}

void
SpinlockAcquire(
        _In_ Spinlock_t* spinlock)
{
    unsigned int ticket;
    int          backOff = 1;
    assert(spinlock != NULL);

    // Tickets can wrap around. They remain valid across UINT_MAX as long
    // as fewer than the entire unsigned ticket space can wait on this lock.
    ticket = atomic_fetch_add(&spinlock->Next, 1);
    for (;;) {
        unsigned int current = atomic_load(&spinlock->Current);
        if (current == ticket) {
            break;
        }

        // A lock owner may be unmapping memory. IRQ-disabled waiters must
        // acknowledge its shootdown without running arbitrary IPI callbacks.
        MemorySpaceSyncProcessPending();

        // As recommended by AMD we insert a pause instruction to
        // not tie up the cpu bus. If we are a single core CPU we should
        // definitely not spin here, and instead yield().
        // TODO implement yield here if we detected single CPU.
        // Another idea is to spin for a certain amount of times before
        // giving up and yielding. This will cause an increase in latency, but
        // should allow for less time spent spinning.
        // TODO we should test this
        // Intel's recommendation for optimizations on spinlocks is actually
        // to use an exponential backoff strategy.
        for (int i = 0; i < backOff; i++) {
            SPINLOCK_PAUSE();
        }
        backOff = backOff < 64 ? backOff << 1 : 64;
    }
}

void
SpinlockAcquireIrq(
        _In_ Spinlock_t* spinlock)
{
    irqstate_t irqState;

    assert(spinlock != NULL);

    // Retrieve the current state before we enter into the spinlock
    // acquire loop.
    irqState = ArchIrqStateDisable();

    // Re-use the default implementation, but now in a irq-safe context.
    SpinlockAcquire(spinlock);

    // If we reach here, the lock is ours, store the state
    spinlock->IrqState = irqState;
}

oserr_t
SpinlockTryAcquireIrq(
        _In_ Spinlock_t* spinlock)
{
    irqstate_t   irqState;
    unsigned int current;
    unsigned int expected;
    assert(spinlock != NULL);

    irqState = ArchIrqStateDisable();

    // The lock is free when the next ticket to hand out is the ticket being
    // served. Take that ticket only if no one took it in the meantime. If
    // another caller got there first, Next has moved on and the exchange fails.
    current  = atomic_load(&spinlock->Current);
    expected = current;
    if (!atomic_compare_exchange_strong(&spinlock->Next, &expected, current + 1)) {
        ArchIrqStateRestore(irqState);
        return OS_EBUSY;
    }

    spinlock->IrqState = irqState;
    return OS_EOK;
}

void
SpinlockRelease(
        _In_ Spinlock_t* spinlock)
{
    unsigned int current;
    assert(spinlock != NULL);

    current = atomic_fetch_add(&spinlock->Current, 1);

    // What we do here is try to detect multi-release
    // issues, which can be quite fatal for a program.
    // The problem with this detection is that it does not
    // detect if a thread releases multiple times and there
    // are enough waiters in queue to cover the additional
    // releases
    assert(current != atomic_load(&spinlock->Next));
}

void
SpinlockReleaseIrq(
        _In_ Spinlock_t* spinlock)
{
    irqstate_t irqState;
    assert(spinlock != NULL);

    // Load irqstate before we unlock, because the moment
    // we lose the lock, another thread can grap it and override the
    // stored irq-state.
    irqState = spinlock->IrqState;

    // Re-use the non-irq code
    SpinlockRelease(spinlock);

    // Restore the original interrupt state
    ArchIrqStateRestore(irqState);
}

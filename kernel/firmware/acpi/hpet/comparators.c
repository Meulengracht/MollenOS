/**
 * Copyright 2022, Philip Meulengracht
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
 */

//#define __TRACE

#include <debug.h>
#include <interrupts/interrupts.h>

#include "private.h"

extern HPET_t g_hpet;

static void
__ReadComparatorValue(
        _In_ HPET_t*       hpet,
        _In_ size_t        offset,
        _In_ UInteger64_t* value)
{
#if __BITS == 64
    HPET_READ_64(hpet, offset, value->QuadPart);
#else
    HPET_READ_32(hpet, offset, value->u.LowPart);
    value->u.HighPart = 0;
#endif
}

static void
__WriteComparatorValue(
        _In_ HPET_t*       hpet,
        _In_ size_t        offset,
        _In_ UInteger64_t* value)
{
#if __BITS == 64
    HPET_WRITE_64(hpet, offset, value->QuadPart);
#else
    HPET_WRITE_32(hpet, offset, value->u.LowPart);
#endif
}

static bool
__IsLevelLine(
        _In_ int line)
{
    return line > HPET_LAST_ISA_LINE;
}

// Handles the registered interrupt of one comparator, which is the context.
//
// The HPET sets the status bit of a comparator only for a level triggered interrupt.
// A message and an ISA line are edge triggered, so there the status register says
// nothing and the interrupt is taken as one of this comparator. A level triggered
// line can be shared, and the status bit tells who raised it.
irqstatus_t
HpInterrupt(
        _In_ InterruptFunctionTable_t* NotUsed,
        _In_ void*                     Context)
{
    HPETComparator_t* comparator      = Context;
    reg32_t           statusBit       = 1U << (comparator - &g_hpet.Timers[0]);
    reg32_t           interruptStatus = 0;
    _CRT_UNUSED(NotUsed);

    // A stopped comparator raises nothing, and one that was started with a legacy
    // line raises that line and not the registered interrupt.
    if (!comparator->Enabled ||
        (comparator->Delivery != HPET_DELIVERY_REGISTERED_LINE &&
         comparator->Delivery != HPET_DELIVERY_REGISTERED_MESSAGE)) {
        return IRQSTATUS_NOT_HANDLED;
    }

    if (comparator->Delivery == HPET_DELIVERY_REGISTERED_LINE && __IsLevelLine(comparator->Irq)) {
        HPET_READ_32(&g_hpet, HPET_REGISTER_INTSTATUS, interruptStatus);
        TRACE("HpInterrupt status=0x%x", interruptStatus);
        if (!(interruptStatus & statusBit)) {
            return IRQSTATUS_NOT_HANDLED;
        }

        // Writing a 1 clears a bit, so the bits of the other comparators stay.
        HPET_WRITE_32(&g_hpet, HPET_REGISTER_INTSTATUS, statusBit);
    }

    if (!comparator->PeriodicSupport) {
        // Non-periodic timer fired, what now?
        WARNING("HPET::NON-PERIODIC TIMER FIRED");
    }
    return IRQSTATUS_HANDLED;
}

oserr_t
__HPETInitializeComparator(
        _In_ HPET_t* hpet,
        _In_ int     index)
{
    HPETComparator_t* comparator    = &hpet->Timers[index];
    reg32_t           configuration = 0;
    reg32_t           interruptMap  = 0;

    TRACE("__HPETInitializeComparator(%i)", index);

    // Read values
    HPET_READ_32(hpet, HPET_TIMER_CONFIG(index), configuration);

    // Fixup the interrupt map that won't be present in some cases for timer
    // 0 and 1, when legacy has been enabled
    if (hpet->LegacySupport && (index <= 1)) {
        // 0 = Irq 0
        // 1 = Irq 8
        interruptMap = 1U << (index * 8);
    } else {
        HPET_READ_32(hpet, HPET_TIMER_CONFIG(index) + 4, interruptMap);
    }

    if (configuration == 0xFFFFFFFF || interruptMap == 0) {
        WARNING("__HPETInitializeComparator configuration=0x%x, map=0x%x", configuration, interruptMap);
        return OS_EUNKNOWN;
    }

    // Setup basic information
    comparator->Present      = 1;
    comparator->Interrupt    = UUID_INVALID;
    comparator->Delivery     = HPET_DELIVERY_NONE;
    comparator->Irq          = INTERRUPT_NONE;
    comparator->InterruptMap = interruptMap;

    // Store some features
    if (configuration & HPET_TIMER_CONFIG_64BITMODESUPPORT) {
        comparator->Is64Bit = 1;
    }
    if (configuration & HPET_TIMER_CONFIG_FSBSUPPORT) {
        comparator->MsiSupport = 1;
    }
    if (configuration & HPET_TIMER_CONFIG_PERIODICSUPPORT) {
        comparator->PeriodicSupport = 1;
    }

    // Process timer configuration and disable it for now
    configuration &= ~(HPET_TIMER_CONFIG_IRQENABLED | HPET_TIMER_CONFIG_POLARITY | HPET_TIMER_CONFIG_FSBMODE);
    HPET_WRITE_32(hpet, HPET_TIMER_CONFIG(index), configuration);
    return OS_EOK;
}

// Registers the interrupt of a comparator, which must not have one yet. When that
// fails, the comparator still has none and must not be started.
static oserr_t
__AllocateInterrupt(
    _In_ HPETComparator_t* comparator,
    _In_ int               index)
{
    InterruptDescriptor_t hpetInterrupt;
    int                   i, j;

    memset(&hpetInterrupt, 0, sizeof(InterruptDescriptor_t));
    hpetInterrupt.ResourceTable.Handler = HpInterrupt;
    hpetInterrupt.Context               = comparator;
    hpetInterrupt.Line                  = INTERRUPT_NONE;
    hpetInterrupt.Pin                   = INTERRUPT_NONE;
    TRACE("__AllocateInterrupt Gathering interrupts from irq-map 0x%" PRIxIN "", comparator->InterruptMap);

    // From the interrupt map, calculate possible int's
    for (i = 0, j = 0; i < 32; i++) {
        if (comparator->InterruptMap & (1U << i)) {
            hpetInterrupt.Vectors[j++] = i;
            if (j == INTERRUPT_MAXVECTORS) {
                break;
            }
        }
    }

    // Place an end marker
    if (j != INTERRUPT_MAXVECTORS) {
        hpetInterrupt.Vectors[j] = INTERRUPT_NONE;
    }

    // Handle MSI interrupts > normal
    if (comparator->MsiSupport) {
        comparator->Interrupt = InterruptRegister(
                &hpetInterrupt,
                INTERRUPT_MSI | INTERRUPT_KERNEL
        );
        if (comparator->Interrupt == UUID_INVALID) {
            ERROR("__AllocateInterrupt: failed to register an MSI for comparator %i", index);
            return OS_EUNKNOWN;
        }
        comparator->MsiAddress = (reg32_t)hpetInterrupt.MsiAddress;
        comparator->MsiValue   = (reg32_t)hpetInterrupt.MsiValue;
        TRACE("__AllocateInterrupt Using msi interrupts (untested)");
    }
    else {
        comparator->Interrupt = InterruptRegister(
                &hpetInterrupt,
                INTERRUPT_VECTOR | INTERRUPT_KERNEL
        );
        if (comparator->Interrupt == UUID_INVALID) {
            ERROR("__AllocateInterrupt: failed to register a line for comparator %i", index);
            return OS_EUNKNOWN;
        }
        comparator->Irq = hpetInterrupt.Line;
        TRACE("__AllocateInterrupt Using irq interrupt %" PRIiIN "", comparator->Irq);
    }
    return OS_EOK;
}

oserr_t
HPETComparatorStart(
        _In_ int      index,
        _In_ uint64_t frequency,
        _In_ int      periodic,
        _In_ int      legacyIrq)
{
    HPETComparator_t* comparator = &g_hpet.Timers[index];
    UInteger64_t      now;
    UInteger64_t      delta;
    enum HPETDelivery delivery;
    int               line;
    reg32_t           configuration = 0;
    reg32_t           statusBit     = 1U << index;
    oserr_t           oserr;

    TRACE("HPETComparatorStart(index=%i, frequency=%" PRIuIN ", periodic=%i)",
          index, frequency, periodic);

    // Calculate the delta
    delta.QuadPart = (FSEC_PER_SEC / (uint64_t)g_hpet.Period) / frequency;
    if (delta.QuadPart < g_hpet.TickMinimum) {
        delta.QuadPart = g_hpet.TickMinimum;
    }
    TRACE("HPETComparatorStart delta=0x%x", delta.u.LowPart);

    // A legacy line is used for this start only. An interrupt that an earlier start
    // registered stays registered, and the next start without a legacy line uses it
    // again.
    if (legacyIrq != INTERRUPT_NONE) {
        delivery = HPET_DELIVERY_LEGACY_LINE;
        line     = legacyIrq;
    } else {
        if (comparator->Interrupt == UUID_INVALID) {
            oserr = __AllocateInterrupt(comparator, index);
            if (oserr != OS_EOK) {
                return oserr;
            }
        }
        delivery = comparator->MsiSupport ? HPET_DELIVERY_REGISTERED_MESSAGE : HPET_DELIVERY_REGISTERED_LINE;
        line     = comparator->Irq;
    }

    // Stop main timer and calculate the next irq
    __HPETStop();
    __HPETReadMainCounter(&now);
    now.QuadPart += delta.QuadPart;

    // An earlier start may have left any of these fields set, so clear them all. The
    // other bits, which say what the comparator supports, are written back as read.
    HPET_READ_32(&g_hpet, HPET_TIMER_CONFIG(index), configuration);
    configuration &= ~(HPET_TIMER_CONFIG_POLARITY | HPET_TIMER_CONFIG_IRQENABLED | HPET_TIMER_CONFIG_PERIODIC |
                       HPET_TIMER_CONFIG_SET_CMP_VALUE | HPET_TIMER_CONFIG_32BITMODE |
                       HPET_TIMER_CONFIG_IRQFIELD | HPET_TIMER_CONFIG_FSBMODE);

    // We must initially configure as 32 bit as I read some hw doesn't handle 64 bit that well
    configuration |= HPET_TIMER_CONFIG_IRQENABLED | HPET_TIMER_CONFIG_32BITMODE;

    // Set some extra bits if periodic
    if (comparator->PeriodicSupport && periodic) {
        TRACE("HPETComparatorStart configuring for periodic");
        configuration |= HPET_TIMER_CONFIG_PERIODIC;
        configuration |= HPET_TIMER_CONFIG_SET_CMP_VALUE;
    }

    // A message is always edge triggered, so the level bit stays clear for it. The low
    // half of the route register is the value, and the high half is the address.
    if (delivery == HPET_DELIVERY_REGISTERED_MESSAGE) {
        configuration |= HPET_TIMER_CONFIG_FSBMODE;
        HPET_WRITE_32(&g_hpet, HPET_TIMER_FSB(index), comparator->MsiValue);
        HPET_WRITE_32(&g_hpet, HPET_TIMER_FSB(index) + 4, comparator->MsiAddress);
    } else {
        configuration |= HPET_TIMER_CONFIG_IRQ(line);
        if (__IsLevelLine(line)) {
            configuration |= HPET_TIMER_CONFIG_POLARITY;
        }
    }

    // Update configuration and comparator
    HPET_WRITE_32(&g_hpet, HPET_REGISTER_INTSTATUS, statusBit);
    TRACE("HPETComparatorStart writing config value 0x%x", configuration);
    HPET_WRITE_32(&g_hpet, HPET_TIMER_CONFIG(index), configuration);
    __WriteComparatorValue(&g_hpet, HPET_TIMER_COMPARATOR(index), &now);
    if (comparator->PeriodicSupport && periodic) {
        __WriteComparatorValue(&g_hpet, HPET_TIMER_COMPARATOR(index), &delta);
    }

    // Tell the handler about the new delivery while the main counter stands still. An
    // interrupt of an earlier start is then handled by the rules of that start, and
    // the first one of this start by the new rules.
    comparator->Delivery = delivery;
    comparator->Enabled  = true;
    __HPETStart();
    return OS_EOK;
}

oserr_t
HPETComparatorStop(
        _In_ int index)
{
    reg32_t configuration = 0;

    HPET_WRITE_32(&g_hpet, HPET_TIMER_CONFIG(index), configuration);
    __WriteComparatorValue(
            &g_hpet,
            HPET_TIMER_COMPARATOR(index),
            &(UInteger64_t){ .QuadPart = 0 }
    );

    // The handler refuses interrupts from here on, so the comparator must be off
    // already. A level triggered line that nobody handles is raised again and again.
    g_hpet.Timers[index].Enabled = false;
    return OS_EOK;
}


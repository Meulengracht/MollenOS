/**
 * Copyright 2017, Philip Meulengracht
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
 * MollenOS x86 Advanced Programmable Interrupt Controller Driver
 * - Public Local APIC interface for x86 platform components.
 */

#ifndef __APIC_H__
#define __APIC_H__

#include <os/osdefs.h>
#include <os/types/interrupt.h>
#include <x86/apic.h>

/* Local APIC register offsets from the local APIC base. */
#define APIC_PROCESSOR_ID       0x20
#define APIC_VERSION            0x30
#define APIC_INTERRUPT_ACK      0xB0
#define APIC_TASK_PRIORITY      0x80
#define APIC_LOGICAL_DEST       0xD0
#define APIC_DEST_FORMAT        0xE0
#define APIC_SPURIOUS_REG       0xF0
#define APIC_ESR                0x280
#define APIC_CMCI               0x2F0
#define APIC_ICR_LOW            0x300
#define APIC_ICR_HIGH           0x310
#define APIC_TIMER_VECTOR       0x320
#define APIC_THERMAL_SENSOR     0x330
#define APIC_PERF_MONITOR       0x340
#define APIC_LINT0_REGISTER     0x350
#define APIC_LINT1_REGISTER     0x360
#define APIC_ERROR_REGISTER     0x370
#define APIC_INITIAL_COUNT      0x380
#define APIC_CURRENT_COUNT      0x390
#define APIC_DIVIDE_REGISTER    0x3E0

/* Common Local APIC and I/O APIC bit definitions. */
#define APIC_VECTOR(Vector)       ((Vector) & 0xFF)
#define APIC_DESTINATION_PHYSICAL 0
#define APIC_DESTINATION_LOGICAL  (1 << 11)
#define APIC_DELIVERY_BUSY        (1 << 12)
#define APIC_LEVEL_ASSERT         (1 << 14)
#define APIC_TRIGGER_EDGE         0
#define APIC_TRIGGER_LEVEL        (1 << 15)
#define APIC_DESTINATION(Dest)    (((Dest) & 0x7F) << 24)
#define APIC_BROADCAST            0xFF000000

#define APIC_DELIVERY_MODE(Mode)  (((Mode) & 0x7) << 8)
#define APIC_DELIVERY_MODE_MASK   APIC_DELIVERY_MODE(0x7)
#define APIC_MODE_FIXED           0x0
#define APIC_MODE_LOWEST_PRIORITY 0x1
#define APIC_MODE_SMI             0x2
#define APIC_MODE_NMI             0x4
#define APIC_MODE_INIT            0x5
#define APIC_MODE_SIPI            0x6
#define APIC_MODE_EXTINT          0x7

/* Interrupt Command Register (ICR) shorthand bits. */
#define APIC_ICR_SH_NONE          0
#define APIC_ICR_SH_SELF          (1 << 18)
#define APIC_ICR_SH_ALL           (1 << 19)
#define APIC_ICR_SH_ALL_OTHERS    ((1 << 18) | (1 << 19))

/* Local APIC timer definitions. */
#define APIC_TIMER_DIVIDER_1      0xB
#define APIC_TIMER_DIVIDER_16     0x3
#define APIC_TIMER_DIVIDER_128    0xA
#define APIC_TIMER_ONESHOT        0x0
#define APIC_TIMER_PERIODIC       0x20000

/* Priority mask and I/O APIC redirection entry flags. */
#define APIC_PRIORITY_MASK        0xFF
#define APIC_NMI_ROUTE            0x400
#define APIC_EXTINT_ROUTE         0x700
#define APIC_ACTIVE_LOW           0x2000
#define APIC_LEVEL_TRIGGER        0x8000
#define APIC_MASKED               0x10000

#if defined(_X86_32) || defined(i386)
#define APIC_INTEGRATED(x) ((x) & 0xF0)
#else
#define APIC_INTEGRATED(x) (1)
#endif

/* Sentinel GSI passed to EOI helpers when no I/O APIC line applies. */
#define APIC_NO_GSI ((int)-1)

/* Default Local APIC timer quantum used before dynamic calibration completes. */
#define APIC_DEFAULT_QUANTUM 15000

typedef enum InterruptTarget {
    InterruptTarget_SPECIFIC,
    InterruptTarget_SELF,
    InterruptTarget_ALL,
    InterruptTarget_ALLBUTSELF
} InterruptTarget_t;

typedef enum InterruptMode {
    InterruptMode_PIC,
    InterruptMode_APIC,
    InterruptMode_APICX2
} InterruptMode_t;

/**
 * @brief One I/O APIC that firmware lists.
 *
 * Id, GsiBase and PhysicalAddress come from the MADT. Registers is the mapped
 * virtual address and PinCount the count read from the hardware. Both are 0
 * until ApicInitialize has mapped the I/O APIC, and stay 0 when that fails. The
 * record is kept until shutdown.
 */
typedef struct X86IoApic {
    uuid_t            Id;
    int               GsiBase;
    int               PinCount;
    uintptr_t         PhysicalAddress;
    uintptr_t         Registers;
    struct X86IoApic* Link;
} X86IoApic_t;

/**
 * @brief Records an I/O APIC that firmware lists. Does not touch its registers.
 *
 * The MADT walk calls this on the boot CPU, before ApicInitialize. A failure is
 * logged. ApicInitialize then leaves the I/O APIC alone.
 *
 * @param id      I/O APIC ID from the MADT.
 * @param gsiBase First Global System Interrupt of the I/O APIC.
 * @param address Physical address of its registers.
 * @return OS_EOK, OS_EINVALPARAMS if gsiBase is too large, or OS_EOOM.
 */
KERNELAPI oserr_t KERNELABI
ApicRegisterIoApic(
    _In_ uuid_t    id,
    _In_ uint32_t  gsiBase,
    _In_ uintptr_t address);

/**
 * @brief Initializes the Local APIC and the recorded I/O APICs on the boot CPU.
 * Turns interrupts on. Every I/O APIC pin is masked then, except a pin that
 * firmware set up for SMIs or for the PIC.
 *
 * @return OS_EOK on success, or a mapping error if the Local APIC cannot be mapped.
 */
KERNELAPI oserr_t KERNELABI
ApicInitialize(void);

/**
 * @brief Checks whether the Local APIC is initialized and accessible.
 *
 * @return OS_EOK if available, or OS_ENOTSUPPORTED otherwise.
 */
KERNELAPI oserr_t KERNELABI
ApicIsInitialized(void);

/**
 * @brief Returns the active x86 interrupt delivery mode selected by ApicInitialize.
 *
 * @return InterruptMode_PIC, InterruptMode_APIC, or InterruptMode_APICX2.
 */
KERNELAPI InterruptMode_t KERNELABI
GetApicInterruptMode(void);

/**
 * @brief Initializes the Local APIC on an application CPU core, enabling
 * x2APIC mode if selected by the boot CPU.
 */
KERNELAPI void KERNELABI
ApicInitializeForApplicationCore(void);

/**
 * @brief Calibrates and starts the Local APIC timer against the system clock.
 */
KERNELAPI void KERNELABI
ApicTimerInitialize(void);

/**
 * @brief Arms the Local APIC timer in one-shot mode with the given tick count.
 *
 * @param quantumValue Initial countdown value loaded into APIC_INITIAL_COUNT.
 */
KERNELAPI void KERNELABI
ApicTimerStart(
    _In_ size_t quantumValue);

/**
 * @brief Reads a 32-bit Local APIC register (MMIO in xAPIC mode, MSR in x2APIC mode).
 *
 * @param Register Local APIC MMIO register offset.
 * @return Register value.
 */
KERNELAPI uint32_t KERNELABI
ApicReadLocal(
    _In_ size_t Register);

/**
 * @brief Reads the Local APIC ID of the calling CPU. The register holds it in bits
 * 31:24 in xAPIC mode, and in all 32 bits in x2APIC mode.
 *
 * Call it after ApicInitialize has made the registers accessible.
 *
 * @return Local APIC ID, which is also the core ID on x86.
 */
KERNELAPI uuid_t KERNELABI
ApicGetLocalId(void);

/**
 * @brief Reports whether the BSP selected x2APIC MSR register access.
 *
 * @return Nonzero if x2APIC mode is active, 0 otherwise.
 */
KERNELAPI int KERNELABI
ApicIsX2Apic(void);

/**
 * @brief Sends a fixed-delivery inter-processor interrupt vector.
 *
 * @param type     Target selector (specific core, self, all, or all-but-self).
 * @param specific Target APIC core ID when type is InterruptTarget_SPECIFIC.
 * @param vector   Interrupt vector (0 to 255).
 * @return OS_EOK on success, or OS_ETIMEOUT if the ICR stays busy.
 */
KERNELAPI oserr_t KERNELABI
ApicSendInterrupt(
    _In_ InterruptTarget_t type,
    _In_ uuid_t            specific,
    _In_ uint32_t          vector);

/**
 * @brief Sends an INIT IPI to a target CPU core.
 *
 * @param coreId Target APIC core ID.
 * @param assert Nonzero to assert INIT, zero to deassert.
 * @return OS_EOK on success, or OS_ETIMEOUT if the ICR stays busy.
 */
KERNELAPI oserr_t KERNELABI
ApicPerformIPI(
    _In_ uuid_t coreId,
    _In_ int    assert);

/**
 * @brief Sends a Startup IPI (SIPI) to start an application core at a
 * page-aligned address below 1 MiB.
 *
 * @param coreId  Target APIC core ID.
 * @param address Page-aligned physical startup address below 0x100000.
 * @return OS_EOK on success, OS_EINVALPARAMS for an invalid address, or
 *         OS_ETIMEOUT if the ICR stays busy.
 */
KERNELAPI oserr_t KERNELABI
ApicPerformSIPI(
    _In_ uuid_t    coreId,
    _In_ uintptr_t address);

/**
 * @brief Goes through the recorded I/O APICs in the order of the MADT.
 *
 * @param previous Previous I/O APIC, or NULL to start.
 * @return The next I/O APIC, or NULL. NULL for the first one means that the
 *         machine has none and uses the PIC.
 */
KERNELAPI X86IoApic_t* KERNELABI
ApicGetNextIoApic(
    _In_Opt_ const X86IoApic_t* previous);

/**
 * @brief Registers the x86 Local APIC platform message controller when APIC
 * message vectors are available.
 *
 * @return OS_EOK if registered or unavailable, or an error from
 *         InterruptMessageControllerCreate.
 */
KERNELAPI oserr_t KERNELABI
X86InterruptRegisterMessageController(void);

/**
 * @brief Tells whether a redirection entry raises an SMI (System Management
 * Interrupt), which only firmware sets up. All three bits of the delivery mode
 * count, as other modes share single bits with it (ExtINT is 111, SMI is 010).
 */
static inline int
ApicIsSmiEntry(
    _In_ uint64_t entry)
{
    return (entry & APIC_DELIVERY_MODE_MASK) == APIC_DELIVERY_MODE(APIC_MODE_SMI);
}

/**
 * @brief Writes a whole I/O APIC redirection entry if the pin is currently masked or
 * still has an SMI entry of the firmware. Any other unmasked pin stays unchanged.
 * Read and write run in one locked step.
 *
 * @param ioApicBase Mapped virtual MMIO base address of the I/O APIC.
 * @param pin        Pin offset from the controller's first line.
 * @param entry      64-bit redirection entry value to install.
 * @return The previous 64-bit redirection entry value.
 */
KERNELAPI uint64_t KERNELABI
ApicInstallIoEntry(
    _In_ uintptr_t ioApicBase,
    _In_ int       pin,
    _In_ uint64_t  entry);

/**
 * @brief Sets the mask bit of a pin's redirection entry without changing its
 * vector, delivery mode, polarity, trigger, or destination. Reads the register
 * back so the change has reached the I/O APIC before return.
 *
 * @param ioApicBase Mapped virtual MMIO base address of the I/O APIC.
 * @param pin        Pin offset from the controller's first line.
 */
KERNELAPI void KERNELABI
ApicMaskIoEntry(
    _In_ uintptr_t ioApicBase,
    _In_ int       pin);

/**
 * @brief Clears the mask bit of a pin's redirection entry without changing its
 * remaining fields. Safe in interrupt context.
 *
 * @param ioApicBase Mapped virtual MMIO base address of the I/O APIC.
 * @param pin        Pin offset from the controller's first line.
 */
KERNELAPI void KERNELABI
ApicUnmaskIoEntry(
    _In_ uintptr_t ioApicBase,
    _In_ int       pin);

/**
 * @brief Clears the remote IRR bit of a level pin on an old I/O APIC (version
 * below 0x10) by toggling masked edge mode and restoring the entry under lock.
 *
 * @param ioApicBase Mapped virtual MMIO base address of the I/O APIC.
 * @param pin        Pin offset from the controller's first line.
 */
KERNELAPI void KERNELABI
ApicClearIoEntryRemoteIrr(
    _In_ uintptr_t ioApicBase,
    _In_ int       pin);

/**
 * @brief Sends end of interrupt to the local APIC of the calling CPU.
 *
 * A local APIC with a version below 0x10 is a separate chip. For a line, the
 * remote IRR bit of its I/O APIC pin is then cleared first.
 *
 * @param Gsi Global System Interrupt line, or APIC_NO_GSI for a vector that
 *            belongs to no line.
 */
KERNELAPI void KERNELABI
ApicSendEoi(
    _In_ int Gsi);

/**
 * @brief Sets the current CPU's Local APIC task priority field (bits 7:0).
 *
 * @param priority Priority value (0 to 255).
 */
KERNELAPI void KERNELABI
ApicSetTaskPriority(
    _In_ uint32_t priority);

/**
 * @brief Reads the current CPU's Local APIC task priority field (bits 7:0).
 *
 * @return Current task priority value (0 to 255).
 */
KERNELAPI uint32_t KERNELABI
ApicGetTaskPriority(void);

/**
 * @brief Fast interrupt handler for the per-CPU Local APIC timer vector.
 *
 * @param NotUsed Unused fast interrupt function table.
 * @param Context Unused handler context.
 * @return IRQSTATUS_HANDLED.
 */
KERNELAPI irqstatus_t KERNELABI
ApicTimerHandler(
    _In_ InterruptFunctionTable_t* NotUsed,
    _In_ void*                     Context);

/**
 * @brief Fast interrupt handler for the Local APIC LVT error vector.
 *
 * @param NotUsed Unused fast interrupt function table.
 * @param Context Unused handler context.
 * @return IRQSTATUS_HANDLED.
 */
KERNELAPI irqstatus_t KERNELABI
ApicErrorHandler(
    _In_ InterruptFunctionTable_t* NotUsed,
    _In_ void*                     Context);

#endif //!__APIC_H__

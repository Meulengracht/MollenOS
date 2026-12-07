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

#ifndef __VALI_AARCH64_PRIVATE_H__
#define __VALI_AARCH64_PRIVATE_H__

#include <arch/aarch64/arch.h>
#include <devicetree.h>
#include <vboot/vboot.h>

#include "abi.h"
#include "its.h"

// GICv2 distributor byte offsets: control, capabilities, groups, enable/disable,
// pending clear, priorities, CPU targets, trigger configuration, and SGI request.
#define ARM64_GICD_CTLR         0x000
#define ARM64_GICD_TYPER        0x004
#define ARM64_GICD_IGROUPR      0x080
#define ARM64_GICD_ISENABLER    0x100
#define ARM64_GICD_ICENABLER    0x180
#define ARM64_GICD_ISPENDR      0x200
#define ARM64_GICD_ICPENDR      0x280
#define ARM64_GICD_ISACTIVER    0x300
#define ARM64_GICD_IPRIORITYR   0x400
#define ARM64_GICD_ITARGETSR    0x800
#define ARM64_GICD_ICFGR        0xc00
#define ARM64_GICD_SGIR         0xf00

// GICv2 CPU-interface byte offsets: control, priority threshold, priority split,
// interrupt acknowledge, and end of interrupt. IAR/EOIR carry the full SGI token.
#define ARM64_GICC_CTLR         0x00
#define ARM64_GICC_PMR          0x04
#define ARM64_GICC_BPR          0x08
#define ARM64_GICC_IAR          0x0c
#define ARM64_GICC_EOIR         0x10

// GIC register packing: one enable bit, one priority/target byte, or two
// configuration bits per interrupt, in a 32-bit MMIO word.
#define ARM64_GIC_REGISTER_SIZE       4U
#define ARM64_GIC_BITS_PER_REGISTER   32U
#define ARM64_GIC_BYTES_PER_REGISTER  4U
#define ARM64_GIC_CONFIG_PER_REGISTER 16U
#define ARM64_GIC_CONFIG_BITS         2U
#define ARM64_GIC_CONFIG_MASK         3U
#define ARM64_GIC_CONFIG_EDGE         2U

// TYPER describes groups of 32 lines. Bit 10 reports security extensions.
#define ARM64_GIC_TYPER_LINES_MASK    0x1fU
#define ARM64_GIC_TYPER_SECURITY      (1U << 10)

// Control bit zero enables the distributor or the visible CPU-interface group.
#define ARM64_GIC_ENABLE              1U

// Banked interrupt ranges: SGIs 0-15, PPIs 16-31, then shared peripheral IRQs.
#define ARM64_GIC_PPI_BASE            16U
#define ARM64_GIC_SPI_BASE            32U
#define ARM64_GIC_PPI_MASK            0xffff0000U
#define ARM64_GIC_SGI_MASK            0x0000ffffU
#define ARM64_GIC_ALL_BITS            0xffffffffU

// Priorities and CPU target lists occupy one byte. Repeat a byte across a word.
#define ARM64_GIC_BYTE_MASK           0xffU
#define ARM64_GIC_REPEAT_BYTE         0x01010101U
#define ARM64_GIC_DEFAULT_PRIORITIES  0xa0a0a0a0U

// IAR bits 9:0 are the ID. IDs 1020-1023 do not represent a usable interrupt.
#define ARM64_GIC_INTERRUPT_ID_MASK   0x3ffU
#define ARM64_GIC_SPECIAL_ID_BASE     1020U
#define ARM64_GIC_SPECIAL_ID_LAST     1023U

// SGIR bits 23:16 select target interfaces. Vali interrupt IDs use the low word.
#define ARM64_GIC_SGI_TARGET_SHIFT    16U
#define ARM64_INTERRUPT_VECTOR_MASK   0xffffU

// SGIs zero and one are reserved for syscall and scheduler use, respectively.
#define ARM64_GIC_ALLOCATABLE_SGI_BASE  2U
#define ARM64_GIC_ALLOCATABLE_SGI_COUNT 14U

// DAIF.I masks IRQ delivery. DAIFSet/DAIFClr encode that bit as immediate 2.
#define ARM64_DAIF_IRQ_MASK           (1U << 7)

// Four-level, 4 KiB translation tables have 512 entries and consume nine
// address bits per level, starting at bit 39 in the level-zero table.
#define ARM64_TABLE_ENTRIES      512U
#define ARM64_TABLE_INDEX_MASK   (ARM64_TABLE_ENTRIES - 1U)
#define ARM64_TABLE_LEVEL_BITS   9U
#define ARM64_TABLE_ROOT_SHIFT   39U
#define ARM64_TABLE_PAGE_LEVEL   3U
#define ARM64_TABLE_BLOCK_LEVEL  2U
#define ARM64_BLOCK_SIZE         0x200000ULL
#define ARM64_BOOT_TABLE_COUNT   256U

// Slots of the root (level 0) table of a TTBR0 address space. One root slot
// covers 512 GiB (2^39 bytes) of addresses. The slots below
// ARM64_USER_ROOT_SLOT hold the boot identity window, which every address
// space shares. ARM64_USER_ROOT_SLOT is the slot of the user code base
// (MEMORY_LOCATION_RING3_CODE in arch.h), and holds the process branch for
// user code and heap. The slots from there up to ARM64_THREAD_ROOT_SLOT are
// user slots. ARM64_THREAD_ROOT_SLOT, the last slot, holds the thread-local
// range, which is private to each thread. memory.c checks the layout with
// static asserts.
#define ARM64_ROOT_SLOT_SIZE     (1ULL << ARM64_TABLE_ROOT_SHIFT)
#define ARM64_USER_ROOT_SLOT     ((unsigned int)(MEMORY_LOCATION_RING3_CODE >> ARM64_TABLE_ROOT_SHIFT))
#define ARM64_THREAD_ROOT_SLOT   (ARM64_TABLE_ENTRIES - 1U)

// Descriptor bits [47:12] hold the physical address. Bits [1:0] distinguish
// invalid, block (01), and next-table/final-page (11) entries.
#define TABLE_ADDRESS           0x0000fffffffff000ULL
#define TABLE_VALID             1ULL
#define TABLE_NEXT              3ULL
#define TABLE_TYPE_MASK         3ULL
#define TABLE_PAGE_BIT          2ULL

// AF marks an accessed page. SH=11 selects inner-shareable memory. AP bit 6
// permits EL0 access and AP bit 7 makes the page read-only.
#define PAGE_ACCESS             (1ULL << 10)
#define PAGE_INNER_SHAREABLE    (3ULL << 8)
#define PAGE_USER               (1ULL << 6)
#define PAGE_READONLY           (1ULL << 7)

// AttrIndx[4:2] selects MAIR slot 0 (normal WBWA), 1 (Device-nGnRnE), or
// 2 (normal non-cacheable RAM). Keep these indexes paired with ARM64_MAIR.
#define PAGE_DEVICE             (1ULL << 2)
#define PAGE_NORMAL_NOCACHE     (2ULL << 2)
#define PAGE_MEMORY_TYPE        (7ULL << 2)

// PXN/UXN prohibit privileged/user instruction fetches, respectively.
#define PAGE_PXN                (1ULL << 53)
#define PAGE_UXN                (1ULL << 54)

// Software descriptor bits track reservations, persistent mappings, traps and
// inherited tables. These bits do not enable hardware access.
#define PAGE_RESERVED           (1ULL << 55)
#define PAGE_PERSISTENT         (1ULL << 56)
#define PAGE_TRAP               (1ULL << 57)
#define TABLE_INHERITED         (1ULL << 58)

// ID_AA64MMFR0_EL1: TGran4[31:28]=0xf rejects 4 KiB pages. PARange[2:0]
// is copied to TCR_EL1.IPS[34:32] to select the implemented physical width.
#define ARM64_MMFR0_GRANULE_SHIFT 28U
#define ARM64_MMFR0_NO_GRANULE    0xfU
#define ARM64_MMFR0_PA_MASK       7ULL
#define ARM64_TCR_PA_SHIFT        32U

// T0SZ/T1SZ=16 provide 48-bit virtual addresses. Both table walks use
// inner-shareable WBWA memory. TG0=00 and TG1=10 select 4 KiB granules.
#define ARM64_TCR_VA_SIZE        (16ULL | (16ULL << 16))
#define ARM64_TCR_SHAREABLE      ((3ULL << 12) | (3ULL << 28))
#define ARM64_TCR_WALK_CACHE     ((1ULL << 8) | (1ULL << 10) | (1ULL << 24) | (1ULL << 26))
#define ARM64_TCR_GRANULE        (2ULL << 30)

// MAIR slots 0/1/2: normal WBWA (0xff), Device-nGnRnE (0x00), normal NC (0x44).
#define ARM64_MAIR               0x4400ffULL

// CTR_EL0 line-size fields encode log2(words). A word contains four bytes.
#define ARM64_CTR_DATA_SHIFT     16U
#define ARM64_FEATURE_FIELD_MASK 0xfU
#define ARM64_CACHE_WORD_SIZE    4UL

// TTBR0 uses the low 48-bit VA range. Bit 63 selects the upper TTBR1 range.
#define ARM64_VIRTUAL_ADDRESS_BITS 48U
#define ARM64_ADDRESS_HIGH_BIT     63U

// Physical allocation limits for legacy 24-bit, low 31-bit, and 32-bit DMA.
#define ARM64_MEMORY_MASK_LOW    0x7fffffffULL
#define ARM64_MEMORY_MASK_32     0xffffffffULL

// The last byte of the boot identity window. All RAM lies at or below it, as
// Arm64ValidateBootMemory rejects RAM that ends above ARM64_BOOT_IDENTITY_LIMIT
// (abi.h). Code that searches the memory map for RAM the kernel can reach at
// its physical address, such as the last ACPI device pool step, uses it as the
// upper bound. It is not an allocator mask.
#define ARM64_MEMORY_MASK_IDENTITY (ARM64_BOOT_IDENTITY_LIMIT - 1)

/**
 * @brief Gives the kernel address where the CPU reaches a byte of RAM.
 *
 * For arch code that must touch RAM by its physical address, such as cache
 * maintenance, which works on virtual addresses, or the device pool. The
 * address is the physical address itself: the boot map identity maps all RAM,
 * and Arm64ValidateBootMemory rejects RAM that ends above the identity window.
 * The identity window is in every address space once
 * Arm64BootMemoryInitialize has enabled translation.
 *
 * Not for shared kernel code. There a physical address is never a pointer,
 * and memory is mapped (for example with MemorySpaceMap) before it is used,
 * as other architectures do not identity map RAM.
 *
 * @param physical Physical address of a byte of RAM.
 * @return The kernel virtual address of that byte.
 */
static inline uintptr_t
Arm64RamKernelAddress(
    _In_ uint64_t physical)
{
    return (uintptr_t)physical;
}

// Default device pool size (16 MiB), sized in whole 2 MiB ARM64_BLOCK_SIZE
// blocks. It is used when the boot loader marks no pool of its own. The V3D
// GPU of the Raspberry Pi needs one uncached block of 4 MiB for its page
// table, next to what the other drivers use. The same size applies to every
// ARM64 platform, ACPI ones included.
#define ARM64_DEVICE_POOL_SIZE   0x1000000ULL

// Device Tree platforms place the pool inside the firmware's DMA windows.
// ACPI platforms give none, so the pool goes below 2 GiB, else below 4 GiB,
// else in the lowest RAM that fits (g_acpiPoolSteps in device-pool.c).

// ESR_EL1.EC[31:26] selects the exception class. ISS[24:0] carries details.
#define ARM64_ESR_SYNDROME_MASK           0x1ffffffU
#define ARM64_EC_UNKNOWN                  0x00U
#define ARM64_EC_FP_ACCESS                0x07U
#define ARM64_EC_INSTRUCTION_ABORT_USER   0x20U
#define ARM64_EC_INSTRUCTION_ABORT_KERNEL 0x21U
#define ARM64_EC_DATA_ABORT_USER          0x24U
#define ARM64_EC_DATA_ABORT_KERNEL        0x25U
#define ARM64_EC_MOPS                     0x27U
#define ARM64_EC_FP_EXCEPTION             0x2cU
#define ARM64_EC_BREAKPOINT               0x30U
#define ARM64_EC_SOFTWARE_STEP            0x32U
#define ARM64_EC_BRK                      0x3cU

// Abort FSC[5:2]=0001 identifies translation faults at any table level.
// Data-abort WnR[6] distinguishes writes from reads.
#define ARM64_ABORT_KIND_MASK    0x3cU
#define ARM64_ABORT_TRANSLATION  4U
#define ARM64_ABORT_WRITE        (1U << 6)

// SVC ISS[15:0] is the immediate. These values form the kernel's SVC ABI.
#define ARM64_SVC_IMMEDIATE_MASK 0xffffU
#define ARM64_SVC_SYSCALL        0U
#define ARM64_SVC_SIGNAL_RETURN  2U

// MOPS ISS register operands are five-bit fields. Encoding 31 is outside
// Context.X. SET uses its source field as a value rather than a saved pointer.
#define ARM64_MOPS_REGISTER_MASK      31U
#define ARM64_MOPS_DESTINATION_SHIFT  10U
#define ARM64_MOPS_SOURCE_SHIFT       5U
#define ARM64_MOPS_SET                (1ULL << 24)
#define ARM64_MOPS_EPILOGUE           (1ULL << 18)
#define ARM64_MOPS_OPTION_SHIFT       16U
#define ARM64_MOPS_WRONG_OPTION_SHIFT 17U

// PSTATE.M selects EL0t or EL1h. Signal return keeps only arithmetic NZCV
// flags, never privileged execution or interrupt-mask state. N marks MOPS
// Option B backward copies. Bit 63 marks a negative remaining size in Option A.
#define ARM64_PSTATE_NZCV        0xf0000000ULL
#define ARM64_PSTATE_NEGATIVE    (1ULL << 31)
#define ARM64_SIGN_BIT           (1ULL << 63)

// AArch64 instructions occupy four bytes. Stacks and frame records are 16-byte aligned.
#define ARM64_INSTRUCTION_SIZE   4U
#define ARM64_STACK_ALIGNMENT    16U

// Firmware CPU enable methods, shared by discovery and secondary startup.
#define ARM64_CPU_ENABLE_SPIN_TABLE 1U
#define ARM64_CPU_ENABLE_PSCI       2U

// Spin-table release slots hold one naturally aligned 64-bit entry address.
#define ARM64_CPU_RELEASE_ALIGNMENT 8U

// GIC DT interrupts contain type, relative ID, and flags. Type 0 is a shared
// peripheral interrupt (SPI) and type 1 is a per-core one (PPI). Types 2 and 3
// are the extended SPI and extended PPI ranges of GICv3.1. IDs in the tree
// count from zero within their type, so extended SPI 5 is GIC ID 4101. The low
// flags nibble selects the trigger: rising edge, level-high or level-low.
#define ARM64_DT_GIC_CELLS          3U
#define ARM64_DT_GIC_SPI            0U
#define ARM64_DT_GIC_PPI            1U
#define ARM64_DT_GIC_EXTENDED_SPI   2U
#define ARM64_DT_GIC_EXTENDED_PPI   3U
#define ARM64_DT_GIC_TRIGGER_MASK   0xfU
#define ARM64_DT_GIC_EDGE_RISING    1U
#define ARM64_DT_GIC_LEVEL_HIGH     4U
#define ARM64_DT_GIC_LEVEL_LOW      8U

// Number of IDs in each DT interrupt type. SPIs end below the special IDs.
// The GIC architecture allows up to 1024 extended SPIs, from ID 4096. A given
// build or controller may support fewer (see INTERRUPT_EXTENDED_SPI_MAX_COUNT).
#define ARM64_GIC_PPI_COUNT          (ARM64_GIC_SPI_BASE - ARM64_GIC_PPI_BASE)
#define ARM64_GIC_SPI_COUNT          (ARM64_GIC_SPECIAL_ID_BASE - ARM64_GIC_SPI_BASE)
#define ARM64_GIC_EXTENDED_SPI_COUNT 1024U

// GIC IDs, counted from zero, that the GIC claims in the kernel's interrupt
// controller list: the classic IDs, and the extended SPIs when this build has
// table slots for them. IDs in between are claimed too, but the GIC driver
// refuses them when a driver asks for one.
#define ARM64_GIC_LINE_COUNT \
    (INTERRUPT_EXTENDED_SPI_MAX_COUNT > 0 ? \
        INTERRUPT_EXTENDED_SPI_BASE + INTERRUPT_EXTENDED_SPI_MAX_COUNT : INTERRUPT_PHYSICAL_END)

/**
 * @brief Checks whether a GIC ID is a shared peripheral interrupt (SPI) by the
 * GIC architecture's ID layout: a classic SPI (32..1019) or an extended SPI
 * (4096..5119).
 *
 * Firmware readers (ACPI tables, AML resources and the device tree) run before
 * the GIC is set up, so this only checks the layout. It cannot know whether
 * this controller has the ID, or whether this build has a table slot for it.
 * The GIC driver checks that later, when a driver asks for the interrupt. An
 * extended SPI passes here and is refused there when the controller does not
 * report it, or on a build without extended SPIs.
 *
 * @param id GIC interrupt ID as given by firmware.
 * @return true if the ID is in one of the two SPI ranges.
 */
static inline bool
Arm64GicIsSpiId(
    _In_ uint32_t id)
{
    if (id >= ARM64_GIC_SPI_BASE && id < ARM64_GIC_SPECIAL_ID_BASE) {
        return true;
    }
    return id >= INTERRUPT_EXTENDED_SPI_BASE &&
        id - INTERRUPT_EXTENDED_SPI_BASE < ARM64_GIC_EXTENDED_SPI_COUNT;
}

// The unnamed timer binding lists the nonsecure physical timer second.
#define ARM64_DT_PHYSICAL_TIMER_INDEX 1U

// Both GICv2 register regions must cover at least their first 4 KiB page.
#define ARM64_GIC_REGION_MINIMUM    0x1000U

// PL011 DR transmits bytes. FR.TXFF[5] means its transmit FIFO is full.
#define ARM64_UART_DATA             0x00U
#define ARM64_UART_FLAGS            0x18U
#define ARM64_UART_TX_FULL          (1U << 5)
#define ARM64_MMIO_REGISTER_SIZE    4U

// Console discovery must include FR, the highest register used by this port.
#define ARM64_UART_REGION_MINIMUM   (ARM64_UART_FLAGS + ARM64_MMIO_REGISTER_SIZE)

// The per-core IRQ dispatch stack stays allocated when a thread is destroyed.
// The smaller secondary stack is used only while that core enters shared startup.
#define ARM64_INTERRUPT_STACK_SIZE 32768U
#define ARM64_SECONDARY_STACK_SIZE 16384U

// CPU feature fields: AdvSIMD is a signed nibble. FPEN must permit both ELs.
#define ARM64_PFR0_SIMD_SHIFT       20U
#define ARM64_PFR0_SIMD_SIGN_BIT    8U
#define ARM64_CPACR_FP_MASK         ARM64_CPACR_FP_ENABLE
#define ARM64_SCTLR_MOPS_ENABLE     (1ULL << 33)

// AAPCS64 x18 is platform TLS, x29 is the frame pointer, x30 is the return
// address. A frame record is a saved frame pointer followed by a saved LR.
#define ARM64_REGISTER_TLS          18U
#define ARM64_REGISTER_FRAME        29U
#define ARM64_REGISTER_LR           30U
#define ARM64_FRAME_RECORD_SIZE     16U

// PSCI CPU_ON's 64-bit function ID starts a core at a physical entry address.
#define ARM64_PSCI_CPU_ON           0xc4000003ULL

// PSCI CPU_OFF's 32-bit function ID powers down the calling core. It takes no
// arguments and only returns when firmware refuses the request.
#define ARM64_PSCI_CPU_OFF          0x84000002ULL

// PSCI SYSTEM_OFF and SYSTEM_RESET turn the whole machine off or reset it.
// Both take no arguments and only return when firmware cannot do it.
#define ARM64_PSCI_SYSTEM_OFF       0x84000008ULL
#define ARM64_PSCI_SYSTEM_RESET     0x84000009ULL

// Preserve the 20 ms scheduler fallback and the matching initial 50 Hz timer.
#define ARM64_TIMER_DEFAULT_NS       20000000
#define ARM64_TIMER_INITIAL_HZ       50U
#define ARM64_NANOSECONDS_PER_SECOND 1000000000ULL

// CNTP_CTL_EL0.ENABLE[0]=1 and IMASK[1]=0 arm an unmasked physical timer.
#define ARM64_TIMER_ENABLE          1ULL

// The first 16 privileged TLS slots are reserved by the kernel's TLS ABI.
#define ARM64_TLS_RESERVED_SLOTS    16U

// How far a CPU has come in joining the kernel. The boot CPU and the starting
// CPU both change it, so a change away from Arm64CpuStartupWaiting must use
// compare-and-swap. Only one of the two CPUs can then decide the outcome.
// A CPU in NotStarted, TimedOut or Failed never runs kernel or user code.
enum Arm64CpuStartup {
    // Never released. Zero, so every unused slot starts in this state.
    Arm64CpuStartupNotStarted = 0,
    // Released by the boot CPU, which is still waiting for it to join.
    Arm64CpuStartupWaiting,
    // Entered the kernel in time and published its user CPU features.
    Arm64CpuStartupJoined,
    // The boot CPU stopped waiting. If the CPU arrives later, it turns
    // itself off instead of joining.
    Arm64CpuStartupTimedOut,
    // Firmware refused to start the CPU, or the CPU failed its own setup
    // and turned itself off.
    Arm64CpuStartupFailed
};

struct Arm64CpuLocal {
    uintptr_t                     Reserved[ARM64_TLS_RESERVED_SLOTS];
    uuid_t                        Id;
    uint64_t                      LastTimerTick;
    uint32_t                      InterruptToken;
    _Atomic(unsigned int)         UserCpuFeatures;
    uintptr_t                     InterruptStackTop;
    _Atomic(enum Arm64CpuStartup) Startup;
};

// Physical address range for one GIC hardware block, such as a redistributor.
struct Arm64GicRegion {
    uint64_t Base;
    uint64_t Length;
};

// The GIC programming interfaces the kernel drives. Version 2 uses the
// memory-mapped CPU interface, version 3 the ICC system registers. Firmware
// readers store one of these in Arm64GicDescription.Version. A GICv4 is
// stored as version 3, as the kernel only uses its GICv3 interface.
#define ARM64_GIC_VERSION_2 2U
#define ARM64_GIC_VERSION_3 3U

// Firmware-reported layout of the ARM Generic Interrupt Controller (GIC).
// Version is ARM64_GIC_VERSION_2 or ARM64_GIC_VERSION_3. Regions holds extra
// GICv3 blocks such as redistributors.
// ItsCount and ItsControllers hold any GICv3 ITS units listed in ACPI MADT,
// or zero and NULL on platforms without an ITS.
struct Arm64GicDescription {
    uint64_t               Distributor;
    uint64_t               CpuInterface;
    uint64_t               DistributorLength;
    uint64_t               CpuInterfaceLength;
    unsigned int           Version;
    unsigned int           RegionCount;
    struct Arm64GicRegion* Regions;
    unsigned int           ItsCount;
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
extern struct Arm64CpuLocal g_arm64CpuLocals[ARM64_CPU_COUNT];

/**
 * @brief Makes one PSCI firmware call through the platform's conduit.
 *
 * g_arm64Platform.PsciConduit must be VBOOT_PSCI_SMC or VBOOT_PSCI_HVC. The
 * call uses SMC for VBOOT_PSCI_SMC and HVC otherwise. Unused arguments should
 * be zero.
 *
 * @param function PSCI function ID, such as ARM64_PSCI_CPU_ON.
 * @param argument1 First function argument, placed in x1.
 * @param argument2 Second function argument, placed in x2.
 * @param argument3 Third function argument, placed in x3.
 * @return Signed PSCI status in x0. Zero means success.
 */
__EXTERN int64_t
Arm64PsciCall(
    _In_ uint64_t function,
    _In_ uint64_t argument1,
    _In_ uint64_t argument2,
    _In_ uint64_t argument3);

/**
 * @brief Provides the entry address of the kernel's exception vector table.
 *
 * Each CPU writes this address to VBAR_EL1 so exceptions enter the kernel's
 * assembly handlers. This symbol identifies a table of entry points, not a
 * normal C function to call. Install it before enabling interrupt delivery.
 */
__EXTERN void
Arm64Vectors(void);

/**
 * @brief Creates the initial memory mappings and enables translation and caches.
 *
 * Called on the boot CPU before shared kernel initialization uses atomic
 * operations. Maps the loader's usable memory inside the boot identity window
 * (below ARM64_BOOT_IDENTITY_LIMIT) at its physical addresses, and prepares a
 * separate table for shared kernel mappings. This gives RAM the
 * normal memory settings required by atomic operations.
 *
 * @param boot Loader-provided boot information containing the physical memory map.
 * @return OS_EOK on success, or an error if the CPU's page size is unsupported,
 *         the memory ranges cannot be mapped, or translation tables cannot be created.
 */
__EXTERN oserr_t
Arm64BootMemoryInitialize(
    _In_ struct VBoot* boot);

/**
 * What a page-aligned physical range holds, as Arm64GetRangeContent tells it.
 * The two users act on it like this:
 * - Arm64MapDevice maps the range as Device memory only for Arm64RangeNoRam.
 * - ArchAcpiGetMappingFlags maps the range only for Arm64RangeCachedRam
 *   (with cached settings) and Arm64RangeUncachedRam (with MAPPING_NOCACHE).
 */
enum Arm64RangeContent {
    // No page of the range is RAM. It may be device registers, or nothing.
    Arm64RangeNoRam,
    // Every page of the range is RAM that the kernel maps cached.
    Arm64RangeCachedRam,
    // Every page of the range is RAM that the kernel maps uncached. Only
    // device pool entries are mapped this way.
    Arm64RangeUncachedRam,
    // Anything else: a range that mixes these kinds, such as cached and
    // uncached RAM, a range that is only partly RAM, or a range that holds a
    // Device mapping.
    Arm64RangeOther
};

/**
 * @brief Tells what a page-aligned physical range holds.
 *
 * The answer comes from the system space page tables, for every page. The
 * boot map identity maps all RAM, so each page is looked up at the address
 * Arm64RamKernelAddress gives for it. A page with no mapping is not RAM, and
 * a mapped page is RAM with the cache setting of its mapping. The page tables
 * show the device pool as uncached, which the loader's memory map can't. A
 * page at or above ARM64_BOOT_IDENTITY_LIMIT is never RAM, and is not looked
 * up, as its address would be a user address. Memory initialization must have
 * completed. Takes the page table lock for each page. Lives in device.c,
 * next to Arm64MapDevice, so host tests can link it.
 *
 * @param physical   Physical start address. Must be page aligned.
 * @param length     Range size in bytes. Must be a nonzero multiple of the
 *                   page size, and physical + length must not overflow.
 * @param contentOut Receives what the range holds.
 * @return OS_EOK, OS_EINVALPARAMS for an empty, unaligned or overflowing
 *         range, or an error from reading the page tables. contentOut is not
 *         changed on failure.
 */
__EXTERN oserr_t
Arm64GetRangeContent(
    _In_  uint64_t                physical,
    _In_  uint64_t                length,
    _Out_ enum Arm64RangeContent* contentOut);

/**
 * @brief Sets up kernel-local storage and user CPU features for the current CPU.
 *
 * Installs this CPU's kernel-local pointer in TPIDR_EL1 and prepares its
 * interrupt-handling stack. Detects supported instructions, applies the
 * required execution controls, and then publishes the features user programs
 * may use. Call on each CPU before its interrupt or scheduling paths run.
 *
 * @param coreId Kernel-assigned ID of the current CPU, less than ARM64_CPU_COUNT.
 *               This selects its storage slot, not a hardware affinity value.
 */
__EXTERN void
Arm64InitializeLocal(
    _In_ unsigned int coreId);

/**
 * @brief Prepares the current CPU to receive interrupts from the GIC.
 *
 * Call on each CPU after mapping the GIC registers. Records routing state,
 * disables private device interrupts and clears pending requests. Sets priorities
 * and enables software interrupts and the CPU interface.
 *
 * @return OS_EOK when the interface is ready. If this fails, the CPU must not
 *         be marked as online or used as an IPI target.
 */
__EXTERN oserr_t
Arm64GicInitializeCore(void);

/**
 * @brief Starts the current CPU's physical timer for scheduling.
 *
 * Records the starting counter value, enables the timer's interrupt line for
 * this CPU, and schedules the first interrupt at the initial 50 Hz rate.
 * The CPU's local storage and interrupt interface must already be ready, and
 * the physical counter frequency must be known and nonzero.
 */
__EXTERN void
Arm64TimerInitializeCore(void);

/**
 * @brief Updates elapsed thread time and runs the scheduler.
 *
 * Requires an initialized timer, masked local IRQs and a recorded interrupt
 * context. Converts elapsed counter ticks to nanoseconds for the scheduler,
 * which may select another thread. Sets the next deadline, or disables the
 * timer when there is no work or wakeup deadline.
 *
 * @param preemptive Nonzero for timer preemption, zero for a yield or scheduling SGI.
 */
__EXTERN void
Arm64TimerAdvance(
    _In_ int preemptive);

/**
 * @brief Saves the current CPU's SIMD and floating-point state for a thread.
 *
 * Stores all 32 SIMD registers, followed by the floating-point control and
 * status registers (FPCR and FPSR). Used when switching away from a thread so
 * another thread can use these registers without losing the saved values.
 * The CPU must already allow kernel access to these registers.
 *
 * @param buffer Writable storage of at least ARM64_FP_STATE_SIZE bytes (528 bytes).
 *               The caller must keep the buffer until the state is restored.
 */
__EXTERN void
Arm64SaveFp(
    _Out_ void* buffer);

/**
 * @brief Restores a thread's SIMD and floating-point state on the current CPU.
 *
 * Loads all 32 SIMD registers and the floating-point control and status
 * registers using the layout written by Arm64SaveFp. Used before resuming a
 * thread so it sees its own register values rather than the previous thread's.
 * The CPU must already allow kernel access to these registers.
 *
 * @param buffer Readable storage of at least ARM64_FP_STATE_SIZE bytes (528 bytes),
 *               containing saved state or the zeroed state of a new thread.
 */
__EXTERN void
Arm64RestoreFp(
    _In_ const void* buffer);

#endif //!__VALI_AARCH64_PRIVATE_H__

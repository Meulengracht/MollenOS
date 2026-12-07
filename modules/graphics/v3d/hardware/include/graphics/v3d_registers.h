/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Registers of the V3D GPU that the hardware library and the module use. The
 * offsets and bits are the same on V3D 4.2 (BCM2711, Raspberry Pi 4) and V3D
 * 7.1 (BCM2712, Raspberry Pi 5) for everything defined here. What differs
 * between the two lives in the variant table (graphics/v3d_backend.h).
 *
 * The GPU has up to three register blocks, each mapped by the module:
 * - hub: identity, the hub interrupts and the MMU.
 * - core0: identity of the core, the core interrupts, the GPU caches, the two
 *   command list executors and the binner's memory.
 * - sms: power and reset states. Only V3D 7.1 has it.
 *
 * Offsets are in bytes from the start of their block. Every register is 32
 * bits wide.
 *
 * Interrupts, for the module's interrupt handler:
 * The hub and the core have the same six interrupt registers, each at the same
 * offset inside its block (V3D_INT_*). The handler runs in the kernel's
 * interrupt context and may only touch registers and signal an event. For
 * each block it uses, it must:
 * 1. Read V3D_INT_STATUS.
 * 2. Write the same value to V3D_INT_CLEAR. This acknowledges exactly the bits
 *    it read. A bit that is raised after the read stays set and raises the
 *    line again.
 * 3. Add the value to the word it keeps for that block (one word for the core,
 *    one for the hub) in the memory it shares with the module, and signal the
 *    event.
 * The module then hands both words to GraphicsV3dBackendInterrupt. The
 * library unmasks only the bits in V3D_CORE_INTERRUPTS and V3D_HUB_INTERRUPTS
 * and ignores every other bit, so the handler does not need to filter.
 * On V3D 4.2 one interrupt line serves both blocks, so the handler reads both.
 * On V3D 7.1 each block has its own line. The same handler can serve both
 * lines by reading both blocks.
 */
#ifndef __GRAPHICS_V3D_REGISTERS_H__
#define __GRAPHICS_V3D_REGISTERS_H__

// Identity registers. The library reads them once and passes them to the V3D
// extension unchanged.
// hub: UIF configuration. No fields that the library uses.
#define V3D_HUB_UIF_CONFIG 0x0004U
// hub: identity 1. Bits 3:0 hold the major version and bits 7:4 the minor
// version. Version 4.2 reads major 4 and minor 2.
#define V3D_HUB_IDENTITY1           0x000CU
#define V3D_HUB_IDENTITY1_MAJOR(v)  ((v) & 0xFU)
#define V3D_HUB_IDENTITY1_MINOR(v)  (((v) >> 4) & 0xFU)
// hub: identity 2 and 3. Passed on, not read by the library.
#define V3D_HUB_IDENTITY2 0x0010U
#define V3D_HUB_IDENTITY3 0x0014U
// core0: identity 0 to 2. Passed on, not read by the library.
#define V3D_CORE_IDENTITY0 0x0000U
#define V3D_CORE_IDENTITY1 0x0004U
#define V3D_CORE_IDENTITY2 0x0008U

// Interrupt registers, at the same offset in the hub and in core0.
// Raised interrupt bits. Bits of masked interrupts may also show here.
#define V3D_INT_STATUS       0x0050U
// Writing 1 raises a bit. The library never uses it.
#define V3D_INT_SET          0x0054U
// Writing 1 acknowledges (clears) a raised bit. Writing 0 changes nothing.
#define V3D_INT_CLEAR        0x0058U
// Which interrupts are masked. A set bit is masked.
#define V3D_INT_MASK_STATUS  0x005CU
// Writing 1 masks an interrupt.
#define V3D_INT_MASK_SET     0x0060U
// Writing 1 unmasks an interrupt.
#define V3D_INT_MASK_CLEAR   0x0064U

// Core interrupt bits.
// The render executor (thread 1) reached the end of its list.
#define V3D_CORE_INT_RENDER_DONE   (1U << 0)
// The binning executor (thread 0) reached the end of its list. From V3D 4.1
// on it is not raised while the binner waits for overflow memory.
#define V3D_CORE_INT_BINNING_DONE  (1U << 1)
// The binner needs more overflow memory. It is raised once, and the binner
// stops until it is given memory through V3D_PTB_OVERFLOW_ADDRESS and
// V3D_PTB_OVERFLOW_SIZE.
#define V3D_CORE_INT_OUT_OF_MEMORY (1U << 2)
// The core interrupts the library unmasks.
#define V3D_CORE_INTERRUPTS \
    (V3D_CORE_INT_RENDER_DONE | V3D_CORE_INT_BINNING_DONE | V3D_CORE_INT_OUT_OF_MEMORY)

// Hub interrupt bits. All three report an MMU fault, see V3D_MMU_CONTROL.
// An access went past the address cap.
#define V3D_HUB_INT_MMU_CAP_EXCEEDED  (1U << 3)
// An access used a page table entry without the valid bit.
#define V3D_HUB_INT_MMU_PAGE_INVALID  (1U << 4)
// A write used a page table entry without the write bit.
#define V3D_HUB_INT_MMU_WRITE_VIOLATION (1U << 5)
// The hub interrupts the library unmasks.
#define V3D_HUB_INTERRUPTS \
    (V3D_HUB_INT_MMU_CAP_EXCEEDED | V3D_HUB_INT_MMU_PAGE_INVALID | V3D_HUB_INT_MMU_WRITE_VIOLATION)

// hub: control of the MMU's own cache of page table entries.
#define V3D_MMU_CACHE_CONTROL          0x1000U
// Set to use the cache. The library keeps it set in every write.
#define V3D_MMU_CACHE_ENABLE           (1U << 0)
// Writing 1 starts a flush of the cache.
#define V3D_MMU_CACHE_FLUSH            (1U << 1)
// Reads 1 while the flush runs.
#define V3D_MMU_CACHE_FLUSHING         (1U << 2)

// hub: control and fault status of the MMU.
#define V3D_MMU_CONTROL                     0x1200U
#define V3D_MMU_CONTROL_ENABLE              (1U << 0)
// Writing 1 clears the translation buffer (TLB). Reads back in
// V3D_MMU_CONTROL_TLB_CLEARING while it runs.
#define V3D_MMU_CONTROL_TLB_CLEAR           (1U << 2)
#define V3D_MMU_CONTROL_TLB_CLEARING        (1U << 7)
// Write violations: raise the interrupt, stop the access, and the sticky
// status bit (cleared by writing it back as 1).
#define V3D_MMU_CONTROL_WRITE_INT           (1U << 10)
#define V3D_MMU_CONTROL_WRITE_ABORT         (1U << 11)
#define V3D_MMU_CONTROL_WRITE_VIOLATION     (1U << 12)
// Invalid page table entries: check them, raise the interrupt, stop the
// access, and the sticky status bit.
#define V3D_MMU_CONTROL_INVALID_ENABLE      (1U << 16)
#define V3D_MMU_CONTROL_INVALID_INT         (1U << 18)
#define V3D_MMU_CONTROL_INVALID_ABORT       (1U << 19)
#define V3D_MMU_CONTROL_PAGE_INVALID        (1U << 20)
// Accesses past the address cap: raise the interrupt, stop the access, and
// the sticky status bit.
#define V3D_MMU_CONTROL_CAP_INT             (1U << 25)
#define V3D_MMU_CONTROL_CAP_ABORT           (1U << 26)
#define V3D_MMU_CONTROL_CAP_EXCEEDED        (1U << 27)
// The value the library programs: the MMU on, and every fault checked,
// reported by interrupt and stopped.
#define V3D_MMU_CONTROL_SETUP (V3D_MMU_CONTROL_ENABLE |                                   \
    V3D_MMU_CONTROL_INVALID_ENABLE | V3D_MMU_CONTROL_INVALID_INT |                       \
    V3D_MMU_CONTROL_INVALID_ABORT | V3D_MMU_CONTROL_WRITE_INT |                          \
    V3D_MMU_CONTROL_WRITE_ABORT | V3D_MMU_CONTROL_CAP_INT | V3D_MMU_CONTROL_CAP_ABORT)
// The sticky fault status bits.
#define V3D_MMU_CONTROL_FAULTS \
    (V3D_MMU_CONTROL_WRITE_VIOLATION | V3D_MMU_CONTROL_PAGE_INVALID | V3D_MMU_CONTROL_CAP_EXCEEDED)

// hub: bus address of the page table, shifted right by 12 (a page number).
#define V3D_MMU_TABLE_BASE      0x1204U
// hub: which client of the MMU caused the last fault. The client number is in
// bits 31:5 (see V3D_MMU_FAULT_CLIENT_SHIFT).
#define V3D_MMU_FAULT_CLIENT       0x122CU
#define V3D_MMU_FAULT_CLIENT_SHIFT 5U
// hub: where accesses that fault are sent instead. Bits 30:0 hold the page
// number of the scratch page, and bit 31 turns the redirection on.
#define V3D_MMU_ILLEGAL_ADDRESS        0x1230U
#define V3D_MMU_ILLEGAL_ADDRESS_ENABLE (1U << 31)
// hub: the GPU address of the last fault, shifted right by (virtual width -
// 32) bits.
#define V3D_MMU_FAULT_ADDRESS   0x1234U
// hub: widths of the MMU. The bus address width is 30 plus bits 11:8, the
// GPU address width is 30 plus bits 7:4.
#define V3D_MMU_DEBUG_INFO              0x1238U
#define V3D_MMU_DEBUG_BUS_WIDTH(v)      (30U + (((v) >> 8) & 0xFU))
#define V3D_MMU_DEBUG_GPU_WIDTH(v)      (30U + (((v) >> 4) & 0xFU))

// One page table entry for each 4 KiB page of the 4 GiB GPU address space.
// Bits 23:0 hold the bus address shifted right by 12, so the bus address must
// be below 2^36. An entry of 0 is invalid.
#define V3D_PAGE_SIZE           0x1000U
#define V3D_PAGE_SHIFT          12U
#define V3D_PTE_FRAME_MASK      0x00FFFFFFU
#define V3D_PTE_VALID           (1U << 28)
#define V3D_PTE_WRITEABLE       (1U << 29)

// core0: control of the slice caches. The library writes
// V3D_SLICE_CACHE_FLUSH_ALL before each binning and each render start, which
// drops what those caches hold. No wait is needed.
#define V3D_CORE_SLICE_CACHE_CONTROL  0x0024U
#define V3D_SLICE_CACHE_FLUSH_ALL     0x0F0F0F0FU
// core0: control of the texture cache (L2T). Bit 0 starts a flush, and bits
// 2:1 select the mode, where 0 means flush. Written before each binning and
// each render start. No wait is needed.
#define V3D_CORE_L2T_CONTROL          0x0030U
#define V3D_L2T_FLUSH                 (1U << 0)
// core0: the range of GPU addresses an L2T flush covers. The library sets the
// whole address space after every power on.
#define V3D_CORE_L2T_FLUSH_START      0x0034U
#define V3D_CORE_L2T_FLUSH_END        0x0038U

// core0: error status of the core. The library logs it when it starts a
// reset. Its bits are not decoded.
#define V3D_CORE_ERROR_STATUS         0x0F20U

// core0: the two command list executors. Thread 0 bins and thread 1 renders.
// Current address of each thread. The hang check reads them.
#define V3D_CLE_BINNING_CURRENT       0x0110U
#define V3D_CLE_RENDER_CURRENT        0x0114U
// Return address of each thread. The hang check reads them.
#define V3D_CLE_BINNING_RETURN        0x0118U
#define V3D_CLE_RENDER_RETURN         0x011CU
// Binning: GPU address of the tile state array, with bit 1 set to use it.
#define V3D_CLE_BINNING_TILE_STATE    0x015CU
#define V3D_CLE_TILE_STATE_ENABLE     (1U << 1)
// Start of the list of each thread.
#define V3D_CLE_BINNING_START         0x0160U
#define V3D_CLE_RENDER_START          0x0164U
// End of the list of each thread. Writing it starts the thread.
#define V3D_CLE_BINNING_END           0x0168U
#define V3D_CLE_RENDER_END            0x016CU
// Binning: GPU address and size in bytes of the tile allocation memory.
#define V3D_CLE_BINNING_TILE_MEMORY      0x0170U
#define V3D_CLE_BINNING_TILE_MEMORY_SIZE 0x0174U

// core0: overflow memory of the binner. Write the address first and then the
// size. The size write hands the memory over. A size of 0 takes nothing.
#define V3D_PTB_OVERFLOW_ADDRESS      0x0308U
#define V3D_PTB_OVERFLOW_SIZE         0x030CU

// sms (V3D 7.1 only): power and reset control. Two control registers with the
// same layout: one for the reset path (REE) and one for the power path (TEE).
#define V3D_SMS_RESET_CONTROL         0x0000U
#define V3D_SMS_POWER_CONTROL         0x0400U
// Bits 3:0 report the state, and the reset path also takes a request there.
#define V3D_SMS_STATE(v)              ((v) & 0xFU)
// Writing 1 to the power path asks for power off.
#define V3D_SMS_POWER_OFF             (1U << 30)
// Writing 1 to the power path clears the power off state.
#define V3D_SMS_CLEAR_POWER_OFF       (1U << 29)
// The state value the library writes to the reset path to ask for a reset.
#define V3D_SMS_RESET_REQUEST         0x4U
// State values.
#define V3D_SMS_STATE_IDLE                     0x0U
#define V3D_SMS_STATE_ISOLATING_FOR_RESET      0xAU
#define V3D_SMS_STATE_RESETTING                0xBU
#define V3D_SMS_STATE_ISOLATING_FOR_POWER_OFF  0xCU
#define V3D_SMS_STATE_POWER_OFF                0xDU

#endif //!__GRAPHICS_V3D_REGISTERS_H__

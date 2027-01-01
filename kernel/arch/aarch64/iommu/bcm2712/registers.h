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
 * Broadcom BCM2712 IOMMU and cache unit register definitions.
 */

#ifndef __BCM2712_IOMMU_REGISTERS_H__
#define __BCM2712_IOMMU_REGISTERS_H__

#include <os/osdefs.h>

// Minimum register window lengths in bytes.
#define BCM2712_IOMMU_WINDOW_MIN 0x40U
#define BCM2712_CACHE_WINDOW_MIN 0x04U

// Unit register byte offsets.
#define BCM2712_REG_CTRL         0x00U
#define BCM2712_REG_PT_PA_BASE   0x04U
#define BCM2712_REG_HIT          0x08U
#define BCM2712_REG_MISS         0x0CU
#define BCM2712_REG_STALL        0x10U
#define BCM2712_REG_ADDR_CAP     0x14U
#define BCM2712_REG_SHOOT_DOWN   0x18U
#define BCM2712_REG_BYPASS_START 0x1CU
#define BCM2712_REG_BYPASS_END   0x20U
#define BCM2712_REG_MISC         0x24U
#define BCM2712_REG_ILLEGAL_ADR  0x30U
#define BCM2712_REG_VIO_ADDR     0x34U
#define BCM2712_REG_DEBUG_INFO   0x38U

// MMMU_CTRL bits.
#define BCM2712_CTRL_ENABLE                   (1U << 0)
#define BCM2712_CTRL_STATS_ENABLE             (1U << 1)
#define BCM2712_CTRL_TLB_CLEAR                (1U << 2)
#define BCM2712_CTRL_STATS_CLEAR              (1U << 3)
#define BCM2712_CTRL_TLB_CLEARING             (1U << 7)
#define BCM2712_CTRL_BYPASS                   (1U << 8)
#define BCM2712_CTRL_WRITE_VIOLATION_EX_EN    (1U << 9)
#define BCM2712_CTRL_WRITE_VIOLATION_INT_EN   (1U << 10)
#define BCM2712_CTRL_WRITE_VIOLATION_ABORT_EN (1U << 11)
#define BCM2712_CTRL_WRITE_VIOLATION          (1U << 12)
#define BCM2712_CTRL_PT_INVALID_EN            (1U << 16)
#define BCM2712_CTRL_PT_INVALID_EX_EN         (1U << 17)
#define BCM2712_CTRL_PT_INVALID_INT_EN        (1U << 18)
#define BCM2712_CTRL_PT_INVALID_ABORT_EN      (1U << 19)
#define BCM2712_CTRL_PT_INVALID               (1U << 20)
#define BCM2712_CTRL_CAP_EXCEEDED_EX_EN       (1U << 24)
#define BCM2712_CTRL_CAP_EXCEEDED_INT_EN      (1U << 25)
#define BCM2712_CTRL_CAP_EXCEEDED_ABORT_EN    (1U << 26)
#define BCM2712_CTRL_CAP_EXCEEDED             (1U << 27)

#define BCM2712_CTRL_STICKY_FAULTS \
    (BCM2712_CTRL_WRITE_VIOLATION | BCM2712_CTRL_PT_INVALID | BCM2712_CTRL_CAP_EXCEEDED)

#define BCM2712_CTRL_OPERATING \
    (BCM2712_CTRL_CAP_EXCEEDED_ABORT_EN | BCM2712_CTRL_PT_INVALID_ABORT_EN | \
     BCM2712_CTRL_PT_INVALID_EN | BCM2712_CTRL_WRITE_VIOLATION_ABORT_EN | \
     BCM2712_CTRL_STATS_ENABLE | BCM2712_CTRL_ENABLE)

#define BCM2712_CTRL_RESET \
    (BCM2712_CTRL_STICKY_FAULTS | BCM2712_CTRL_STATS_CLEAR)

// MMMU_ADDR_CAP bits. 4 GiB exclusive end encodes (0x100000000 >> 28) - 1 = 15.
#define BCM2712_ADDR_CAP_ENABLE (1U << 31)
#define BCM2712_ADDR_CAP_4G     (BCM2712_ADDR_CAP_ENABLE | 0x0FU)

// MMMU_SHOOT_DOWN bits. Shoot-downs act on 4-page groups aligned to 4.
#define BCM2712_SHOOT_DOWN_SHOOTING (1U << 31)
#define BCM2712_SHOOT_DOWN_SHOOT    (1U << 30)
#define BCM2712_SHOOT_DOWN_ALIGN    4U

// MMMU_MISC bits.
#define BCM2712_MISC_SINGLE_TABLE (1U << 31)

// MMMU_ILLEGAL_ADR bits.
#define BCM2712_ILLEGAL_ADR_ENABLE (1U << 31)

// MMMU_DEBUG_INFO fields.
#define BCM2712_DEBUG_VERSION(v)     ((v) & 0xFU)
#define BCM2712_DEBUG_VA_WIDTH(v)    (((v) >> 4) & 0xFU)
#define BCM2712_DEBUG_PA_WIDTH(v)    (((v) >> 8) & 0xFU)
#define BCM2712_DEBUG_BIG_SHIFT(v)   (((v) >> 12) & 0xFFU)
#define BCM2712_DEBUG_SUPER_SHIFT(v) (((v) >> 20) & 0xFFU)
#define BCM2712_DEBUG_BYPASS_4M      (1U << 28)
#define BCM2712_DEBUG_BYPASS         (1U << 29)

#define BCM2712_DEBUG_MIN_VERSION  4U
#define BCM2712_DEBUG_MIN_WIDTH    6U
#define BCM2712_DEBUG_PA_BIAS      30U
#define BCM2712_MAX_PA_BITS        37U
#define BCM2712_EXPECTED_BIG_SHIFT   4U
#define BCM2712_EXPECTED_SUPER_SHIFT 8U

// Shared cache controller (iommuc) register offsets and CTRL bits.
#define BCM2712_CACHE_REG_CTRL 0x00U
#define BCM2712_CACHE_ENABLE   (1U << 0)
#define BCM2712_CACHE_FLUSH    (1U << 1)
#define BCM2712_CACHE_FLUSHING (1U << 2)

// 32-bit two-level page table descriptor bits.
#define BCM2712_PTE_PPN_MASK   0x01FFFFFFU
#define BCM2712_PTE_VALID      (1U << 28)
#define BCM2712_PTE_WRITE      (1U << 29)
#define BCM2712_PTE_SIZE_SHIFT 30U
#define BCM2712_PTE_SIZE_MASK  (3U << BCM2712_PTE_SIZE_SHIFT)
#define BCM2712_PTE_SIZE_4K    (0U << BCM2712_PTE_SIZE_SHIFT)
#define BCM2712_PTE_SIZE_BIG   (1U << BCM2712_PTE_SIZE_SHIFT)
#define BCM2712_PTE_SIZE_SUPER (2U << BCM2712_PTE_SIZE_SHIFT)
#define BCM2712_PTE_SIZE_HUGE  (3U << BCM2712_PTE_SIZE_SHIFT)

// 4 GiB translated window size and the required alignment of dma-iova-offset.
#define BCM2712_IOMMU_WINDOW_SIZE       (4ULL * 1024ULL * 1024ULL * 1024ULL)
#define BCM2712_IOMMU_IOVA_OFFSET_ALIGN BCM2712_IOMMU_WINDOW_SIZE

// 4 GiB translated window starting at device address 0.
#define BCM2712_IOMMU_ADDRESS_LIMIT 0xFFFFFFFFULL

// Range threshold in bytes where invalidation switches from SHOOT_DOWN to full TLB_CLEAR.
#define BCM2712_IOMMU_SHOOT_DOWN_THRESHOLD (1024ULL * 1024ULL)

// Largest physical page sizes handled as TLB hints.
#define BCM2712_PAGE_SIZE_64K (64ULL * 1024ULL)
#define BCM2712_PAGE_SIZE_1M  (1024ULL * 1024ULL)
#define BCM2712_PAGE_SIZE_4M  (4ULL * 1024ULL * 1024ULL)

// Table pool sizing: 1024 L2 tables plus root, blocking table, default page and spare.
#define BCM2712_IOMMU_POOL_PAGES 1028U

#endif //!__BCM2712_IOMMU_REGISTERS_H__

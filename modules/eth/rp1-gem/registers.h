/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * Cadence GEM register map and register access, for the GEM inside RP1.
 * Offsets are in bytes from the start of the register window, and every
 * register is 32 bits wide. Names and values follow the Raspberry Pi Linux
 * driver (drivers/net/ethernet/cadence/macb.h, branch rpi-6.18.y).
 */

#ifndef __RP1_GEM_REGISTERS_H__
#define __RP1_GEM_REGISTERS_H__

#include <ddk/io.h>
#include <os/barrier.h>

#define RP1_GEM_REGISTER_SIZE        4U
// The register window must be at least this large to reach every register below.
#define RP1_GEM_REGISTER_WINDOW_SIZE 0x4000U

// Network control (NCR). RE and TE switch the receiver and transmitter on.
// MPE switches the MDIO management port on. CLRSTAT clears the statistics
// counters. TSTART starts transmission from the TX ring, and THALT asks the
// transmitter to stop after the frame it is sending.
#define RP1_GEM_NCR         0x000U
#define RP1_GEM_NCR_RE      (1U << 2)
#define RP1_GEM_NCR_TE      (1U << 3)
#define RP1_GEM_NCR_MPE     (1U << 4)
#define RP1_GEM_NCR_CLRSTAT (1U << 5)
#define RP1_GEM_NCR_TSTART  (1U << 9)
#define RP1_GEM_NCR_THALT   (1U << 10)

// Network configuration (NCFGR). SPD selects 100 Mbit/s and GBE 1000 Mbit/s.
// Neither selects 10 Mbit/s. FD selects full duplex. RBOF is how many bytes
// into an RX buffer the GEM starts writing a frame. DRFCS removes the frame
// check sequence (CRC) from received frames. CLK is the MDC clock divider and
// DBW the width of the internal data bus.
#define RP1_GEM_NCFGR          0x004U
#define RP1_GEM_NCFGR_SPD      (1U << 0)
#define RP1_GEM_NCFGR_FD       (1U << 1)
#define RP1_GEM_NCFGR_GBE      (1U << 10)
#define RP1_GEM_NCFGR_RBOF_SHIFT 14U
#define RP1_GEM_NCFGR_DRFCS    (1U << 17)
#define RP1_GEM_NCFGR_CLK_SHIFT 18U
#define RP1_GEM_NCFGR_CLK_MASK 0x7U
#define RP1_GEM_NCFGR_DBW_SHIFT 21U
#define RP1_GEM_NCFGR_DBW_MASK 0x3U
#define RP1_GEM_NCFGR_LINK_MODE \
    (RP1_GEM_NCFGR_SPD | RP1_GEM_NCFGR_FD | RP1_GEM_NCFGR_GBE)

// Data bus width values for NCFGR.DBW.
#define RP1_GEM_DBW_32  0U
#define RP1_GEM_DBW_64  1U
#define RP1_GEM_DBW_128 2U

// MDC clock divider values for NCFGR.CLK. The value names the number pclk is
// divided by.
#define RP1_GEM_MDC_DIV8   0U
#define RP1_GEM_MDC_DIV16  1U
#define RP1_GEM_MDC_DIV32  2U
#define RP1_GEM_MDC_DIV48  3U
#define RP1_GEM_MDC_DIV64  4U
#define RP1_GEM_MDC_DIV96  5U
#define RP1_GEM_MDC_DIV128 6U
#define RP1_GEM_MDC_DIV224 7U

// Network status (NSR). IDLE is set while no MDIO transaction is running.
#define RP1_GEM_NSR      0x008U
#define RP1_GEM_NSR_IDLE (1U << 2)

// User I/O (USRIO). The RGMII bit selects the RGMII interface to the PHY.
#define RP1_GEM_USRIO       0x00CU
#define RP1_GEM_USRIO_RGMII (1U << 0)

// DMA configuration (DMACFG). FBLDO is the AXI burst length in beats.
// ENDIA_DESC and ENDIA_PKT swap the byte order of descriptors and frame data,
// which a little-endian CPU must leave off. RXBMS and TXPBMS select how much of
// the internal packet memory each direction uses. TXCOEN asks the GEM to fill
// in checksums of frames it sends. RXBS is the size of every RX buffer of
// queue 0, in RP1_GEM_RX_BUFFER_UNIT bytes. RXEXT and TXEXT add timestamp words
// to the descriptors. ADDR64 selects 16-byte descriptors with a 64-bit
// buffer address.
#define RP1_GEM_DMACFG              0x010U
#define RP1_GEM_DMACFG_FBLDO_MASK   0x1FU
#define RP1_GEM_DMACFG_ENDIA_DESC   (1U << 6)
#define RP1_GEM_DMACFG_ENDIA_PKT    (1U << 7)
#define RP1_GEM_DMACFG_RXBMS_FULL   (3U << 8)
#define RP1_GEM_DMACFG_TXPBMS       (1U << 10)
#define RP1_GEM_DMACFG_TXCOEN       (1U << 11)
#define RP1_GEM_DMACFG_RXBS_SHIFT   16U
#define RP1_GEM_DMACFG_RXBS_MASK    (0xFFU << RP1_GEM_DMACFG_RXBS_SHIFT)
#define RP1_GEM_DMACFG_RXEXT        (1U << 28)
#define RP1_GEM_DMACFG_TXEXT        (1U << 29)
#define RP1_GEM_DMACFG_ADDR64       (1U << 30)

// AXI burst length the Linux driver uses for RP1 (dma_burst_length), in beats.
#define RP1_GEM_DMA_BURST_LENGTH    16U

// RXBS counts RX buffer bytes in units of this size.
#define RP1_GEM_RX_BUFFER_UNIT      64U

// Transmit status (TSR). TGO is set while the transmitter is sending. RLE
// reports too many retries, BEX a frame corrupted by a bus error, and UND an
// underrun. Writing ones clears the status bits.
#define RP1_GEM_TSR     0x014U
#define RP1_GEM_TSR_RLE (1U << 2)
#define RP1_GEM_TSR_TGO (1U << 3)
#define RP1_GEM_TSR_BEX (1U << 4)
#define RP1_GEM_TSR_UND (1U << 6)
#define RP1_GEM_TSR_ERRORS (RP1_GEM_TSR_RLE | RP1_GEM_TSR_BEX | RP1_GEM_TSR_UND)

// Queue 0 ring base addresses, low 32 bits. The RX pointer may only be written
// while the receiver is off, and the TX pointer while the transmitter is off.
// While the transmitter runs, TBQP reads back the descriptor it is at.
#define RP1_GEM_RBQP 0x018U
#define RP1_GEM_TBQP 0x01CU

// Receive status (RSR). BNA is set when a frame found no free RX descriptor,
// and OVR when the receiver lost a frame to an overrun. Writing ones clears
// the status bits.
#define RP1_GEM_RSR     0x020U
#define RP1_GEM_RSR_BNA (1U << 0)
#define RP1_GEM_RSR_OVR (1U << 2)

// Interrupts of queue 0. ISR holds the causes that happened. Writing ones to
// IER enables those causes and writing ones to IDR disables them. IMR reads
// back the disabled causes. Every other queue has its own ISR and IDR, see
// RP1_GEM_QUEUE_ISR and RP1_GEM_QUEUE_IDR.
#define RP1_GEM_ISR 0x024U
#define RP1_GEM_IER 0x028U
#define RP1_GEM_IDR 0x02CU
#define RP1_GEM_IMR 0x030U

// Interrupt causes, the same bits in ISR, IER, IDR and IMR.
//   RCOMP: a frame was received.          RXUBR: no free RX descriptor.
//   TXUBR: the transmitter reached a used descriptor, which is the end of
//          the waiting frames, or a frame it was not told to start yet.
//   TUND:  a transmit underrun.           RLE:   too many retries.
//   TXERR: a transmit was corrupted.      TCOMP: a frame was sent.
//   ROVR:  a receive overrun.             HRESP: a DMA bus error.
#define RP1_GEM_INT_RCOMP (1U << 1)
#define RP1_GEM_INT_RXUBR (1U << 2)
#define RP1_GEM_INT_TXUBR (1U << 3)
#define RP1_GEM_INT_TUND  (1U << 4)
#define RP1_GEM_INT_RLE   (1U << 5)
#define RP1_GEM_INT_TXERR (1U << 6)
#define RP1_GEM_INT_TCOMP (1U << 7)
#define RP1_GEM_INT_ROVR  (1U << 10)
#define RP1_GEM_INT_HRESP (1U << 11)

// PHY maintenance (MAN). Writing it starts one MDIO transaction. A Clause 22
// frame has start bits 01, an operation (01 write, 10 read), the PHY address,
// the register number, turnaround bits 10 and 16 bits of data. After a read,
// the data field holds the value from the PHY.
#define RP1_GEM_MAN                0x034U
#define RP1_GEM_MAN_DATA_MASK      0xFFFFU
#define RP1_GEM_MAN_CODE           (2U << 16)
#define RP1_GEM_MAN_REGISTER_SHIFT 18U
#define RP1_GEM_MAN_PHY_SHIFT      23U
#define RP1_GEM_MAN_WRITE          (1U << 28)
#define RP1_GEM_MAN_READ           (2U << 28)
#define RP1_GEM_MAN_CLAUSE22       (1U << 30)

// AXI maximum pipeline (AMP). How many AXI reads (AR2R) and writes (AW2W) the
// DMA may have open at once, and whether write data waits on the AW2B channel.
#define RP1_GEM_AMP                0x054U
#define RP1_GEM_AMP_AR2R_MASK      0xFFU
#define RP1_GEM_AMP_AW2W_SHIFT     8U
#define RP1_GEM_AMP_AW2W_MASK      (0xFFU << RP1_GEM_AMP_AW2W_SHIFT)
#define RP1_GEM_AMP_AW2B_FILL      (1U << 16)

// Interrupt moderation (INTMOD). After a cause has fired, the GEM waits this
// long before it raises the same direction again, so a burst of frames shares
// one interrupt. Each field counts steps of RP1_GEM_INTMOD_STEP_NS. Zero turns
// moderation off.
#define RP1_GEM_INTMOD          0x05CU
#define RP1_GEM_INTMOD_RX_MASK  0xFFU
#define RP1_GEM_INTMOD_TX_SHIFT 16U
#define RP1_GEM_INTMOD_STEP_NS  800U

// Specific address 1, the station (MAC) address. SA1B holds bytes 0 to 3 with
// byte 0 in bits 7:0. SA1T holds bytes 4 and 5 with byte 4 in bits 7:0. The
// address takes effect when SA1T is written.
#define RP1_GEM_SA1B 0x088U
#define RP1_GEM_SA1T 0x08CU

// Module identity (MID). IDNUM is 2 or higher for a GEM. Lower numbers are
// the older MACB, which this driver does not support.
#define RP1_GEM_MID             0x0FCU
#define RP1_GEM_MID_IDNUM_SHIFT 16U
#define RP1_GEM_MID_IDNUM_MASK  0xFFFU
#define RP1_GEM_MID_IDNUM_GEM   2U

// Design configuration 1 (DCFG1). IRQCOR set means reading ISR clears it.
// Clear means ISR is cleared by writing ones. DBWDEF is the data bus width
// the GEM was built with: 1 for 32 bits, 2 for 64 bits and 4 for 128 bits.
#define RP1_GEM_DCFG1              0x280U
#define RP1_GEM_DCFG1_IRQCOR       (1U << 23)
#define RP1_GEM_DCFG1_DBWDEF_SHIFT 25U
#define RP1_GEM_DCFG1_DBWDEF_MASK  0x7U
#define RP1_GEM_DCFG1_DBWDEF_64    2U
#define RP1_GEM_DCFG1_DBWDEF_128   4U

// Design configuration 6 (DCFG6). Bits 7:0 mark the queues that exist beyond
// queue 0, which always exists. DAW64 is set when the DMA supports 64-bit
// addresses.
#define RP1_GEM_DCFG6            0x294U
#define RP1_GEM_DCFG6_QUEUE_MASK 0xFFU
#define RP1_GEM_DCFG6_DAW64      (1U << 23)

// Highest number of queues the queue mask can describe, including queue 0.
#define RP1_GEM_MAX_QUEUES 8U

// Interrupt status and disable registers, and ring base addresses, of queue 1
// and up. queue is the queue number, from 1 through RP1_GEM_MAX_QUEUES - 1.
#define RP1_GEM_QUEUE_ISR(queue)  (0x400U + 4U * ((queue) - 1U))
#define RP1_GEM_QUEUE_TBQP(queue) (0x440U + 4U * ((queue) - 1U))
#define RP1_GEM_QUEUE_RBQP(queue) (0x480U + 4U * ((queue) - 1U))
#define RP1_GEM_QUEUE_IDR(queue)  (0x620U + 4U * ((queue) - 1U))

// Upper 32 bits of the TX and RX ring base addresses. There is one of each for
// all queues, so every TX ring must sit in the same 4 GiB, and so must every
// RX ring.
#define RP1_GEM_TBQPH 0x4C8U
#define RP1_GEM_RBQPH 0x4D4U

// Descriptor words with ADDR64 set and no timestamp words: 16 bytes each.
//   Address:     buffer address bits 31:0. In an RX descriptor, bits 1:0 hold
//                USED and WRAP, so an RX buffer must start on a 4-byte boundary.
//   Control:     length and flags (below).
//   AddressHigh: buffer address bits 63:32.
// RX USED is set by the GEM once it has written a frame, and cleared by the
// driver to give the buffer back. RX WRAP marks the last descriptor.
#define RP1_GEM_DESCRIPTOR_SIZE   16U
#define RP1_GEM_RX_USED           (1U << 0)
#define RP1_GEM_RX_WRAP           (1U << 1)
#define RP1_GEM_RX_ADDRESS_MASK   (~3U)
// RX Control: frame length (without the CRC, since DRFCS is set), and the
// start and end of frame flags. A frame that fits one buffer has both.
#define RP1_GEM_RX_LENGTH_MASK    0xFFFU
#define RP1_GEM_RX_START_OF_FRAME (1U << 14)
#define RP1_GEM_RX_END_OF_FRAME   (1U << 15)
// TX Control: frame length, LAST on the last buffer of a frame, the error
// bits the GEM writes back, WRAP on the last descriptor, and USED. The driver
// clears USED to hand a frame to the GEM, and the GEM sets it again once the
// frame is sent. A descriptor with USED set stops the transmitter.
#define RP1_GEM_TX_LENGTH_MASK    0x3FFFU
#define RP1_GEM_TX_LAST           (1U << 15)
#define RP1_GEM_TX_EXHAUSTED      (1U << 27)
#define RP1_GEM_TX_UNDERRUN       (1U << 28)
#define RP1_GEM_TX_ERROR          (1U << 29)
#define RP1_GEM_TX_WRAP           (1U << 30)
#define RP1_GEM_TX_USED           (1U << 31)
#define RP1_GEM_TX_ERRORS         (RP1_GEM_TX_EXHAUSTED | RP1_GEM_TX_UNDERRUN | RP1_GEM_TX_ERROR)

// Value that selects every bit of an interrupt or status register.
#define RP1_GEM_ALL_BITS UINT32_MAX

/**
 * @brief Read a 32-bit GEM register. Memory barriers keep the access in order
 * with the accesses around it.
 * @param registers Mapped GEM window.
 * @param offset Byte offset of the register inside the window. Must be 4-byte aligned.
 * @return Register contents.
 */
static inline uint32_t
Rp1GemRegisterRead(
    _In_ DeviceIo_t* registers,
    _In_ size_t      offset)
{
    uint32_t value;

    mb();
    value = (uint32_t)DeviceIoRead(registers, offset, RP1_GEM_REGISTER_SIZE);
    mb();
    return value;
}

/**
 * @brief Write a 32-bit GEM register. Memory barriers keep the access in order
 * with the accesses around it.
 * The GEM sits behind PCIe, where writes are posted: the write can still be
 * on its way when this returns. Read a register of the GEM afterwards when
 * the write must have reached it.
 * @param registers Mapped GEM window.
 * @param offset Byte offset of the register inside the window. Must be 4-byte aligned.
 * @param value Value to write.
 * @return Register access status. The hardware may have changed even if this fails.
 */
static inline oserr_t
Rp1GemRegisterWrite(
    _In_ DeviceIo_t* registers,
    _In_ size_t      offset,
    _In_ uint32_t    value)
{
    oserr_t status;

    mb();
    status = DeviceIoWrite(registers, offset, value, RP1_GEM_REGISTER_SIZE);
    mb();
    return status;
}

#endif //!__RP1_GEM_REGISTERS_H__

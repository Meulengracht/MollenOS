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
 * Register map and register access of the Intel gigabit controllers this
 * driver supports. Offsets are in bytes from the start of BAR0, and every
 * register is 32 bits wide. Names and values were checked against Linux 6.12
 * (drivers/net/ethernet/intel/e1000e, regs.h, defines.h and hw.h). The legacy
 * receive descriptor is only in the e1000 driver there (e1000/e1000_hw.h).
 * RXCSUM.IPOFL is from the developer's manual of the 8254x family, which has the
 * same register.
 */

#ifndef __E1000E_REGISTERS_H__
#define __E1000E_REGISTERS_H__

#include <ddk/io.h>
#include <os/barrier.h>

#define E1000E_REGISTER_SIZE        4U
// BAR0 is a 128 KiB memory window that holds every register.
#define E1000E_REGISTER_WINDOW_SIZE 0x20000U

// Device control (CTRL). MASTER_DISABLE asks the card to start no new DMA.
// SLU ("set link up") lets the MAC use the link that the PHY reports. FRCSPD
// and FRCDPX force the speed and the duplex mode instead of taking them from
// the PHY. BIT29 has no public name (see the chip fixes in family-82574.c). RST
// resets the MAC and clears itself. RFCE and TFCE turn on receiving and
// sending of pause frames.
// The rest is for the PCH family. LANPHYPC is the pin that switches the power of
// the PHY chip. OVERRIDE lets the driver set it, to the level in VALUE. MEHE
// makes the card act on errors in its own memory. PHY_RST resets the PHY for as
// long as it is set. Together with RST it clears itself.
#define E1000E_CTRL                   0x0000U
#define E1000E_CTRL_MASTER_DISABLE    (1U << 2)
#define E1000E_CTRL_SLU               (1U << 6)
#define E1000E_CTRL_FRCSPD            (1U << 11)
#define E1000E_CTRL_FRCDPX            (1U << 12)
#define E1000E_CTRL_LANPHYPC_OVERRIDE (1U << 16)
#define E1000E_CTRL_LANPHYPC_VALUE    (1U << 17)
#define E1000E_CTRL_MEHE              (1U << 19)
#define E1000E_CTRL_RST               (1U << 26)
#define E1000E_CTRL_RFCE              (1U << 27)
#define E1000E_CTRL_TFCE              (1U << 28)
#define E1000E_CTRL_BIT29             (1U << 29)
#define E1000E_CTRL_PHY_RST           (1U << 31)

// Device status (STATUS). FD is set for full duplex and LU while the link is
// up. The speed field holds 0 for 10 Mbit/s, 1 for 100 Mbit/s, and 2 or 3 for
// 1000 Mbit/s. MASTER_ENABLE stays set until the card has no DMA request left
// after CTRL.MASTER_DISABLE was set.
// The rest is for the PCH family. LAN_INIT_DONE is set once the PHY has its
// settings after a reset, and PHYRA says that the PHY was reset. The driver
// clears both. PCIM_STATE is set while the card cannot do DMA, because the ME
// has put it into a power saving state.
#define E1000E_STATUS               0x0008U
#define E1000E_STATUS_FD            (1U << 0)
#define E1000E_STATUS_LU            (1U << 1)
#define E1000E_STATUS_SPEED_100     (1U << 6)
#define E1000E_STATUS_SPEED_1000    (1U << 7)
#define E1000E_STATUS_LAN_INIT_DONE (1U << 9)
#define E1000E_STATUS_PHYRA         (1U << 10)
#define E1000E_STATUS_MASTER_ENABLE (1U << 19)
#define E1000E_STATUS_PCIM_STATE    (1U << 30)

// NVM control (EECD). The NVM is the card's small memory with its factory
// settings. AUTO_RD is set once the card has loaded them after a reset. The PCH
// family has another register at this offset (FEXTNVM6).
#define E1000E_EECD         0x0010U
#define E1000E_EECD_AUTO_RD (1U << 9)

// Extended device control (CTRL_EXT). BIT22 and BIT23 have no public name (see
// the chip fixes of the families). DRV_LOAD tells the card's firmware that a
// driver runs the card.
// The rest is for the PCH family. LPCD is set when the PHY has finished a power
// cycle. FORCE_SMBUS makes the MAC talk to the PHY over the slow SMBus wires
// instead of PCIe. RO_DIS turns relaxed ordering of DMA off. PHYPDEN lets the
// PHY save power while the card is in its lowest power state.
#define E1000E_CTRL_EXT             0x0018U
#define E1000E_CTRL_EXT_LPCD        (1U << 2)
#define E1000E_CTRL_EXT_FORCE_SMBUS (1U << 11)
#define E1000E_CTRL_EXT_RO_DIS      (1U << 17)
#define E1000E_CTRL_EXT_PHYPDEN     (1U << 20)
#define E1000E_CTRL_EXT_BIT22       (1U << 22)
#define E1000E_CTRL_EXT_BIT23       (1U << 23)
#define E1000E_CTRL_EXT_DRV_LOAD    (1U << 28)

// PHY access (MDIC). Writing it starts one MDIO transaction. READY is set
// when the transaction has ended, and ERROR when it failed. After a read the
// data field holds the value from the PHY.
#define E1000E_MDIC                0x0020U
#define E1000E_MDIC_DATA_MASK      0xFFFFU
#define E1000E_MDIC_REGISTER_SHIFT 16U
#define E1000E_MDIC_REGISTER_MASK  (0x1FU << E1000E_MDIC_REGISTER_SHIFT)
#define E1000E_MDIC_PHY_SHIFT      21U
#define E1000E_MDIC_WRITE          (1U << 26)
#define E1000E_MDIC_READ           (1U << 27)
#define E1000E_MDIC_READY          (1U << 28)
#define E1000E_MDIC_ERROR          (1U << 30)

// Interrupt causes (ICR). Reading it returns the causes that happened and
// clears them. The causes are recorded while they are disabled too.
//   TXDW:         the card has finished a sent frame.
//   LSC:          the link went up or down.
//   RXSEQ:        a receive error on the wire (a sequence error).
//   RXDMT0:       the RX ring has few free descriptors left.
//   RXO:          a received frame was lost, as the card had no room for it.
//   RXT0:         the card has written a received frame to memory.
//   ECCER:        the card found an error in its own memory that it could not
//                 correct. Only the PCH family has this cause.
//   INT_ASSERTED: the card has raised its interrupt.
#define E1000E_ICR              0x00C0U
#define E1000E_ICR_TXDW         (1U << 0)
#define E1000E_ICR_LSC          (1U << 2)
#define E1000E_ICR_RXSEQ        (1U << 3)
#define E1000E_ICR_RXDMT0       (1U << 4)
#define E1000E_ICR_RXO          (1U << 6)
#define E1000E_ICR_RXT0         (1U << 7)
#define E1000E_ICR_ECCER        (1U << 22)
#define E1000E_ICR_INT_ASSERTED (1U << 31)

// Shortest time between two interrupts (ITR), in steps of 256 ns. 195 steps
// are about 50 us, or 20000 interrupts per second. Linux starts with the same
// value.
#define E1000E_ITR       0x00C4U
#define E1000E_ITR_50_US 195U

// Writing ones to IMS enables those causes, and writing ones to IMC disables
// them. Only an enabled cause raises an interrupt. The bits are those of ICR.
#define E1000E_IMS 0x00D0U
#define E1000E_IMC 0x00D8U

// Receive control (RCTL). EN turns the receiver on. BAM accepts broadcast
// frames. SECRC keeps the 4-byte CRC out of the buffer. The driver leaves
// every other bit zero, which means: buffers of 2048 bytes, frames above 1522
// bytes and frames with errors are dropped, and there is no promiscuous mode.
#define E1000E_RCTL       0x0100U
#define E1000E_RCTL_EN    (1U << 1)
#define E1000E_RCTL_BAM   (1U << 15)
#define E1000E_RCTL_SECRC (1U << 26)

// Transmit control (TCTL). EN turns the transmitter on. PSP pads short frames.
// CT is how often a frame is sent again after a collision, and COLD is the time
// in which a collision can happen. Both only matter at half duplex, and hold
// the values Linux uses. RTLC sends a frame again after a late collision. MULR
// lets the card have several DMA requests for sending open at once. The driver
// only reads it.
#define E1000E_TCTL            0x0400U
#define E1000E_TCTL_EN         (1U << 1)
#define E1000E_TCTL_PSP        (1U << 3)
#define E1000E_TCTL_CT_MASK    (0xFFU << 4)
#define E1000E_TCTL_CT_15      (15U << 4)
#define E1000E_TCTL_COLD_MASK  (0x3FFU << 12)
#define E1000E_TCTL_COLD_63    (63U << 12)
#define E1000E_TCTL_RTLC       (1U << 24)
#define E1000E_TCTL_MULR       (1U << 28)

// Extended configuration control (EXTCNF_CTRL). SWFLAG is the software flag
// for PHY access. The card's firmware uses the PHY as well, and the flag
// only reads back as set when the driver may use it. GATE_PHY_CFG keeps the PCH
// family from writing PHY settings by itself.
#define E1000E_EXTCNF_CTRL              0x0F00U
#define E1000E_EXTCNF_CTRL_SWFLAG       (1U << 5)
#define E1000E_EXTCNF_CTRL_GATE_PHY_CFG (1U << 7)

// Receive ring of queue 0: the device address of the ring (low and high half),
// its length in bytes, and the head and tail positions. A position is the
// number of a descriptor. The card fills descriptors from the head up to, but
// not including, the tail.
#define E1000E_RDBAL 0x2800U
#define E1000E_RDBAH 0x2804U
#define E1000E_RDLEN 0x2808U
#define E1000E_RDH   0x2810U
#define E1000E_RDT   0x2818U

// Transmit ring of queue 0, with the same registers. The card sends the
// frames from the head up to, but not including, the tail.
#define E1000E_TDBAL 0x3800U
#define E1000E_TDBAH 0x3804U
#define E1000E_TDLEN 0x3808U
#define E1000E_TDH   0x3810U
#define E1000E_TDT   0x3818U

// Transmit descriptor control of queue 0 (TXDCTL) and queue 1 (TXDCTL1), and
// transmit arbitration of both queues (TARC0 and TARC1). WTHRESH_MASK covers the
// number of finished descriptors the card collects before it reports them.
// ONE_BY_ONE sets that number to one, counted in descriptors (bit 24), so each
// frame is reported at once. PTHRESH_MASK covers the number of descriptors below
// which the card reads more of them ahead, and PREFETCH_31 is the largest value
// Linux uses. COUNT_DESC and the numbered bits are for the chip fixes of the
// families.
#define E1000E_TXDCTL              0x3828U
#define E1000E_TXDCTL1             0x3928U
#define E1000E_TXDCTL_WTHRESH_MASK (0x3FU << 16)
#define E1000E_TXDCTL_ONE_BY_ONE   ((1U << 24) | (1U << 16))
#define E1000E_TXDCTL_COUNT_DESC   (1U << 22)
#define E1000E_TXDCTL_PTHRESH_MASK 0x3FU
#define E1000E_TXDCTL_PREFETCH_31  31U
#define E1000E_TARC0             0x3840U
#define E1000E_TARC0_BIT26       (1U << 26)
#define E1000E_TARC0_BITS_30_27  (0xFU << 27)
#define E1000E_TARC1             0x3940U

// Receive checksum control (RXCSUM). IPOFL makes the card check the header
// checksum of IPv4 frames, and TUOFL the TCP and UDP checksums. The results are
// in the receive descriptor. Every other bit stays zero.
#define E1000E_RXCSUM       0x5000U
#define E1000E_RXCSUM_IPOFL (1U << 8)
#define E1000E_RXCSUM_TUOFL (1U << 9)

// Multicast filter (MTA): registers with one bit for each group of multicast
// addresses. A zero bit drops the frames of its group. The family record says how
// many of these registers a chip has.
#define E1000E_MTA 0x5200U

// Station (MAC) address. RAL0 holds bytes 0 to 3 with byte 0 in bits 7:0.
// RAH0 holds bytes 4 and 5 with byte 4 in bits 7:0. VALID makes the card
// accept frames for this address.
#define E1000E_RAL0       0x5400U
#define E1000E_RAH0       0x5404U
#define E1000E_RAH0_VALID (1U << 31)

// PCI Express control (GCR and GCR2). The driver only changes bits that the
// chip fixes name (see the families). L1_WITHOUT_L0S lets the link enter
// the L1 power state without going through L0s first. With a NO_SNOOP bit clear,
// the DMA of that kind stays coherent with the CPU caches.
#define E1000E_GCR                0x5B00U
#define E1000E_GCR_NO_SNOOP_MASK  0x3FU
#define E1000E_GCR_BIT22          (1U << 22)
#define E1000E_GCR_L1_WITHOUT_L0S (1U << 27)
#define E1000E_GCR2               0x5B64U
#define E1000E_GCR2_BIT0          (1U << 0)

// The registers from here on are only used for the PCH family (family-pch.c and
// family-pch-phy.c). Names that start with FEXTNVM belong to a group of
// registers that the card fills from its NVM. Several of them have the offset of
// another register of the 82574L. Intel documents few of the bits. What is known
// is how Linux names and uses them.

// Strapping options (STRAP), set by pins of the mainboard: the SMBus address of
// the PHY, and the SMBus speed, where zero means that there is none.
#define E1000E_STRAP                     0x000CU
#define E1000E_STRAP_SMBUS_ADDRESS_MASK  (0x7FU << 17)
#define E1000E_STRAP_SMBUS_ADDRESS_SHIFT 17U
#define E1000E_STRAP_SMBUS_SPEED_MASK    (3U << 12)
#define E1000E_STRAP_SMBUS_SPEED_SHIFT   12U

// FEXTNVM6. REQ_PLL_CLK keeps a clock on at 1000 Mbit/s, and K1_ENTRY makes the
// link between MAC and PHY wait longer before it enters its power saving state
// K1. Both are for the I218. K1_OFF is a deeper form of K1.
#define E1000E_FEXTNVM6             0x0010U
#define E1000E_FEXTNVM6_REQ_PLL_CLK (1U << 8)
#define E1000E_FEXTNVM6_K1_ENTRY    (1U << 9)
#define E1000E_FEXTNVM6_K1_OFF      (1U << 31)

// FEXTNVM4. The low bits hold the length of the beacon that wakes the link
// between MAC and PHY.
#define E1000E_FEXTNVM4             0x0024U
#define E1000E_FEXTNVM4_BEACON_MASK 0x7U
#define E1000E_FEXTNVM4_BEACON_8_US 0x7U

// FEXTNVM. SW_CONFIG says that the driver has to write the PHY settings after a
// reset, because the card does not.
#define E1000E_FEXTNVM           0x0028U
#define E1000E_FEXTNVM_SW_CONFIG (1U << 27)

// Access to the registers of the link between MAC and PHY (KMRNCTRLSTA). A write
// holds the register number, the READ bit for a read, and the data.
#define E1000E_KMRNCTRLSTA              0x0034U
#define E1000E_KMRNCTRLSTA_NUMBER_SHIFT 16U
#define E1000E_KMRNCTRLSTA_READ         (1U << 21)
#define E1000E_KMRNCTRLSTA_DATA_MASK    0xFFFFU

// FEXTNVM3. The field is the time the card gives the PHY to load its settings
// after a power cycle.
#define E1000E_FEXTNVM3                0x003CU
#define E1000E_FEXTNVM3_PHY_TIME_MASK  (3U << 26)
#define E1000E_FEXTNVM3_PHY_TIME_50_MS (2U << 26)

// FEXTNVM7. SIDE_CLK_UNGATE is needed for INTx interrupts on the I219.
// DISABLE_SMB_PERST keeps the MAC on the SMBus after a PCIe reset, for the ultra
// low power state.
#define E1000E_FEXTNVM7                   0x00E4U
#define E1000E_FEXTNVM7_SIDE_CLK_UNGATE   (1U << 2)
#define E1000E_FEXTNVM7_DISABLE_SMB_PERST (1U << 5)

// Time between two frames on the wire (TIPG), in byte times.
#define E1000E_TIPG           0x0410U
#define E1000E_TIPG_IPGT_MASK 0x3FFU

// Settings of the PHY LEDs (LEDCTL). The driver only copies them to the PHY.
#define E1000E_LEDCTL 0x0E00U

// Size of the list of PHY settings in the NVM (EXTCNF_SIZE). Zero means that
// there is no list.
#define E1000E_EXTCNF_SIZE             0x0F08U
#define E1000E_EXTCNF_SIZE_LENGTH_MASK (0xFFU << 16)

// PHY power settings from the NVM (PHY_CTRL). D0A_LPLU asks for the lowest link
// speed, and GBE_DISABLE for a link without 1000 Mbit/s.
#define E1000E_PHY_CTRL             0x0F10U
#define E1000E_PHY_CTRL_D0A_LPLU    (1U << 1)
#define E1000E_PHY_CTRL_GBE_DISABLE (1U << 6)

// PCIEANACFG has the K1_OFF setting of the chip at the bit FEXTNVM6 has it.
#define E1000E_PCIEANACFG 0x0F18U

// IOSFPC. BIT16 keeps the first I219 from corrupting sent data.
#define E1000E_IOSFPC       0x0F28U
#define E1000E_IOSFPC_BIT16 (1U << 16)

// Split of the packet memory (PBA). The low half is the size of the receive part
// in KiB, and the rest is for sending.
#define E1000E_PBA       0x1000U
#define E1000E_PBA_RX_26 26U

// Error correction of the packet memory (PBECCSTS). The two counters hold the
// errors that were corrected and those that were not.
#define E1000E_PBECCSTS                   0x100CU
#define E1000E_PBECCSTS_CORRECTED_MASK    0xFFU
#define E1000E_PBECCSTS_UNCORRECTED_MASK  (0xFFU << 8)
#define E1000E_PBECCSTS_UNCORRECTED_SHIFT 8U
#define E1000E_PBECCSTS_ENABLE            (1U << 16)

// Receive descriptor control (RXDCTL). LOW_BITS are the thresholds that decide
// when the card reads descriptors ahead. FLUSH holds the values that make the
// card read a leftover descriptor: 31 descriptors ahead, a host threshold of one
// (bit 8), both counted in descriptors (bit 24).
#define E1000E_RXDCTL          0x2828U
#define E1000E_RXDCTL_LOW_BITS 0x3FFFU
#define E1000E_RXDCTL_FLUSH    ((1U << 24) | (1U << 8) | 31U)

// Reference current of the analog part of the link to the PHY (KABGTXD).
#define E1000E_KABGTXD      0x3004U
#define E1000E_KABGTXD_BIAS 0x00050000U

// Receive filter control (RFCTL). NFSW_DIS and NFSR_DIS turn the filter for NFS
// frames off. EXTEN selects a receive descriptor format that this driver does not
// use.
#define E1000E_RFCTL          0x5008U
#define E1000E_RFCTL_NFSW_DIS (1U << 6)
#define E1000E_RFCTL_NFSR_DIS (1U << 7)
#define E1000E_RFCTL_EXTEN    (1U << 15)

// Requests of the driver to the ME (H2ME). ULP asks for the ultra low power
// state of the PHY, and ENFORCE asks the ME to act on that bit now.
#define E1000E_H2ME         0x5B50U
#define E1000E_H2ME_ULP     (1U << 11)
#define E1000E_H2ME_ENFORCE (1U << 12)

// State of the ME (FWSM). PHY_RESET_OK is clear while the ME forbids a reset of
// the PHY. ULP_CFG_DONE is set while the PHY is in the ultra low power state the
// ME gave it. FW_VALID says that the ME is running.
#define E1000E_FWSM              0x5B54U
#define E1000E_FWSM_PHY_RESET_OK (1U << 6)
#define E1000E_FWSM_ULP_CFG_DONE (1U << 10)
#define E1000E_FWSM_FW_VALID     (1U << 15)

// FEXTNVM9. The two bits keep the clock of the chipset's internal bus on, which
// INTx interrupts need on the I219.
#define E1000E_FEXTNVM9             0x5BB4U
#define E1000E_FEXTNVM9_CLKGATE_DIS (1U << 11)
#define E1000E_FEXTNVM9_CLKREQ_DIS  (1U << 12)

// FEXTNVM11. DISABLE_MULR_FIX has to be set before the rings are emptied for a
// reset.
#define E1000E_FEXTNVM11                  0x5BBCU
#define E1000E_FEXTNVM11_DISABLE_MULR_FIX (1U << 13)

// FFLT_DBG. DMA_CLOCK_ON keeps the DMA clock running while the chipset saves
// power.
#define E1000E_FFLT_DBG              0x5F04U
#define E1000E_FFLT_DBG_DMA_CLOCK_ON (1U << 12)

// Value that selects every bit of a register. A read that returns it means
// that the card did not answer, as no register here has all bits set.
#define E1000E_ALL_BITS UINT32_MAX

// Transmit descriptor bits. Command holds the frame length in bits 15:0. EOP
// marks the last descriptor of a frame, which is every one that points at a
// frame. IFCS makes the card append the CRC, and RS makes it report the finished
// frame by setting DD in Status.
#define E1000E_TX_EOP  (1U << 24)
#define E1000E_TX_IFCS (1U << 25)
#define E1000E_TX_RS   (1U << 27)
#define E1000E_TX_DD   (1U << 0)

// A frame whose checksum the card fills in takes two descriptors. DEXT in
// Command marks both. The first is a context descriptor, which only says where
// the checksum goes. The second points at the frame. DATA in its Command tells
// it apart from a context descriptor, and TXSM in its Status asks for the
// checksum.
#define E1000E_TX_DATA (1U << 20)
#define E1000E_TX_DEXT (1U << 29)
#define E1000E_TX_TXSM (1U << 9)

// Context descriptor fields. The upper half of Address holds the frame offset
// of the first byte to sum (START) and the frame offset of the checksum field
// (FIELD). Both are one byte, so neither can be above FIELD_MAX. The zero in the
// 16 bits above them makes the sum run to the end of the frame. The lower half
// is for the IPv4 header checksum, which is not used. TCP in Command says that
// the frame is not UDP.
#define E1000E_CONTEXT_START_SHIFT 32U
#define E1000E_CONTEXT_FIELD_SHIFT 40U
#define E1000E_CONTEXT_FIELD_MAX   255U
#define E1000E_CONTEXT_TCP         (1U << 24)

// Receive descriptor bits. In Status, DD says that the card has filled the
// descriptor, and EOP that the frame ends in it. FRAME_ERRORS are the bits of
// Errors for a damaged frame: CRC (0), symbol (1), sequence (2), carrier
// extension (4) and data (7).
#define E1000E_RX_DD           (1U << 0)
#define E1000E_RX_EOP          (1U << 1)
#define E1000E_RX_FRAME_ERRORS 0x97U

// Checksum results in a receive descriptor. In Status, UDPCS and TCPCS say that
// the card checked the TCP or UDP checksum. TCPCS alone can stand for either.
// IXSM says that the checksum bits mean nothing for this frame.
// CHECKSUM_ERRORS are the bits of Errors for a wrong TCP or UDP checksum (5) and
// a wrong IPv4 header checksum (6).
#define E1000E_RX_IXSM            (1U << 2)
#define E1000E_RX_UDPCS           (1U << 4)
#define E1000E_RX_TCPCS           (1U << 5)
#define E1000E_RX_CHECKSUM_ERRORS 0x60U

/**
 * @brief One 16-byte transmit descriptor. The bits of Command choose between the
 * legacy format, a context descriptor, and a data descriptor that uses the
 * context (see E1000E_TX_DEXT). The fields are volatile, as the card changes
 * Status in memory by itself.
 */
typedef struct E1000eTransmitDescriptor {
    volatile uint64_t Address;
    volatile uint32_t Command;
    volatile uint32_t Status;
} E1000eTransmitDescriptor_t;

/**
 * @brief One receive descriptor in the legacy 16-byte format, which the card
 * uses after a reset (bit 15 of its RFCTL register selects another one). The
 * driver writes Address and clears Status, and the card writes every field but
 * Address. The fields are volatile, as the card changes them in memory by
 * itself.
 */
typedef struct E1000eReceiveDescriptor {
    volatile uint64_t Address;
    volatile uint16_t Length;
    volatile uint16_t Checksum;
    volatile uint8_t  Status;
    volatile uint8_t  Errors;
    volatile uint16_t Special;
} E1000eReceiveDescriptor_t;

_Static_assert(sizeof(E1000eTransmitDescriptor_t) == 16, "the card reads 16-byte transmit descriptors");
_Static_assert(sizeof(E1000eReceiveDescriptor_t) == 16, "the card reads 16-byte receive descriptors");

/**
 * @brief Read a 32-bit register. Memory barriers keep the access in order with
 * the accesses around it.
 * @param registers Mapped BAR0 window.
 * @param offset Byte offset of the register inside the window. Must be 4-byte aligned.
 * @return Register contents. All ones when the card does not answer.
 */
static inline uint32_t
E1000eRegisterRead(
    _In_ DeviceIo_t* registers,
    _In_ size_t      offset)
{
    uint32_t value;

    mb();
    value = (uint32_t)DeviceIoRead(registers, offset, E1000E_REGISTER_SIZE);
    mb();
    return value;
}

/**
 * @brief Write a 32-bit register. Memory barriers keep the access in order
 * with the accesses around it.
 * The card sits behind PCIe, where writes are posted: the write can still be
 * on its way when this returns. Read a register of the card afterwards when
 * the write must have reached it.
 * @param registers Mapped BAR0 window.
 * @param offset Byte offset of the register inside the window. Must be 4-byte aligned.
 * @param value Value to write.
 * @return Register access status.
 */
static inline oserr_t
E1000eRegisterWrite(
    _In_ DeviceIo_t* registers,
    _In_ size_t      offset,
    _In_ uint32_t    value)
{
    oserr_t status;

    mb();
    status = DeviceIoWrite(registers, offset, value, E1000E_REGISTER_SIZE);
    mb();
    return status;
}

#endif //!__E1000E_REGISTERS_H__

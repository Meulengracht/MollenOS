/**
 * MollenOS
 *
 * Copyright 2015, Philip Meulengracht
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

#ifndef __DEVICED_BUS_PCI_REGISTERS_H__
#define __DEVICED_BUS_PCI_REGISTERS_H__

#include <os/osdefs.h>

// Standard configuration space occupies the first 256 bytes, including the
// standard capability list. PCI Express extended capabilities use 0x100-0xFFF
// in the 4096-byte configuration space.
#define PCI_CONFIG_SPACE_SIZE                 256U
#define PCI_EXPRESS_CONFIG_SPACE_SIZE         4096U

// A bus has 32 device slots, and each device has up to 8 functions.
#define PCI_DEVICES_PER_BUS                   32
#define PCI_FUNCTIONS_PER_DEVICE              8

// A configuration read of the vendor ID returns all ones when no function
// answers at that bus, slot and function.
#define PCI_VENDOR_ID_NONE                    0xFFFFU

// Every byte below this offset belongs to the common command, BAR and routing registers.
#define PCI_STANDARD_HEADER_SIZE              0x40U

// PCI standard header offsets.
#define PCI_VENDOR_ID_OFFSET                  0x00U
#define PCI_DEVICE_ID_OFFSET                  0x02U
#define PCI_COMMAND_OFFSET                    0x04U
#define PCI_STATUS_OFFSET                     0x06U
#define PCI_REVISION_OFFSET                   0x08U
#define PCI_INTERFACE_OFFSET                  0x09U
#define PCI_SUBCLASS_OFFSET                   0x0AU
#define PCI_CLASS_OFFSET                      0x0BU
#define PCI_CACHE_LINE_SIZE_OFFSET            0x0CU
#define PCI_LATENCY_TIMER_OFFSET              0x0DU
#define PCI_HEADER_TYPE_OFFSET                0x0EU

// The header type is byte 2 of the 32-bit register that starts at
// PCI_CACHE_LINE_SIZE_OFFSET. Shift a 32-bit read of that register right by
// this many bits to get the header type in the low byte.
#define PCI_HEADER_TYPE_DWORD_SHIFT           16

// Bit 7 indicates a multifunction device. Bits 6-0 select the header layout.
// Layout 1 is a PCI-to-PCI bridge. Layout 2 is a CardBus bridge.
#define PCI_HEADER_TYPE_NORMAL                0x00U
#define PCI_HEADER_TYPE_BRIDGE                0x01U
#define PCI_HEADER_TYPE_CARDBUS               0x02U
#define PCI_HEADER_TYPE_MASK                  0x7FU
#define PCI_HEADER_TYPE_MULTIFUNCTION         0x80U

// Type 0 Header (Normal Device)
// 0x10 - 0x24 | Base Address Registers (BAR0 - BAR5)
// A device has six 32-bit BAR registers, starting at BAR0. A 64-bit memory BAR
// uses two neighbouring registers, and the second one holds address bits 63:32.
// A bridge has only the first two BAR registers. PCI_BAR_OFFSET gives the
// offset of BAR register index. Its result has the type of index.
#define PCI_BAR0_OFFSET                       0x10
#define PCI_BAR_REGISTER_SIZE                 4
#define PCI_BAR_OFFSET(index)                 (PCI_BAR0_OFFSET + (index) * PCI_BAR_REGISTER_SIZE)
#define PCI_BAR_COUNT                         6U
#define PCI_BRIDGE_BAR_COUNT                  2U
// A CardBus bridge has one BAR. The registers after it hold its bus numbers and
// windows.
#define PCI_CARDBUS_BAR_COUNT                 1U
// 0x28 | CardBus CIS Pointer
// 0x2C | Subsystem Vendor ID
// 0x2E | Subsystem ID
// 0x30 - 0x33 | Expansion ROM Base Address
// Bit 0 of an expansion ROM register lets the ROM answer. The ROM also needs the
// memory decoding of its function. A bridge has the register at another offset.
#define PCI_ROM_OFFSET                        0x30U
#define PCI_BRIDGE_ROM_OFFSET                 0x38U
#define PCI_ROM_ENABLE                        0x1U
#define PCI_CAPABILITY_POINTER_OFFSET         0x34U
#define PCI_INTERRUPT_LINE_OFFSET             0x3CU
#define PCI_INTERRUPT_PIN_OFFSET              0x3DU
// 0x3E | Min_Gnt: Burst period length the device expects.
// 0x3F | Max_Lat: Maximum latency the device can tolerate.

// Type 1 Header (PCI-to-PCI Bridge)
// 0x10 - 0x14 | Base Address Registers (BAR0 - BAR1): Memory/I/O base address registers for the bridge itself.
// 0x18 | Primary Bus Number: Bus number of the upstream bus.
// 0x19 | Secondary Bus Number: Bus number of the bus directly attached downstream.
// 0x1A | Subordinate Bus Number: Highest bus number behind the bridge.
// 0x1B | Secondary Latency Timer: Latency timer for the secondary bus.
// 0x1C | I/O Base: Bottom of the I/O address range for the secondary bus.
// 0x1D | I/O Limit: Top of the I/O address range for the secondary bus.
// 0x1E - 0x1F | Secondary Status: Status register for the secondary bus.
// 0x20 - 0x21 | Memory Base: Start of memory-mapped I/O range.
// 0x22 - 0x23 | Memory Limit: End of memory-mapped I/O range.
// 0x24 - 0x27 | Prefetchable Memory Base/Limit: Range for prefetchable memory.
// 0x28 - 0x2F | Prefetchable Base/Limit Upper 32 Bits: High bits for 64-bit prefetchable memory.
// 0x30 - 0x31 | I/O Base Upper 16 Bits: Upper 16 bits for extended I/O addressing.
// 0x32 - 0x33 | I/O Limit Upper 16 Bits: Upper 16 bits for extended I/O limit.
// 0x34 | Capabilities Pointer: Points to capability linked lists.
// 0x38 - 0x3B | Expansion ROM Base Address: Expansion ROM for the bridge.
// 0x3C | Interrupt Line / 0x3D | Interrupt Pin: Interrupt routing information.
// 0x3E - 0x3F | Bridge Control: Control flags for parity, SERR, secondary reset, and VGA/ISA routing.
#define PCI_BRIDGE_BUS_NUMBERS_OFFSET         0x18U
#define PCI_BRIDGE_IO_BASE_OFFSET             0x1CU
#define PCI_BRIDGE_MEMORY_BASE_OFFSET         0x20U
#define PCI_BRIDGE_PREFETCH_BASE_OFFSET       0x24U
#define PCI_BRIDGE_PREFETCH_BASE_UPPER_OFFSET 0x28U
#define PCI_BRIDGE_PREFETCH_LIMIT_UPPER_OFFSET 0x2CU
#define PCI_BRIDGE_IO_UPPER_OFFSET            0x30U

// A 32-bit read at PCI_BRIDGE_BUS_NUMBERS_OFFSET holds the primary bus number
// in bits 7:0, the secondary in bits 15:8, the subordinate in bits 23:16 and the
// secondary latency timer in bits 31:24. Shift right by these many bits to get
// each bus number in the low byte.
#define PCI_BRIDGE_PRIMARY_BUS_SHIFT          0
#define PCI_BRIDGE_SECONDARY_BUS_SHIFT        8
#define PCI_BRIDGE_SUBORDINATE_BUS_SHIFT      16
#define PCI_BRIDGE_BUS_NUMBER_MASK            0xFFU
#define PCI_BRIDGE_LATENCY_TIMER_MASK         0xFF000000U

// I/O window, read as one 16-bit value at PCI_BRIDGE_IO_BASE_OFFSET: the I/O
// base in the low byte and the I/O limit in the high byte. Bits 7:4 of each
// byte hold address bits 15:12, so the window covers whole 4 KiB blocks. Bits
// 3:0 of each byte give the addressing type: 0 for 16-bit and 1 for 32-bit. A
// 32-bit window keeps address bits 31:16 at PCI_BRIDGE_IO_UPPER_OFFSET: the
// base in the low 16 bits and the limit in the high 16 bits.
#define PCI_BRIDGE_IO_BASE_MASK               0x00F0U
#define PCI_BRIDGE_IO_BASE_SHIFT              8
#define PCI_BRIDGE_IO_LIMIT_MASK              0xF000U
#define PCI_BRIDGE_IO_LIMIT_LOW_BITS          0x0FFFU
#define PCI_BRIDGE_IO_TYPE_MASK               0x0F0FU
#define PCI_BRIDGE_IO_TYPE_32BIT              0x0101U
#define PCI_BRIDGE_IO_UPPER_BASE_MASK         0x0000FFFFU
#define PCI_BRIDGE_IO_UPPER_LIMIT_MASK        0xFFFF0000U
#define PCI_BRIDGE_IO_UPPER_SHIFT             16
// A base of 0xF0 and a limit of 0x00 puts the base above the limit, which
// turns the I/O window off.
#define PCI_BRIDGE_IO_WINDOW_OFF              0x00F0U

// Memory and prefetchable memory windows, each read as one 32-bit value: the
// base in the low 16 bits and the limit in the high 16 bits. Bits 15:4 of each
// half hold address bits 31:20, so a window covers whole 1 MiB blocks. Bits 3:0
// of each half give the addressing type of the prefetchable window: 0 for 32-bit
// and 1 for 64-bit. A 64-bit window keeps address bits 63:32 at
// PCI_BRIDGE_PREFETCH_BASE_UPPER_OFFSET and PCI_BRIDGE_PREFETCH_LIMIT_UPPER_OFFSET.
#define PCI_BRIDGE_MEMORY_BASE_MASK           0x0000FFF0U
#define PCI_BRIDGE_MEMORY_LIMIT_MASK          0xFFF00000U
#define PCI_BRIDGE_MEMORY_ADDRESS_SHIFT       16
#define PCI_BRIDGE_MEMORY_LIMIT_LOW_BITS      0x000FFFFFU
#define PCI_BRIDGE_MEMORY_TYPE_MASK           0x000F000FU
#define PCI_BRIDGE_PREFETCH_TYPE_64BIT        0x00010001U
// A base of 0xFFF0 and a limit of 0x0000 puts the base above the limit, which
// turns the memory window off.
#define PCI_BRIDGE_MEMORY_WINDOW_OFF          0x0000FFF0U
// The size and the alignment of the blocks that a memory window consists of.
#define PCI_BRIDGE_MEMORY_BLOCK_SIZE          0x100000U
// With this value in the upper half of its base, a 64-bit window is closed
// whatever the lower halves hold, as long as the upper half of its limit is 0.
#define PCI_BRIDGE_PREFETCH_UPPER_OFF         0xFFFFFFFFU

#define PCI_STATUS_CAPABILITIES_LIST          0x10U

// The low bits of a BAR register describe the resource. Bit 0 set means PCI
// I/O ports, and bits 1:0 are then flags. Bit 0 clear means memory, and bits
// 3:0 are then flags: bits 2:1 give the memory type and bit 3 marks the memory
// as prefetchable (it may be read ahead). Type 1 is the obsolete memory type
// that must stay below 1 MiB. The other bits hold the address.
#define PCI_BAR_IO_SPACE                      0x1U
#define PCI_BAR_IO_FLAGS_MASK                 0x3U
#define PCI_BAR_IO_ADDRESS_MASK               0xFFFFFFFCU
#define PCI_BAR_MEMORY_FLAGS_MASK             0xFU
#define PCI_BAR_MEMORY_TYPE_MASK              0x6U
#define PCI_BAR_MEMORY_TYPE_32                0x0U
#define PCI_BAR_MEMORY_TYPE_BELOW_1MB         0x2U
#define PCI_BAR_MEMORY_TYPE_64                0x4U
#define PCI_BAR_MEMORY_PREFETCHABLE           0x8U
#define PCI_BAR_MEMORY_ADDRESS_MASK           0xFFFFFFF0U
#define PCI_BAR_MEMORY64_ADDRESS_MASK         0xFFFFFFFFFFFFFFF0ULL
#define PCI_BAR_BELOW_1MB_LIMIT               0xFFFFFU

// The lowest I/O address that a BAR gets on an ACPI host. The ports below belong
// to the PC and its chipset, and 0 means that a BAR has no address. Linux has the
// same limit on x86 and on AArch64 (PCIBIOS_MIN_IO).
#define PCI_BAR_IO_FIRST_ADDRESS              0x1000U

// Old ISA cards decode only the low 10 bits of a port, and use ports with one of
// bits 9:8 set. A BAR with both bits clear stays out of their way. The pattern
// repeats every 1 KiB. Linux avoids the same ports (pcibios_align_resource in
// arch/x86/pci/i386.c).
#define PCI_ISA_PORT_BITS                     0x300U
#define PCI_ISA_PORT_PERIOD                   0x400U

// Writing all ones to a BAR register makes the next read return its size mask.
// A read that returns all ones means the register does not answer.
#define PCI_BAR_SIZE_PROBE                    0xFFFFFFFFU
#define PCI_BAR_READ_FAILED                   0xFFFFFFFFU

#define PCI_CAPABILITY_LIST_MIN_OFFSET        0x40U
#define PCI_CAPABILITY_LIST_ALIGNMENT_MASK    0x03U

// Standard capability header size in bytes.
#define PCI_CAPABILITY_HEADER_LENGTH          2U

// Offsets relative to the start of a standard capability. MSI and MSI-X both
// keep their 16-bit control register right after the capability header.
#define PCI_CAPABILITY_ID_OFFSET              0U
#define PCI_CAPABILITY_NEXT_OFFSET            1U
#define PCI_CAPABILITY_CONTROL_OFFSET         2U

// PCI Capability IDs
#define PCI_CAPABILITY_ID_POWER               0x01U
#define PCI_CAPABILITY_ID_MSI                 0x05U
#define PCI_CAPABILITY_ID_EXPRESS             0x10U
#define PCI_CAPABILITY_ID_MSIX                0x11U

// Power management capability. The low two bits of its control and status register
// hold the power state of the function, 0 for D0 up to 3 for D3. The register has 16
// bits. Writing 0 selects D0 and turns wake events off. It leaves the wake status bit
// (15) alone, as that bit is cleared by writing 1.
#define PCI_POWER_CONTROL_OFFSET              4U
#define PCI_POWER_STATE_MASK                  0x0003U

// A capability list is at most this long: 192 bytes after the standard header,
// with each entry at least 4 bytes. A longer walk means the list loops.
#define PCI_CAPABILITY_LIST_MAX_ENTRIES       48U

// PCI Express capability layout, relative to the start of the capability.
// +0x02: capabilities register. Bits 3:0 hold the capability version, bits 7:4
//        the device or port type, and bit 8 says the port has a slot.
// +0x0C: link capabilities. Bit 20 says the port reports Data Link Layer Link
//        Active in the link status register.
// +0x12: link status. Bits 9:4 hold the negotiated link width, bit 11 is set
//        while the link trains, and bit 13 is Data Link Layer Link Active.
// +0x1A: slot status. Bit 6 is set when an adapter is present in the slot.
#define PCI_EXPRESS_CAPABILITIES_OFFSET       0x02U
#define PCI_EXPRESS_LINK_CAPABILITIES_OFFSET  0x0CU
#define PCI_EXPRESS_LINK_STATUS_OFFSET        0x12U
#define PCI_EXPRESS_SLOT_STATUS_OFFSET        0x1AU

// Byte offsets past the last register read in each group. Standard capabilities
// must fit inside the first 256 bytes of configuration space.
#define PCI_EXPRESS_CAPABILITIES_END          0x04U
#define PCI_EXPRESS_LINK_REGISTERS_END        0x14U
#define PCI_EXPRESS_SLOT_REGISTERS_END        0x1CU

#define PCI_EXPRESS_TYPE_SHIFT                4
#define PCI_EXPRESS_TYPE_MASK                 0xFU
#define PCI_EXPRESS_SLOT_IMPLEMENTED          0x0100U

// Port types from bits 7:4 of the capabilities register. Root ports and switch
// downstream ports lead to a link, where only device 0 can answer.
#define PCI_EXPRESS_TYPE_ROOT_PORT            0x4U
#define PCI_EXPRESS_TYPE_UPSTREAM_PORT        0x5U
#define PCI_EXPRESS_TYPE_DOWNSTREAM_PORT      0x6U
// Bridges between PCI Express and conventional PCI or PCI-X. Type 7 has PCI
// Express above it and a conventional bus below it. Type 8 is the other way
// round.
#define PCI_EXPRESS_TYPE_PCI_BRIDGE           0x7U
#define PCI_EXPRESS_TYPE_PCI_TO_EXPRESS       0x8U

#define PCI_EXPRESS_LINK_DLL_ACTIVE_REPORTING 0x00100000U
#define PCI_EXPRESS_LINK_WIDTH_MASK           0x03F0U
#define PCI_EXPRESS_LINK_TRAINING             0x0800U
#define PCI_EXPRESS_LINK_DLL_ACTIVE           0x2000U
#define PCI_EXPRESS_SLOT_PRESENCE_DETECTED    0x0040U

// PCI Express extended capabilities live from offset 0x100 up to the end of
// the 4096-byte configuration space. Each one starts with a 32-bit header:
// bits 15:0 hold the capability ID, bits 19:16 the version and bits 31:20 the
// offset of the next capability. A next offset of 0 ends the list. The low two
// bits of the next offset are reserved and must be masked off.
#define PCI_EXTENDED_CAPABILITY_START         0x100U
#define PCI_EXTENDED_CAPABILITY_HEADER_LENGTH 4U
#define PCI_EXTENDED_CAPABILITY_ID_MASK       0xFFFFU
#define PCI_EXTENDED_CAPABILITY_NEXT_SHIFT    20
#define PCI_EXTENDED_CAPABILITY_NEXT_MASK     0xFFCU

// The extended capability list is at most this long: 3840 bytes after the
// standard configuration space, with each entry at least 4 bytes. A longer
// walk means the list loops.
#define PCI_EXTENDED_CAPABILITY_LIST_MAX_ENTRIES \
    ((PCI_EXPRESS_CONFIG_SPACE_SIZE - PCI_CONFIG_SPACE_SIZE) / PCI_EXTENDED_CAPABILITY_HEADER_LENGTH)

// PCI Express extended capability IDs
#define PCI_EXTENDED_CAPABILITY_ID_ACS        0x000DU

// Access Control Services (ACS) capability layout, relative to the start of
// the capability.
// +0x04: ACS capability register (16-bit). A set bit says the function
//        implements that ACS feature.
// +0x06: ACS control register (16-bit). Same bit layout. A set bit turns the
//        feature on.
// Bits that matter for isolation (the same set as REQ_ACS_FLAGS in Linux):
// bit 0 Source Validation (SV): a request from below must carry a bus number
//       that belongs below the port.
// bit 2 P2P Request Redirect (RR): a request to a peer port goes up towards
//       the root instead.
// bit 3 P2P Completion Redirect (CR): a completion to a peer port goes up
//       towards the root as well.
// bit 4 Upstream Forwarding (UF): a request that would turn back down at the
//       port goes up towards the root.
#define PCI_ACS_CAPABILITY_OFFSET             0x04U
#define PCI_ACS_CONTROL_OFFSET                0x06U
#define PCI_ACS_REGISTERS_END                 0x08U

#define PCI_ACS_SOURCE_VALIDATION             0x0001U
#define PCI_ACS_REQUEST_REDIRECT              0x0004U
#define PCI_ACS_COMPLETION_REDIRECT           0x0008U
#define PCI_ACS_UPSTREAM_FORWARDING           0x0010U
#define PCI_ACS_ISOLATION_BITS                (PCI_ACS_SOURCE_VALIDATION | PCI_ACS_REQUEST_REDIRECT | \
                                               PCI_ACS_COMPLETION_REDIRECT | PCI_ACS_UPSTREAM_FORWARDING)

// MSI-X capability layout, relative to the start of the capability. The
// capability is 12 bytes long.
// +0x2: control register. Bits 10:0 hold the table size minus one. Bit 14
//       (function mask) blocks every entry. Bit 15 enables MSI-X.
// +0x4: table location. Bits 2:0 (BIR) select the BAR that holds the table,
//       and the other bits give the byte offset of the table inside that BAR.
// +0x8: pending array location, encoded the same way as the table location.
#define MSIX_CAPABILITY_LENGTH                12U
#define MSIX_TABLE_OFFSET                     4U
#define MSIX_PENDING_OFFSET                   8U
#define MSIX_CONTROL_TABLE_SIZE_MASK          0x07FFU
#define MSIX_FUNCTION_MASK                    0x4000U
#define MSIX_ENABLE                           0x8000U
#define MSIX_BIR_MASK                         7U

// The table and the pending array must start on an 8-byte boundary. The
// pending array holds one bit per table entry, stored in 64-bit words.
#define MSIX_REGION_ALIGNMENT_MASK            7U
#define MSIX_PENDING_BITS_PER_WORD            64U
#define MSIX_PENDING_WORD_SIZE                8U

// Each MSI-X table entry is 16 bytes: four 32-bit fields. Fields 0 to 2 hold
// the message (address low, address high, data), and field 3 is the vector
// control register. Bit 0 of vector control masks the entry.
#define MSIX_ENTRY_SIZE                       16U
#define MSIX_ENTRY_FIELD_SIZE                 4U
#define MSIX_ENTRY_FIELD_COUNT                4U
#define MSIX_ENTRY_MESSAGE_FIELDS             3U
#define MSIX_ENTRY_VECTOR_CONTROL_FIELD       3U
#define MSIX_ENTRY_VECTOR_CONTROL             (MSIX_ENTRY_VECTOR_CONTROL_FIELD * MSIX_ENTRY_FIELD_SIZE)
#define MSIX_VECTOR_MASK                      1U

// PCI class codes identify the device or controller type.
#define PCI_CLASS_NONE                  0x00
#define PCI_CLASS_STORAGE               0x01
#define PCI_CLASS_NETWORK               0x02
#define PCI_CLASS_VIDEO                 0x03
#define PCI_CLASS_MULTIMEDIA            0x04
#define PCI_CLASS_MEMORY                0x05
#define PCI_CLASS_BRIDGE                0x06
#define PCI_CLASS_COMMUNICATION         0x07
#define PCI_CLASS_PERIPHERAL            0x08
#define PCI_CLASS_INPUT                 0x09
#define PCI_CLASS_DOCKING               0x0A
#define PCI_CLASS_PROCESSORS            0x0B
#define PCI_CLASS_SERIAL                0x0C
#define PCI_CLASS_WIRELESS              0x0D
#define PCI_CLASS_IOCONTROLLER          0x0E
#define PCI_CLASS_SATELLITE             0x0F
#define PCI_CLASS_ENCRYPTION            0x10
#define PCI_CLASS_SIGNALDATA            0x11

#define PCI_STORAGE_SUBCLASS_IDE        0x01

// Bits of the programming interface of an IDE controller. A set bit means that
// the channel uses its BARs. A clear bit means that it uses the fixed ports of
// a PC.
#define PCI_IDE_PRIMARY_NATIVE_MODE     0x1
#define PCI_IDE_SECONDARY_NATIVE_MODE   0x4

#define PCI_BRIDGE_SUBCLASS_HOST        0x00
#define PCI_BRIDGE_SUBCLASS_PCI         0x04

// The programming interface of a PCI-to-PCI bridge that also passes on what no
// window covers and no other device answers (subtractive decode).
#define PCI_BRIDGE_INTERFACE_SUBTRACTIVE 0x01

// An interrupt controller, such as an I/O APIC with a BAR.
#define PCI_PERIPHERAL_SUBCLASS_PIC     0x00

// Bits in the PCI command register.
#define PCI_COMMAND_PORTIO              0x1
#define PCI_COMMAND_MMIO                0x2
#define PCI_COMMAND_BUSMASTER           0x4
#define PCI_COMMAND_SPECIALCYC          0x8
#define PCI_COMMAND_MEMWRITE            0x10
#define PCI_COMMAND_VGAPALET            0x20
#define PCI_COMMAND_PARRITYERR          0x40
#define PCI_COMMAND_SERRENABLE          0x100
#define PCI_COMMAND_FASTBTB             0x200
#define PCI_COMMAND_INTDISABLE          0x400
// A command register that reads all ones belongs to a function that does not answer.
#define PCI_COMMAND_READ_FAILED         0xFFFF

/**
 * @brief Packed type 0 configuration header with device identity, command and
 * status registers, base address registers, and interrupt routing fields.
 *
 * The header type must be PCI_HEADER_TYPE_NORMAL after masking off bit 7
 * before interpreting the fields from offset 0x10 onward with this layout.
 */
PACKED_TYPESTRUCT(PciNativeHeader, {
    uint16_t VendorId;             /* 0x00 */
    uint16_t DeviceId;             /* 0x02 */
    uint16_t Command;              /* 0x04 */
    uint16_t Status;               /* 0x06 */
    uint8_t  Revision;             /* 0x08 */
    uint8_t  Interface;            /* 0x09 */
    uint8_t  Subclass;             /* 0x0A */
    uint8_t  Class;                /* 0x0B */
    uint8_t  CacheLineSize;        /* 0x0C */
    uint8_t  LatencyTimer;         /* 0x0D */
    uint8_t  HeaderType;           /* 0x0E */
    uint8_t  Bist;                 /* 0x0F */
    uint32_t Bar0;                 /* 0x10 */
    uint32_t Bar1;                 /* 0x14 */
    uint32_t Bar2;                 /* 0x18 */
    uint32_t Bar3;                 /* 0x1C */
    uint32_t Bar4;                 /* 0x20 */
    uint32_t Bar5;                 /* 0x24 */
    uint32_t CardbusCISPtr;         /* 0x28 */
    uint16_t SubSystemVendorId;    /* 0x2C */
    uint16_t SubSystemId;          /* 0x2E */
    uint32_t ExpansionRomBaseAddr; /* 0x30 */
    uint32_t Reserved0;            /* 0x34, includes the capability pointer byte */
    uint32_t Reserved1;            /* 0x38 */
    uint8_t  InterruptLine;        /* 0x3C */
    uint8_t  InterruptPin;         /* 0x3D */
    uint8_t  MinGrant;             /* 0x3E */
    uint8_t  MaxLatency;           /* 0x3F */
});

#endif // __DEVICED_BUS_PCI_REGISTERS_H__

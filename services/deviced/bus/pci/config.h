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

#ifndef __DEVICED_BUS_PCI_CONFIG_H__
#define __DEVICED_BUS_PCI_CONFIG_H__

#include <bus/pci/host.h>
#include <bus/pci/registers.h>

struct PciDevice;

/**
 * @brief Reads a 32-bit PCI configuration register.
 *
 * @param Io Initialized host containing the selected bus.
 * @param Bus Bus number within the host bus range.
 * @param Slot Device slot number from 0 through 31.
 * @param Function Function number from 0 through 7.
 * @param Register Byte offset within configuration space, aligned to 4 bytes.
 * @return Register value, or all bits set if the access is invalid.
 */
__EXTERN uint32_t
PciRead32(
    _In_ PciHost_t*   Io,
    _In_ unsigned int Bus,
    _In_ unsigned int Slot,
    _In_ unsigned int Function,
    _In_ size_t       Register);

/**
 * @brief Reads a 16-bit PCI configuration register.
 *
 * @param Io Initialized host containing the selected bus.
 * @param Bus Bus number within the host bus range.
 * @param Device Device slot number from 0 through 31.
 * @param Function Function number from 0 through 7.
 * @param Register Byte offset within configuration space, aligned to 2 bytes.
 * @return Register value, or all bits set if the access is invalid.
 */
__EXTERN uint16_t
PciRead16(
    _In_ PciHost_t*   Io,
    _In_ unsigned int Bus,
    _In_ unsigned int Device,
    _In_ unsigned int Function,
    _In_ size_t       Register);

/**
 * @brief Reads an 8-bit PCI configuration register.
 *
 * @param Io Initialized host containing the selected bus.
 * @param Bus Bus number within the host bus range.
 * @param Device Device slot number from 0 through 31.
 * @param Function Function number from 0 through 7.
 * @param Register Byte offset within configuration space.
 * @return Register value, or all bits set if the access is invalid.
 */
__EXTERN uint8_t
PciRead8(
    _In_ PciHost_t*   Io,
    _In_ unsigned int Bus,
    _In_ unsigned int Device,
    _In_ unsigned int Function,
    _In_ size_t       Register);

/**
 * @brief Writes a 32-bit PCI configuration register.
 *
 * @param Io Initialized host containing the selected bus.
 * @param Bus Bus number within the host bus range.
 * @param Device Device slot number from 0 through 31.
 * @param Function Function number from 0 through 7.
 * @param Register Byte offset within configuration space, aligned to 4 bytes.
 * @param Value Value to write.
 * @return No value. Invalid accesses leave configuration space unchanged.
 */
__EXTERN void
PciWrite32(
    _In_ PciHost_t*   Io,
    _In_ unsigned int Bus,
    _In_ unsigned int Device,
    _In_ unsigned int Function,
    _In_ size_t       Register,
    _In_ uint32_t     Value);

/**
 * @brief Writes a 16-bit PCI configuration register.
 *
 * @param Io Initialized host containing the selected bus.
 * @param Bus Bus number within the host bus range.
 * @param Device Device slot number from 0 through 31.
 * @param Function Function number from 0 through 7.
 * @param Register Byte offset within configuration space, aligned to 2 bytes.
 * @param Value Value to write.
 * @return No value. Invalid accesses leave configuration space unchanged.
 */
__EXTERN void
PciWrite16(
    _In_ PciHost_t*   Io,
    _In_ unsigned int Bus,
    _In_ unsigned int Device,
    _In_ unsigned int Function,
    _In_ size_t       Register,
    _In_ uint16_t     Value);

/**
 * @brief Writes an 8-bit PCI configuration register.
 *
 * @param Io Initialized host containing the selected bus.
 * @param Bus Bus number within the host bus range.
 * @param Device Device slot number from 0 through 31.
 * @param Function Function number from 0 through 7.
 * @param Register Byte offset within configuration space.
 * @param Value Value to write.
 * @return No value. Invalid accesses leave configuration space unchanged.
 */
__EXTERN void
PciWrite8(
    _In_ PciHost_t*   Io,
    _In_ unsigned int Bus,
    _In_ unsigned int Device,
    _In_ unsigned int Function,
    _In_ size_t       Register,
    _In_ uint8_t      Value);

/**
 * @brief Reads a configuration register through the registered host that
 * covers the segment and bus. For callers that have no host, such as the AML
 * handler of PCI_Config regions (firmware/acpi/pci-config.c). Nothing is
 * logged, so the caller can log one line for the whole access.
 *
 * @param segment PCI segment.
 * @param bus Bus number.
 * @param slot Device slot number from 0 through 31.
 * @param function Function number from 0 through 7.
 * @param reg Byte offset within configuration space, aligned to width.
 * @param width Access size in bytes: 1, 2 or 4.
 * @param valueOut Receives the value. Unchanged on failure.
 * @return OS_EOK. OS_ENOENT when no registered host covers the bus, in which
 *         case nothing was accessed. OS_EINVALPARAMS for an invalid slot,
 *         function, width or alignment. OS_ENOTSUPPORTED for a register the
 *         host can't reach, such as one above 255 on the legacy ports.
 */
__EXTERN oserr_t
PciConfigRead(
    _In_  unsigned int segment,
    _In_  unsigned int bus,
    _In_  unsigned int slot,
    _In_  unsigned int function,
    _In_  size_t       reg,
    _In_  size_t       width,
    _Out_ size_t*      valueOut);

/**
 * @brief Writes a configuration register through the registered host that
 * covers the segment and bus. See PciConfigRead.
 *
 * @param segment PCI segment.
 * @param bus Bus number.
 * @param slot Device slot number from 0 through 31.
 * @param function Function number from 0 through 7.
 * @param reg Byte offset within configuration space, aligned to width.
 * @param width Access size in bytes: 1, 2 or 4.
 * @param value The value. Only the selected width is written.
 * @return The answers of PciConfigRead.
 */
__EXTERN oserr_t
PciConfigWrite(
    _In_ unsigned int segment,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t       reg,
    _In_ size_t       width,
    _In_ size_t       value);

/**
 * @brief Reads a configuration register using the device host and bus address.
 *
 * @param Device Device with an initialized host and bus address.
 * @param Register Byte offset within configuration space, aligned to Length.
 * @param Length Access size in bytes. Callers must pass 1, 2, or 4.
 * @return Register value, or all bits set in the selected width for an invalid access.
 */
__EXTERN uint32_t
PciDeviceRead(
    _In_ struct PciDevice* Device,
    _In_ size_t            Register,
    _In_ size_t            Length);

/**
 * @brief Writes a configuration register using the device host and bus address.
 *
 * @param Device Device with an initialized host and bus address.
 * @param Register Byte offset within configuration space, aligned to Length.
 * @param Value Value to write. Only the selected width is written.
 * @param Length Access size in bytes. Callers must pass 1, 2, or 4.
 * @return No value. Invalid accesses leave configuration space unchanged.
 */
__EXTERN void
PciDeviceWrite(
    _In_ struct PciDevice* Device,
    _In_ size_t            Register,
    _In_ uint32_t          Value,
    _In_ size_t            Length);

/**
 * @brief Reads the vendor ID at the selected PCI address.
 *
 * @param Host Initialized host containing the selected bus.
 * @param Bus Bus number within the host bus range.
 * @param Device Device slot number from 0 through 31.
 * @param Function Function number from 0 through 7.
 * @return Vendor ID, or 0xFFFF if the access is invalid or no function responds.
 */
__EXTERN uint16_t
PciReadVendorId(
    _In_ PciHost_t*   Host,
    _In_ unsigned int Bus,
    _In_ unsigned int Device,
    _In_ unsigned int Function);

/**
 * @brief Copies the first 64 bytes of configuration space into the native header.
 *
 * @param Pcs Header storage. Unchanged when the vendor ID is zero or 0xFFFF.
 * @param Host Initialized host containing the selected bus.
 * @param Bus Bus number within the host bus range.
 * @param Device Device slot number from 0 through 31.
 * @param Function Function number from 0 through 7.
 * @return No value.
 */
__EXTERN void
PciReadFunction(
    _InOut_ PciNativeHeader_t* Pcs,
    _In_    PciHost_t*         Host,
    _In_    unsigned int       Bus,
    _In_    unsigned int       Device,
    _In_    unsigned int       Function);

/**
 * @brief Reads the bus number on the secondary side of a PCI bridge.
 *
 * The selected function must use a bridge header.
 *
 * @param Host Initialized host containing the selected bus.
 * @param Bus Bus number within the host bus range.
 * @param Device Device slot number from 0 through 31.
 * @param Function Function number from 0 through 7.
 * @return Secondary bus number, or 0xFF when the vendor ID is zero or 0xFFFF.
 */
__EXTERN uint8_t
PciReadSecondaryBusNumber(
    _In_ PciHost_t*   Host,
    _In_ unsigned int Bus,
    _In_ unsigned int Device,
    _In_ unsigned int Function);

/**
 * @brief Reads the header type and multifunction flag.
 *
 * Bit 7 indicates a multifunction device. Bits 6 through 0 give the header
 * type: 0 for a standard device, 1 for a PCI-to-PCI bridge, or 2 for CardBus.
 *
 * @param Host Initialized host containing the selected bus.
 * @param Bus Bus number within the host bus range.
 * @param Device Device slot number from 0 through 31.
 * @param Function Function number from 0 through 7.
 * @return Header type byte, or 0xFF when the vendor ID is zero or 0xFFFF.
 */
__EXTERN uint8_t
PciReadHeaderType(
    _In_ PciHost_t*   Host,
    _In_ unsigned int Bus,
    _In_ unsigned int Device,
    _In_ unsigned int Function);

/**
 * @brief Finds a standard capability in the capability list of a function.
 *
 * Searches only the capability list in the first 256 bytes on type 0 and type 1
 * headers. Reserved low bits on capability pointers are masked off. A pointer
 * below the standard header, an unreadable entry, or a loop ends the search.
 *
 * @param Host Initialized host containing the selected bus.
 * @param Bus Bus number within the host bus range.
 * @param Device Device slot number from 0 through 31.
 * @param Function Function number from 0 through 7.
 * @param Id Capability ID to look for, such as PCI_CAPABILITY_ID_EXPRESS.
 * @return Offset of the first capability with that ID, or 0 if none is found.
 */
__EXTERN uint8_t
PciFindCapability(
    _In_ PciHost_t*   Host,
    _In_ unsigned int Bus,
    _In_ unsigned int Device,
    _In_ unsigned int Function,
    _In_ uint8_t      Id);

/**
 * @brief Finds a PCI Express extended capability of a function.
 *
 * Walks the extended capability list that starts at offset 0x100. Only hosts
 * with extended configuration space (4096 bytes per function) have this list,
 * so on other hosts the search finds nothing without reading. Reserved low
 * bits on next pointers are masked off. A header that reads as 0 or all ones,
 * a next pointer back into the first 256 bytes, or more entries than fit in
 * the space ends the search.
 *
 * @param Host Initialized host containing the selected bus.
 * @param Bus Bus number within the host bus range.
 * @param Device Device slot number from 0 through 31.
 * @param Function Function number from 0 through 7.
 * @param Id Extended capability ID to look for, such as PCI_EXTENDED_CAPABILITY_ID_ACS.
 * @return Offset of the first capability with that ID, or 0 if none is found.
 */
__EXTERN uint16_t
PciFindExtendedCapability(
    _In_ PciHost_t*   Host,
    _In_ unsigned int Bus,
    _In_ unsigned int Device,
    _In_ unsigned int Function,
    _In_ uint16_t     Id);

/**
 * @brief Reads the PCI Express port type of a bridge.
 *
 * The port type is bits 7:4 of the capabilities register in the PCI Express
 * capability, for example PCI_EXPRESS_TYPE_ROOT_PORT. The host root device has
 * no configuration header, so it never has a port type.
 *
 * @param Bridge Discovered PCI function or host root device.
 * @param OffsetOut Receives the offset of the PCI Express capability, or 0
 *                  when the function has no port type.
 * @param CapabilitiesOut Receives the capabilities register, or 0 when the
 *                        function has no port type.
 * @return The port type, or -1 when the function is not a bridge or has no
 *         readable PCI Express capability.
 */
__EXTERN int
PciReadExpressPortType(
    _In_  struct PciDevice* Bridge,
    _Out_ uint8_t*          OffsetOut,
    _Out_ uint16_t*         CapabilitiesOut);

#endif // __DEVICED_BUS_PCI_CONFIG_H__

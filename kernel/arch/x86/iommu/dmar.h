/**
 * Copyright 2026, Philip Meulengracht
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
 * Decoder of the ACPI DMAR table (docs/iommu-patch-5b.md, D1 and D2).
 *
 * The DMAR table (DMA Remapping table) is how firmware describes the Intel
 * VT-d units of a machine. A VT-d unit is an IOMMU: it sits between PCI
 * devices and memory and translates the addresses that devices use for DMA.
 * The table is a header followed by entries of several types. This decoder
 * reads two of them:
 * - A hardware unit entry (DRHD) describes one VT-d unit: the PCI segment it
 *   serves, the physical address of its registers, and which devices send
 *   their DMA through it. A unit with the INCLUDE_PCI_ALL flag serves every
 *   PCI device of its segment that no other unit names.
 * - A reserved memory entry (RMRR) describes memory that some devices keep
 *   using after boot, for example a USB controller that firmware drives.
 * Both list devices with device entries (the specification calls them device
 * scope entries). A device entry names one device by the PCI bus its path
 * starts on and a path of device and function numbers from that bus. Each
 * step after the first goes through a PCI bridge.
 *
 * The decoder only reads bytes. It writes no register, maps nothing and starts
 * no unit. The catalogue it fills has fixed sizes, so a table never makes the
 * kernel allocate memory.
 *
 * Built for AMD64 only (docs/iommu-patch-5a.md, C6).
 */

#ifndef __X86_IOMMU_DMAR_H__
#define __X86_IOMMU_DMAR_H__

#include <os/osdefs.h>
#include <dma/iommu.h>

// The most hardware unit entries a catalogue holds. It is the size of the
// shared boot unit list (docs/iommu-patch-5a.md, C5), so every unit that is
// decoded can later be added to that list.
#define X86_DMAR_MAX_UNITS DMA_IOMMU_MAX_UNITS

// The most reserved memory entries a catalogue holds. Client machines
// usually have one to three (USB and integrated graphics).
#define X86_DMAR_MAX_RESERVED_MEMORY 32U

// The most device entries a catalogue holds, counted over all hardware unit
// and reserved memory entries together. Large servers name a few dozen PCI
// root ports for each unit.
#define X86_DMAR_MAX_DEVICES 256U

// The most path steps of one device entry. Firmware names root ports and
// devices on the first bus, which need one step. Each PCI bridge between the
// first bus and the device adds one step.
#define X86_DMAR_MAX_PATH 8U

// Set in X86DmarUnit_t.Flags when the unit serves every PCI device of its
// segment that no other unit names (INCLUDE_PCI_ALL in the specification).
#define X86_DMAR_UNIT_INCLUDE_PCI_ALL 0x01U

/**
 * @brief Whether a catalogue holds a decoded table.
 *
 * A catalogue that is cleared (all zero) is empty. Only X86DmarDecode makes a
 * catalogue decoded, and only after every check has passed.
 */
enum X86DmarCatalogueState {
    X86DmarCatalogueEmpty = 0,
    X86DmarCatalogueDecoded
};

/**
 * @brief What kind of device a device entry names.
 *
 * The values are the type codes of the table.
 */
enum X86DmarDeviceType {
    // A PCI function that is not a bridge. The entry names that function only.
    X86DmarDeviceEndpoint = 1,
    // A PCI bridge. The entry names the bridge and every device below it.
    X86DmarDeviceBridge = 2,
    // An I/O APIC. The enumeration ID is its I/O APIC ID.
    X86DmarDeviceIoApic = 3,
    // An HPET timer block. The enumeration ID is its HPET number.
    X86DmarDeviceHpet = 4,
    // A device in the ACPI namespace that does DMA but is not a PCI device.
    // The enumeration ID is the device number of its ANDD entry, and the path
    // gives the requester ID it uses.
    X86DmarDeviceNamespace = 5
};

/**
 * @brief One step of a device path: a PCI device number (0 to 31) and a
 * function number (0 to 7) on the current bus.
 */
typedef struct X86DmarPathStep {
    uint8_t Device;
    uint8_t Function;
} X86DmarPathStep_t;

/**
 * @brief One device entry, as the table gives it.
 *
 * StartBus is the PCI bus that the first path step is on. Path holds
 * PathLength steps (1 to X86_DMAR_MAX_PATH). For the device of step n + 1, the
 * bus is the secondary bus of the bridge that step n names.
 */
typedef struct X86DmarDevice {
    enum X86DmarDeviceType Type;
    uint8_t                EnumerationID;
    uint8_t                StartBus;
    uint8_t                PathLength;
    X86DmarPathStep_t      Path[X86_DMAR_MAX_PATH];
} X86DmarDevice_t;

/**
 * @brief One hardware unit entry: a VT-d unit and the devices it names.
 *
 * Flags are the flags of the entry (X86_DMAR_UNIT_INCLUDE_PCI_ALL).
 * RegisterBase is the physical address of the unit's registers. It is not
 * zero and is aligned to 4 KiB. RegisterLength is the size of the register
 * window in bytes (4 KiB or more). The unit's device entries are
 * Devices[FirstDevice] to Devices[FirstDevice + DeviceCount - 1] of the
 * catalogue.
 */
typedef struct X86DmarUnit {
    uint8_t  Flags;
    uint16_t Segment;
    uint64_t RegisterBase;
    uint64_t RegisterLength;
    uint32_t FirstDevice;
    uint32_t DeviceCount;
} X86DmarUnit_t;

/**
 * @brief One reserved memory entry: a range of memory and the devices that
 * keep using it.
 *
 * Base is the first byte and End the last byte of the range. Base is aligned
 * to 4 KiB, End + 1 is aligned to 4 KiB, and End is above Base. The device
 * entries are Devices[FirstDevice] to Devices[FirstDevice + DeviceCount - 1]
 * of the catalogue. units.c decides whether such a range is mapped for its
 * devices or keeps their unit from being started.
 */
typedef struct X86DmarReservedMemory {
    uint16_t Segment;
    uint64_t Base;
    uint64_t End;
    uint32_t FirstDevice;
    uint32_t DeviceCount;
} X86DmarReservedMemory_t;

/**
 * @brief Everything the decoder keeps from one DMAR table.
 *
 * HostAddressWidth is the number of physical address bits that DMA can reach
 * on this machine. Flags are the flags of the table header (interrupt
 * remapping and x2APIC bits, not used yet). Units, ReservedMemory and Devices
 * are in the order of the table. Only the first UnitCount,
 * ReservedMemoryCount and DeviceCount records are filled.
 *
 * The catalogue is large (about 7.5 KiB on AMD64), so keep it in static memory
 * or on the heap, not on a kernel stack.
 */
typedef struct X86DmarCatalogue {
    enum X86DmarCatalogueState State;
    uint8_t                    HostAddressWidth;
    uint8_t                    Flags;
    uint32_t                   UnitCount;
    uint32_t                   ReservedMemoryCount;
    uint32_t                   DeviceCount;
    X86DmarUnit_t              Units[X86_DMAR_MAX_UNITS];
    X86DmarReservedMemory_t    ReservedMemory[X86_DMAR_MAX_RESERVED_MEMORY];
    X86DmarDevice_t            Devices[X86_DMAR_MAX_DEVICES];
} X86DmarCatalogue_t;

/**
 * @brief Checks the bytes of a DMAR table and fills a catalogue from them.
 *
 * Nothing outside table[0] to table[length - 1] is read, and every length
 * and count in the table is checked against the bytes that are left. The
 * whole table is refused, with one error line that names the reason and the
 * byte offset, when:
 * - the header is shorter than 48 bytes, its signature is not "DMAR", its
 *   length field is not length, or its bytes do not sum to zero,
 * - the host address width is below 12 or above 64 bits,
 * - an entry or a device entry is cut off, has a length shorter than its own
 *   fixed fields, or runs past the entry that holds it,
 * - a device entry has no path step, half a step, or a device number above
 *   31 or a function number above 7,
 * - a hardware unit has a register base of zero or one not aligned to
 *   4 KiB, or a register window that runs past the end of the 64-bit
 *   address space,
 * - two hardware units have register windows that overlap,
 * - a segment has two units with INCLUDE_PCI_ALL,
 * - two units of a segment name the same PCI device, or one names a device
 *   below a bridge that another names,
 * - a reserved memory range is not aligned to 4 KiB at both ends, or ends
 *   below its base,
 * - the table holds more units, reserved memory entries, device entries or
 *   path steps than the X86_DMAR_MAX_* limits.
 * The other entry types (ATSR, RHSA, ANDD, SATC, SIDP and unknown types) are
 * skipped by their length with a debug line. A device entry of a reserved
 * type is skipped with a warning.
 *
 * @param table     The table, header included. Must be readable for length
 *                  bytes.
 * @param length    The number of bytes at table.
 * @param catalogue Receives the catalogue. It is cleared first, and cleared
 *                  again when the table is refused, so it is either decoded
 *                  or empty.
 * @return OS_EOK when the table was decoded. OS_EINVALPARAMS for a NULL
 *         pointer or a table that breaks a rule. OS_ENOTSUPPORTED for a
 *         table that does not fit the limits.
 */
KERNELAPI oserr_t KERNELABI
X86DmarDecode(
    _In_  const void*         table,
    _In_  size_t              length,
    _Out_ X86DmarCatalogue_t* catalogue);

/**
 * @brief Finds the DMAR table of the firmware and decodes it.
 *
 * The table comes from the kernel's table reader (AcpiTableFind), so the
 * reader must have run. Most machines without VT-d, and most QEMU machines,
 * have no DMAR table. That is not an error and logs nothing.
 *
 * @param catalogue Receives the catalogue, as for X86DmarDecode. It is empty
 *                  on every failure.
 * @return OS_EOK when the table was decoded. OS_ENOENT when there is no
 *         DMAR table. OS_EINVALPARAMS for a NULL pointer. Otherwise the error
 *         of the table reader or of X86DmarDecode.
 */
KERNELAPI oserr_t KERNELABI
X86DmarRead(
    _Out_ X86DmarCatalogue_t* catalogue);

/**
 * @brief Finds the hardware unit that a PCI device sends its DMA through.
 *
 * The device is given the way a device entry names it: its segment, the bus
 * its path starts on, and the path of device and function numbers from that
 * bus. Building that path for a device behind bridges is up to the caller.
 *
 * A unit whose device entries name the device wins. An endpoint entry names
 * a device when the start bus and the whole path are the same. A bridge
 * entry names the bridge and every device whose path starts with the
 * bridge's path. Only when no unit names the device is the INCLUDE_PCI_ALL
 * unit of the segment the answer. I/O APIC, HPET and ACPI namespace entries
 * are never matched, as they do not name PCI devices.
 *
 * @param catalogue    A decoded catalogue.
 * @param segment      The PCI segment of the device.
 * @param startBus     The bus the first path step is on.
 * @param path         The path steps. Must hold pathLength steps.
 * @param pathLength   The number of path steps. Must not be zero.
 * @param unitIndexOut Receives the index of the unit in catalogue->Units.
 * @return OS_EOK when a unit was found. OS_ENOENT when no unit serves the
 *         device, which is a normal answer and logs nothing. OS_EINVALPARAMS
 *         for a NULL pointer, an empty path or a catalogue that is not
 *         decoded.
 */
KERNELAPI oserr_t KERNELABI
X86DmarFindUnit(
    _In_  const X86DmarCatalogue_t* catalogue,
    _In_  uint16_t                  segment,
    _In_  uint8_t                   startBus,
    _In_  const X86DmarPathStep_t*  path,
    _In_  uint32_t                  pathLength,
    _Out_ uint32_t*                 unitIndexOut);

/**
 * @brief Lists the memory that a PCI device keeps using after boot.
 *
 * The device is given as for X86DmarFindUnit, and the device entries of the
 * reserved memory entries are matched with the same rules: an endpoint entry
 * names one device, and a bridge entry names the bridge and every device below
 * it. Only reserved memory entries of the given segment are looked at.
 *
 * Each reserved memory entry that names the device gives one range, in the
 * order of the table. The ranges of two entries may be equal or overlap.
 *
 * @param catalogue  A decoded catalogue.
 * @param segment    The PCI segment of the device.
 * @param startBus   The bus the first path step is on.
 * @param path       The path steps. Must hold pathLength steps.
 * @param pathLength The number of path steps. Must not be zero.
 * @param ranges     Receives the ranges. First is the first byte and Last the
 *                   last byte of a range, both on page borders as in
 *                   X86DmarReservedMemory_t.
 * @param capacity   The number of ranges that fit in ranges.
 * @param countOut   Receives the number of ranges, 0 when no entry names the
 *                   device. Unchanged on failure. The entries of ranges are
 *                   not valid then.
 * @return OS_EOK, also when there is no range. OS_ENOTSUPPORTED when more than
 *         capacity entries name the device, which logs nothing.
 *         OS_EINVALPARAMS for a NULL pointer, an empty path or a catalogue
 *         that is not decoded.
 */
KERNELAPI oserr_t KERNELABI
X86DmarFindReservedMemory(
    _In_  const X86DmarCatalogue_t*     catalogue,
    _In_  uint16_t                      segment,
    _In_  uint8_t                       startBus,
    _In_  const X86DmarPathStep_t*      path,
    _In_  uint32_t                      pathLength,
    _Out_ struct DMAIOMMUReservedRange* ranges,
    _In_  uint32_t                      capacity,
    _Out_ uint32_t*                     countOut);

/**
 * @brief Tells whether a reserved memory entry names a device of one unit.
 *
 * It does when at least one of its endpoint or bridge entries leads to that
 * unit (X86DmarFindUnit, in the segment of the reserved memory entry).
 *
 * @param catalogue   A decoded catalogue.
 * @param memoryIndex The index of the entry in catalogue->ReservedMemory.
 * @param unitIndex   The index of the unit in catalogue->Units.
 * @return OS_EOK when the entry names a device of the unit. OS_ENOENT when it
 *         does not, which is a normal answer and logs nothing. OS_EINVALPARAMS
 *         for a NULL pointer, an index that is not below its count or a
 *         catalogue that is not decoded.
 */
KERNELAPI oserr_t KERNELABI
X86DmarMatchReservedMemory(
    _In_ const X86DmarCatalogue_t* catalogue,
    _In_ uint32_t                  memoryIndex,
    _In_ uint32_t                  unitIndex);

/**
 * @brief Counts the reserved memory entries that name a device of one unit.
 *
 * X86DmarMatchReservedMemory decides whether an entry counts. Each reserved
 * memory entry counts once. A unit with a count above zero has devices that
 * keep using memory after boot (docs/iommu-patch-5a.md, C3).
 *
 * @param catalogue A decoded catalogue.
 * @param unitIndex The index of the unit in catalogue->Units.
 * @param countOut  Receives the number of reserved memory entries.
 * @return OS_EOK, or OS_EINVALPARAMS for a NULL pointer, a unit index that is
 *         not below UnitCount or a catalogue that is not decoded.
 */
KERNELAPI oserr_t KERNELABI
X86DmarCountReservedMemory(
    _In_  const X86DmarCatalogue_t* catalogue,
    _In_  uint32_t                  unitIndex,
    _Out_ uint32_t*                 countOut);

/**
 * @brief Counts the device entries of one unit that name an ACPI namespace
 * device.
 *
 * Such a device is not a PCI function, but its DMA passes the unit. Only the
 * entries of the unit itself count. Entries of other units and of reserved
 * memory do not.
 *
 * @param catalogue A decoded catalogue.
 * @param unitIndex The index of the unit in catalogue->Units.
 * @param countOut  Receives the number of namespace device entries.
 * @return OS_EOK, or OS_EINVALPARAMS for a NULL pointer, a unit index that is
 *         not below UnitCount or a catalogue that is not decoded.
 */
KERNELAPI oserr_t KERNELABI
X86DmarCountNamespaceDevices(
    _In_  const X86DmarCatalogue_t* catalogue,
    _In_  uint32_t                  unitIndex,
    _Out_ uint32_t*                 countOut);

#endif //!__X86_IOMMU_DMAR_H__

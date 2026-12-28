/**
 * MollenOS
 *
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

#ifndef __PCI_BARS_INTERFACE__
#define __PCI_BARS_INTERFACE__

#include <ddk/io.h>
#include <os/osdefs.h>
#include <os/types/pci_window.h>
#include <bus/pci/registers.h>

// Forward declarations
typedef struct PciHost PciHost_t;
struct BusDevice;
struct PciDevice;
struct FdtPciHost;

enum PciBarState {
    PciBarAbsent,        // No resource size was reported.
    PciBarUnassigned,    // A resource exists, but has no address yet (it was probed as 0).
    PciBarAssigned,      // The bus range has a valid CPU address.
    PciBarOutsideWindow, // The host could not translate the bus range.
    PciBarConflict,      // It has a CPU address, but overlaps something or a bridge above does not pass it on.
    PciBarUnplaced,      // It was refused. The BAR holds no usable address, and decoding of its kind stays off.
    PciBarInvalid        // The BAR encoding or address range is invalid.
};

/**
 * @brief A PCI address range, its CPU address and whether it can be used.
 */
struct PciBar {
    uint64_t         BusAddress; // PCI bus address decoded by this BAR.
    uint64_t         CpuAddress; // CPU address for BusAddress, if translation succeeds.
    uint64_t         Size;       // Size of the resource in bytes.
    uint32_t         Space;      // Resource type, one of enum PciAddressSpace: PCI I/O, 32-bit or 64-bit memory.
    uint32_t         Attributes; // PCI BAR flags and other attributes describing the resource.
    enum PciBarState State;      // Whether this range can be used, or why it cannot.
};

/**
 * @brief BAR descriptions supplied to a function handler and the host's firmware data.
 */
struct PciFunctionResources {
    struct PciBar            Bars[PCI_BAR_COUNT];
    const struct FdtPciHost* Firmware;
};

/**
 * @brief Reads the size, type and current address of each BAR.
 *
 * Call this for a device or bridge header before registering its I/O resources.
 * Probing disables memory and I/O decoding while reading the size masks, then
 * restores the BAR values and command register. Decoding of a host bridge stays
 * on. All six entries in bars are filled in. Unused entries are marked absent.
 *
 * The whole probe runs in the PCI critical section. The caller must not hold it.
 *
 * @param host PCI host that provides configuration access and address translation.
 * @param device PCI device whose BARs are being examined. Base.Class and
 *               Base.Subclass must be set, as they tell a host bridge.
 * @param headerType PCI header type, used to determine how many BARs to probe.
 * @param bars Output array receiving the six BAR descriptions.
 * @return None.
 */
__EXTERN void
PciProbeBars(
    _In_  struct PciHost*         host,
    _In_  const struct BusDevice* device,
    _In_  uint32_t                headerType,
    _Out_ struct PciBar           bars[PCI_BAR_COUNT]);

/**
 * @brief Describes a BAR's bus range and translates it to a CPU address.
 *
 * If firmware described the host windows, the range must fit one of them.
 * Otherwise, the bus address is also used as the CPU address. State records
 * whether the BAR can be used, including absent, unassigned and invalid ranges.
 * The description keeps the original bus address even when translation fails.
 * The device's BAR is unchanged.
 *
 * @param host PCI host whose windows are used for translation.
 * @param space Resource type: PCI I/O, 32-bit memory, or 64-bit memory.
 * @param attributes PCI BAR flags associated with the range.
 * @param address Existing address assigned to the resource on the PCI bus.
 * @param size Length of the resource in bytes.
 * @param bar Receives the range, CPU address and state.
 * @return None.
 */
__EXTERN void
PciDescribeBar(
    _In_  struct PciHost* host,
    _In_  uint32_t        space,
    _In_  uint32_t        attributes,
    _In_  uint64_t        address,
    _In_  uint64_t        size,
    _Out_ struct PciBar*  bar);

/**
 * @brief Describes a BAR that deviced has just written an address to.
 *
 * Works like PciDescribeBar, except that bus address 0 is a real address
 * here. A BAR reads 0 after reset, so PciDescribeBar must treat a probed 0 as
 * unassigned. When deviced writes 0 itself, the BAR does decode bus address 0.
 * The RP1 node in the BCM2712 device trees expects RP1's peripheral BAR there.
 *
 * @param host PCI host whose windows are used for translation.
 * @param space Resource type: PCI I/O, 32-bit memory, or 64-bit memory.
 * @param attributes PCI BAR flags associated with the range.
 * @param address Bus address that was written to the BAR. May be 0.
 * @param size Length of the resource in bytes.
 * @param bar Receives the range, CPU address and state.
 * @return None.
 */
__EXTERN void
PciDescribeAssignedBar(
    _In_  struct PciHost* host,
    _In_  uint32_t        space,
    _In_  uint32_t        attributes,
    _In_  uint64_t        address,
    _In_  uint64_t        size,
    _Out_ struct PciBar*  bar);

/**
 * @brief Logs warnings for BARs that cannot be used.
 *
 * Checks all six entries. Unassigned and invalid BARs produce warnings. Absent
 * and assigned BARs are skipped. On a host with windows, unassigned and
 * out-of-window BARs only produce trace messages. They are looked at again
 * after the scan, where PciAssignHostBars places them or
 * PciFirmwareSetupRecord warns about them. The descriptions and device
 * resources are left unchanged.
 *
 * @param host PCI host used to identify the segment in diagnostic messages.
 * @param device PCI device used to identify the function in diagnostic messages.
 * @param bars The six BAR descriptions to check.
 * @return None.
 */
__EXTERN void
PciDiagnoseBars(
    _In_ struct PciHost*         host,
    _In_ const struct BusDevice* device,
    _In_ const struct PciBar     bars[PCI_BAR_COUNT]);

/**
 * @brief Creates device I/O resources for assigned BARs.
 *
 * Each range must fit the platform's address limits. Memory BARs become memory
 * resources. I/O BARs become port or memory resources according to the host's
 * I/O policy. Entries use the same slots as the BAR descriptions.
 * BAR addresses in configuration space stay unchanged.
 *
 * If a range is unsupported or resource creation fails, log the error and
 * continue with the remaining BARs.
 *
 * @param host PCI host whose I/O resource policy determines how BARs are exposed.
 * @param device Device whose I/O resource entries are populated.
 * @param bars The six BAR descriptions to register.
 * @return None.
 */
__EXTERN void
PciRegisterBars(
    _In_ struct PciHost*     host,
    _In_ struct BusDevice*   device,
    _In_ const struct PciBar bars[PCI_BAR_COUNT]);

/**
 * @brief Assigns addresses to BARs that are unassigned or lie outside the host
 * windows. This must be called after the host has been fully scanned, and
 * before anything on it is published.
 *
 * Addresses are taken from the firmware windows of the host and from the ranges
 * that bridges already forward. Ranges used by already assigned BARs and by
 * sibling bridge windows are left out, so new addresses never overlap them.
 * BARs whose initial value falls outside the host windows (such as 32-bit BARs
 * left holding their size-probe masks against BCM2712's 0xfffffffc window) are
 * reassigned the same way as zeroed BARs and do not block placement inside a
 * window. Each window is filled from its lowest address, and bus address 0 is
 * used when a window starts there. The BARs of one device are placed largest
 * first (the lowest BAR number first for equal sizes), as Linux does. Device
 * trees written for Linux can depend on that order. The RP1 node of the
 * BCM2712 trees expects BAR1 at bus address 0 and BAR2 right after it.
 *
 * A BAR that gets no address costs its own function only. Its state becomes
 * PciBarUnplaced with one error line, and the memory or I/O decoding of the
 * function is turned off, so the BAR cannot answer at the address it happens to
 * hold. The other BARs and functions still get their addresses. Later calls
 * leave such a BAR as it is, so startup can repeat the call.
 * PciFunctionHasUnplacedBar tells the code that turns decoding on. A bridge
 * without memory decoding forwards nothing, so the BARs behind it end up
 * unplaced as well.
 *
 * A window with PCI_WINDOW_KEEP_ONLY is never used for a new address. Each BAR
 * is written in the PCI critical section. The caller must not hold it.
 *
 * An ACPI host follows other rules (docs/pci-bar-assignment-design.md). The first
 * call records what firmware set up (PciFirmwareSetupRecord in firmware-setup.h)
 * and gives an address to each BAR that firmware left without one that works. A
 * BAR that firmware placed is never written, and no bridge window that firmware
 * opened is. A closed memory window is opened when such a BAR needs it
 * (bridge-windows.h). The BARs of one bus go largest first, and PciPlacementFind
 * (bar-placement.h) picks the address. At the end each bridge with a working BAR
 * behind it gets the forwarding and the bus mastering that it lacks. A BAR that
 * finds no place is refused like an unplaced one above, with one error line for
 * each function and kind of decoding. When something else needs that decoding,
 * the BAR stays as it is with a warning: on a bridge, on a display function that
 * decodes memory, and on an IDE controller with a channel on the fixed ports.
 * Nothing is placed or refused when a window of the host was left out, when it
 * has no window, or when the ranges to keep out of are not all known. Later calls
 * do nothing there.
 *
 * Hosts with no firmware description keep their existing resource policy. If a
 * BAR or the command register cannot be put back, the whole host stops: later
 * calls return OS_ENOTSUPPORTED without touching configuration space until the
 * host is torn down. Decoding that cannot be turned off stops a device tree host
 * as well. On an ACPI host it costs that function only, as a PC has a single PCI
 * host and some chipset functions may have fixed bits. The old command is put
 * back, and the function stays as it was, with one error line.
 *
 * @param root The root device of the host. The device tree below it must be fully
 *             scanned and stable, and no drivers can be bound yet.
 * @return OS_EOK when every BAR is placed or given up on. OS_EUNKNOWN when the
 *         configuration of the host is no longer known, and OS_ENOTSUPPORTED
 *         on every call after that.
 */
__EXTERN oserr_t
PciAssignHostBars(
    _In_ struct PciDevice* root);

/**
 * @brief Refuses the placed BARs of a function that the kernel did not register.
 * They are refused as in PciAssignHostBars. A BAR that firmware placed is not
 * looked at.
 *
 * Call it right after PciRegisterBars. The caller must not hold the PCI critical
 * section. A second call for the same function does nothing.
 *
 * @param device   The function.
 * @param ioSpaces The resources that PciRegisterBars filled in, one for each BAR.
 */
__EXTERN void
PciRefuseUnregisteredBars(
    _In_ struct PciDevice* device,
    _In_ const DeviceIo_t  ioSpaces[PCI_BAR_COUNT]);

/**
 * @brief Writes every BAR of a function again with the address in its description. Used
 * after the function was switched on, as it may have lost its BARs (power.h).
 *
 * A BAR without an address is left alone, and so is one that was refused. Each BAR is
 * written with decoding off and read back, and the command register is put back, as when
 * PciAssignHostBars gives out a new address. The same rules hold for a BAR or a command
 * register that does not take its value. The caller must not hold the PCI critical
 * section.
 *
 * @param device  The function.
 * @param barsOut Receives a bit for each BAR that was written, BAR0 in bit 0. Valid only
 *                on success.
 * @return OS_EOK when every BAR holds its address. The error of the first BAR that does
 *         not. The BARs after it are not written then.
 */
__EXTERN oserr_t
PciRestoreBars(
    _InOut_ struct PciDevice* device,
    _Out_   unsigned int*     barsOut);

/**
 * @brief Tells whether a BAR has a size, but no address inside the host
 * windows: it is unassigned or outside of them. On a host whose windows are
 * assignable, PciAssignHostBars gives such a BAR an address before anything is
 * published. On an ACPI host more BARs can be without an address that works.
 *
 * @param bar The BAR description.
 * @return Nonzero when the BAR still needs an address.
 */
__EXTERN int
PciBarNeedsAddress(
    _In_ const struct PciBar* bar);

/**
 * @brief Tells whether PciAssignHostBars gave up on a BAR of one kind of a
 * function. Decoding of that kind must stay off for the whole function, as one
 * command register bit covers all BARs of the kind.
 *
 * @param bars The six BAR descriptions of the function.
 * @param io Nonzero for I/O BARs, zero for memory BARs.
 * @return Nonzero when a BAR of the kind is PciBarUnplaced.
 */
__EXTERN int
PciFunctionHasUnplacedBar(
    _In_ const struct PciBar bars[PCI_BAR_COUNT],
    _In_ int                 io);

#endif //!__PCI_BARS_INTERFACE__

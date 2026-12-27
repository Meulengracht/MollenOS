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

#ifndef __DEVICED_BUS_PCI_HOST_PRIVATE_H__
#define __DEVICED_BUS_PCI_HOST_PRIVATE_H__

#include <bus/pci/firmware-setup.h>
#include <bus/pci/host.h>
#include <bus/pci/publish.h>
#include <ddk/io.h>
#include <os/types/acpi_pci.h>
#include <ds/list.h>

struct PciDevice;
struct FdtTree;
struct FdtPciHost;
struct PciDmaDescription;

/**
 * @brief Controller operations for PCI configuration, address translation and IRQs.
 * The host implementation supplies these callbacks and its optional DMA policy.
 */
struct PciHostOperations {
    /**
     * @brief Copy configured DMA ranges without giving callers private host state.
     * Optional: a host with no platform DMA policy leaves this callback NULL.
     * PciHostGetDmaDescription fills in the host identification and leaves the
     * caller's output unchanged on failure. A NULL callback means DMA is unsupported.
     *
     * @param host Host whose configured DMA ranges are requested.
     * @param description Receives address ranges and cache policy on success.
     * @return OS_EOK on success, or an error if DMA configuration is unavailable.
     */
    oserr_t (*GetDmaDescription)(
        _In_  struct PciHost*           host,
        _Out_ struct PciDmaDescription* description);

    /**
     * @brief Read from the PCI configuration space.
     *
     * @param host The PCI host to read from.
     * @param bus The bus number of the target device.
     * @param slot The slot number of the target device.
     * @param function The function number of the target device.
     * @param reg Byte offset within the configuration space.
     * @param width Number of bytes to read.
     * @return The value read from the configuration space.
     */
    size_t (*Read)(
        _In_ struct PciHost* host,
        _In_ unsigned int   bus,
        _In_ unsigned int   slot,
        _In_ unsigned int   function,
        _In_ size_t         reg,
        _In_ size_t         width);

    /**
     * @brief Write to the PCI configuration space.
     *
     * @param host The PCI host to write to.
     * @param bus The bus number of the target device.
     * @param slot The slot number of the target device.
     * @param function The function number of the target device.
     * @param reg Byte offset within the configuration space.
     * @param value The value to write.
     * @param width Number of bytes to write.
     */
    void (*Write)(
        _In_ struct PciHost* host,
        _In_ unsigned int   bus,
        _In_ unsigned int   slot,
        _In_ unsigned int   function,
        _In_ size_t         reg,
        _In_ size_t         value,
        _In_ size_t         width);

    /**
     * @brief Releases state used only by this host implementation. Common teardown
     * releases the main I/O mapping, firmware tree reference and host allocation.
     *
     * @param host The PCI host to destroy.
     * @return OS_EOK after controller cleanup, or an error keeping the context and
     *         operations valid for retry. Do not release the main host mapping.
     */
    oserr_t (*Destroy)(
        _In_ struct PciHost* host);

    /**
     * @brief Resolve the interrupt for a PCI device.
     *
     * @param host The PCI host to use for resolution.
     * @param bus The bus number of the target device.
     * @param slot The slot number of the target device.
     * @param function The function number of the target device.
     * @param pin PCI interrupt pin, from 1 (INTA) through 4 (INTD).
     * @param lineOut The output interrupt line.
     * @param flagsOut The output interrupt flags.
     * @return An error code indicating success or failure.
     */
    oserr_t (*ResolveInterrupt)(
        _In_  struct PciHost* host,
        _In_  unsigned int   bus,
        _In_  unsigned int   slot,
        _In_  unsigned int   function,
        _In_  unsigned int   pin,
        _Out_ int*           lineOut,
        _Out_ unsigned int*  flagsOut);
};

/**
 * @brief Where the address windows of a host come from, and what they allow.
 */
enum PciHostWindowPolicy {
    // No firmware windows. BARs are used where firmware placed them, without
    // translation. Legacy hosts stay here. A zeroed host starts here.
    PciHostWindowsAbsent = 0,
    // Windows from ACPI _CRS, of a root that lost a window to a fault. BARs must
    // fit them, and are never moved or assigned, as a BAR in the lost window
    // would look misplaced.
    PciHostWindowsFixed,
    // Windows from ACPI _CRS that are complete. What firmware placed stays where
    // it is, and only BARs without an address that works get a new one. An empty
    // list means no BAR can be mapped.
    PciHostWindowsKeepAndFill,
    // Windows from the device tree. BARs must fit them, and BARs without an
    // address are assigned from them.
    PciHostWindowsAssignable
};

/**
 * @brief Host windows copied from firmware and what they allow. DMA ranges are
 * separate because they describe RAM accessed by devices.
 *
 * LeftOut lists the ranges that ACPI names for the host but that can't be used
 * as windows (PCI_WINDOW_LEFT_OUT). BARs never use them. The device addresses of
 * translated DMA must stay out of them, and so must the new BAR addresses of the
 * other roots. A host that has one gets no new BAR address itself. LeftOut
 * points into the allocation of Windows and is never freed on its own.
 */
struct PciHostResources {
    struct PciAddressWindow* Windows;
    size_t                   Count;
    struct PciAddressWindow* LeftOut;
    size_t                   LeftOutCount;
    enum PciHostWindowPolicy Policy;
};

/**
 * @brief Tell whether the host has firmware windows that BARs must fit.
 *
 * @param resources The windows of the host.
 * @return Non-zero unless the policy is PciHostWindowsAbsent.
 */
static inline int
PciHostHasWindows(
    _In_ const struct PciHostResources* resources)
{
    return resources->Policy != PciHostWindowsAbsent;
}

enum PciHostState {
    // No error is recorded. Startup may scan and publish the host.
    PciHostReady,
    // The last scan missed functions. The next startup attempt scans the host
    // again before publishing it.
    PciHostScanIncomplete,
    // Startup cannot finish with the current description. Unpublishing the host
    // allows a new attempt.
    PciHostFailed,
    // A failed BAR write could not be rolled back, so the configuration of a
    // function is unknown. Startup stays blocked until host teardown.
    PciHostConfigurationUnknown,
    // Teardown has started. Startup attempts return OS_EBUSY.
    PciHostRemoving
};

struct PciHostStatus {
    enum PciHostState State;
    oserr_t           Error;
};

/**
 * @brief Represents one PCI controller, its segment and bus range, and any
 * firmware data used to describe its devices. Configuration access is provided
 * separately from the way device I/O resources are exposed to drivers.
 */
typedef struct PciHost {
    DeviceIo_t                   IoSpace;
    // Keep completed teardown stages separate from unfinished mapping cleanup.
    int                          IoAcquired;
    // Links unfinished constructor cleanup owned by discovery.
    struct PciHost*              CleanupNext;
    struct PciHostStatus         Status;
    int                          LegacyScan;
    enum PciIoResourcePolicy     IoResourcePolicy;
    // Tells the scan whether it must check a link before it sends requests across.
    enum PciHostDownLinkRead     DownLinkRead;
    int                          IsExtended;
    struct PciHostIdentification Identification;

    const struct PciHostOperations* Operations;
    void*                           OpContext;

    struct PciHostResources    Resources;
    // What firmware set up, on an ACPI host (PciFirmwareSetupRecord). The record
    // is NULL in every state but PciFirmwareSetupRecorded. It points to the
    // devices of the host and is freed with it.
    struct PciFirmwareSetup*   FirmwareSetup;
    enum PciFirmwareSetupState FirmwareSetupState;
    uint32_t                   AcpiRootId;
    // The result of reading the DMA rules of the root, which happens once at
    // boot. A failure is stored here instead of in the window data, so it does
    // not stop the host from being used. It is final, as the rules are never
    // read again. PciHostGetAcpiDma answers OS_ENOTSUPPORTED for every failure,
    // so that no caller tries again.
    uint32_t                   AcpiDmaStatus;
    AcpiPciDma_t               AcpiDma;
    const struct FdtPciHost*   Firmware;
    uuid_t                     InterruptControllerId;
    // One bit per bus number, covering all 256 PCI buses.
    uint8_t                    ScannedBuses[32];
    struct PciDevice*          RootDevice;
    // Includes PCI descriptions and every attached bus, such as RP1.
    struct PciPublication      Publication;
    struct FdtTree*            FirmwareTree;
} PciHost_t;

static inline void
__PciHostSetState(
    _In_ PciHost_t*        host,
    _In_ enum PciHostState state,
    _In_ oserr_t           error)
{
    host->Status.State = state;
    host->Status.Error = error;
}

/**
 * @brief Tells whether the DMA of the functions below a host passes an IOMMU.
 *
 * Only an ACPI root can report this. The kernel's answer is stored in AcpiDma
 * and AcpiDmaStatus before the host is scanned. A root that reports
 * ACPI_PCI_DMA_TRANSLATED needs a translated DMA domain for each function, or
 * for its function group, before that function may use DMA. Hosts without an
 * ACPI root, and roots whose answer failed, are not translated.
 *
 * @param host Host whose stored ACPI answer is read.
 * @return Non-zero for a translated host, 0 otherwise.
 */
static inline int
PciHostIsTranslated(
    _In_ const PciHost_t* host)
{
    return host->AcpiRootId != 0 && host->AcpiDmaStatus == OS_EOK &&
        (host->AcpiDma.Flags & ACPI_PCI_DMA_TRANSLATED) != 0;
}

/**
 * @brief Copies the ACPI root information, the CPU windows and the ranges that
 * were left out into a host.
 * The host must not have any windows yet. The DMA status is copied even when DMA
 * is not available, so the host can still be used for configuration access and
 * interrupts. A copied failure stays for the lifetime of the host.
 *
 * @param host The unregistered host. The copied windows are freed when the host
 *             is torn down.
 * @param root The root information from the kernel. Its Id is used to query the
 *             windows.
 * @return OS_EOK once the root and all windows have been copied. On failure
 *         the host is not changed.
 */
__EXTERN oserr_t
PciHostLoadAcpiRoot(
    _In_ PciHost_t*                host,
    _In_ const struct AcpiPciRoot* root);

/**
 * @brief Converts the device-tree windows of the host into the common window
 * format. This must be called before the host is registered. If the host
 * already has windows, they are left as they are.
 *
 * @param host The host to load windows into. The windows are read from the
 *             device-tree description in Firmware.
 * @return OS_EOK on success, or an error if a window is invalid or memory could
 *         not be allocated.
 */
__EXTERN oserr_t
PciHostLoadDtWindows(
    _In_ PciHost_t* host);

extern list_t g_pciDevices;
extern list_t g_pciRoots;

/**
 * @brief Keeps firmware data mapped for a host before registering it. If
 * registration fails, the caller keeps the host and this function drops its
 * temporary reference to the firmware data. Successful registration transfers
 * the host to PCI teardown.
 *
 * @param host The host being attached.
 * @param tree Shared firmware tree whose reference count is increased on success,
 *             or NULL for ACPI or legacy hosts.
 * @return OS_EOK on registration, OS_EEXISTS if already attached, or a registration error.
 */
__EXTERN oserr_t
PciHostAttach(
    _In_ PciHost_t*      host,
    _In_ struct FdtTree* tree);

/**
 * @brief Finds a function while the caller holds the PCI critical section.
 *
 * @param segment PCI segment containing the device.
 * @param bus PCI bus number.
 * @param slot Device slot on the bus.
 * @param function Function number within the slot.
 * @return Matching device, or NULL if no discovered device has this address.
 */
__EXTERN struct PciDevice*
PciFindDevice(
    _In_ unsigned int segment,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function);

/**
 * @brief Finds the registered host whose segment and bus range hold a bus.
 * Call it while holding the PCI critical section, and use the host only
 * until the critical section is left.
 *
 * @param segment PCI segment of the bus.
 * @param bus PCI bus number.
 * @return The host, or NULL when no registered host covers the bus, or when
 *         the host that covers it is being torn down or has lost its
 *         configuration access.
 */
__EXTERN PciHost_t*
PciFindHost(
    _In_ unsigned int segment,
    _In_ unsigned int bus);

/**
 * @brief Lock the PCI critical section before accessing shared host or device data.
 * The caller may hold the DMA lock. Never take the DMA lock, call the DMA
 * service, or add or remove a device inside the section (see
 * DmDmaBeginHostStart in core/dma.h for the lock order). A call that only takes
 * the device registry lock, such as DmDeviceDmaInUse, is allowed.
 */
__EXTERN void
PciCriticalSectionEnter(void);

/**
 * @brief Releases the lock taken by PciCriticalSectionEnter.
 */
__EXTERN void
PciCriticalSectionLeave(void);

#endif // __DEVICED_BUS_PCI_HOST_PRIVATE_H__

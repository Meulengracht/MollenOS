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
 */

#ifndef __OS_TYPES_DMA_ATTACHMENT_H__
#define __OS_TYPES_DMA_ATTACHMENT_H__

#include <os/types/dma.h>
#include <os/types/pci_window.h>

#define DMA_ATTACHMENT_VERSION      1U
#define DMA_MANAGER_MAX_ATTACHMENTS 256U
#define DMA_MANAGER_MAX_EVENTS      32U

// Event flags sent to the device manager when an attachment needs attention.
// - DMA_ATTACHMENT_IDLE: the driver closed its binding normally.
// - DMA_ATTACHMENT_STOP_REQUIRED: access was cut off or the driver exited with
//   DMA active, so the manager must physically stop the hardware first.
// - DMA_ATTACHMENT_CLEANUP_FAILED: an earlier stop cleanup hit an error and
//   needs to be retried.
// - DMA_ATTACHMENT_DEVICE_FAULT: the IOMMU refused a DMA access from this
//   device or from one that shares its hardware ID. The access reached no
//   memory. The kernel has not stopped or blocked anything.
// Note that getting an event does not mean the hardware has already stopped.
#define DMA_ATTACHMENT_IDLE           0x1U
#define DMA_ATTACHMENT_STOP_REQUIRED  0x2U
#define DMA_ATTACHMENT_CLEANUP_FAILED 0x4U
#define DMA_ATTACHMENT_DEVICE_FAULT   0x8U

/**
 * @brief Describes a device's DMA setup as discovered by the bus manager.
 *
 * Device and Host are IDs from the device manager (deviced) registry, which
 * differ from kernel handles.
 *
 * Devices that share a bus path or a reset line cannot always be stopped on
 * their own without disturbing their neighbors. RequesterGroup and ResetGroup
 * mark those shared hardware links. Any two attachments with the same
 * RequesterGroup, or the same ResetGroup, are placed into one recovery group
 * so they get stopped together if something goes wrong. Linking also works
 * through a third device (if A shares a requester key with B, and B shares a
 * reset key with C, all three end up in one group). Both keys must be nonzero.
 * The two fields use separate key spaces, so a RequesterGroup of 5 does not
 * match a ResetGroup of 5. They are also separate from hardware IDs and process
 * security IDs.
 *
 * AddressLimit sets the highest device address the hardware can reach
 * (inclusive). CachePolicy must be SHMDeviceCacheCoherent (hardware sees CPU
 * caches on its own) or SHMDeviceCacheNonCoherent (software must flush and
 * invalidate CPU caches around transfers). RangeCount must be 1 through
 * DMA_MAX_RANGES and gives how many entries in Ranges translate physical RAM
 * addresses to device addresses. Reserved and unused Ranges entries must be 0.
 */
typedef struct OSDmaAttachmentParameters {
    uint32_t              Version;
    uint32_t              Reserved;
    uuid_t                Device;
    uuid_t                Host;
    uint64_t              RequesterGroup;
    uint64_t              ResetGroup;
    uint64_t              AddressLimit;
    uint32_t              CachePolicy;
    uint32_t              RangeCount;
    struct SHMDeviceRange Ranges[DMA_MAX_RANGES];
} OSDmaAttachmentParameters_t;

/**
 * @brief Identifies one registered attachment inside a DMA manager.
 * Zero is invalid, and IDs are never reused once freed.
 */
typedef struct OSDmaAttachmentId {
    uint64_t Value;
} OSDmaAttachmentId_t;

// Translated DMA domains (docs/iommu-patch-4b.md, B4). A domain is one IOMMU
// address space that a set of devices shares. The device manager creates it,
// registers its devices into it and destroys it. The kernel finds the IOMMU
// unit and the hardware IDs for every requester by itself.
#define DMA_REQUESTER_PCI         1U
#define DMA_REQUESTER_DEVICE_TREE 2U
#define DMA_REQUESTER_ACPI        3U
#define DMA_DOMAIN_MAX_MEMBERS    32U
#define DMA_ACPI_PATH_MAX         128U

// Most memory windows one domain request can list. A PCI root normally has
// two to four memory windows, so this leaves room for the roots of several
// requesters.
#define DMA_DOMAIN_MAX_WINDOWS 32U

// Most steps in the path of a PCI requester. A path has one step for each
// bridge above the function and one for the function itself, so this allows
// seven bridges.
#define DMA_PCI_PATH_MAX 8U

/**
 * @brief One sender of DMA requests, as the bus names it.
 *
 * Kind must be DMA_REQUESTER_PCI, DMA_REQUESTER_DEVICE_TREE or
 * DMA_REQUESTER_ACPI.
 * For DMA_REQUESTER_PCI, Segment is the PCI segment group and Id is the PCI
 * requester ID (bus in bits 15:8, device in bits 7:3, function in bits 2:0).
 * For DMA_REQUESTER_DEVICE_TREE, Segment must be 0 and Id is the Device Tree
 * phandle of the device node (nonzero and not UINT32_MAX).
 * For DMA_REQUESTER_ACPI, Segment and Id must be 0, RequesterCount must be 1,
 * WindowCount must be 0, and AcpiPath on OSDmaDomainParameters_t names the
 * device. Reserved must be 0.
 *
 * RootBus, PathLength and Path tell where a PCI function sits in the bus
 * tree. The kernel cannot read the bus numbers of bridges, so the device
 * manager passes this path with every PCI requester. RootBus is the number of
 * the bus that the path starts on, directly below the PCI root. Each of the
 * first PathLength bytes of Path is one step down the tree: the device number
 * in bits 7:3 and the function number in bits 2:0. Every step before the last
 * is a bridge, and the next step is on the bus below that bridge. The last
 * step is the function itself, so it equals the low byte of Id. PathLength
 * must be 1 through DMA_PCI_PATH_MAX, and unused Path bytes must be 0. A
 * function with one step is on RootBus. A function with more steps is on
 * another bus. For DMA_REQUESTER_DEVICE_TREE and DMA_REQUESTER_ACPI all three
 * fields must be 0.
 *
 * DMA_ATTACHMENT_VERSION did not change when the path was added, so the
 * version cannot tell the two layouts apart. The kernel and the device
 * manager must come from the same build.
 */
typedef struct OSDmaRequester {
    uint32_t Kind;
    uint32_t Segment;
    uint32_t Id;
    uint8_t  RootBus;
    uint8_t  PathLength;
    uint8_t  Reserved[2];
    uint8_t  Path[DMA_PCI_PATH_MAX];
} OSDmaRequester_t;

/**
 * @brief Request to create and connect one translated DMA domain.
 *
 * Version must be DMA_ATTACHMENT_VERSION. Flags must be 0. Host is the device
 * manager ID of the host bridge or parent controller. The first
 * RequesterCount entries of Requesters list every requester whose DMA goes
 * through the domain, and the first DeviceCount entries of Devices list the
 * device manager IDs that may register into it. Both counts must be 1 through
 * DMA_DOMAIN_MAX_MEMBERS, neither list may hold duplicates, and unused entries
 * must be 0. AddressLimit is the highest device address (inclusive) that any
 * member may use. The kernel may lower it to fit the IOMMU unit and the PCI
 * root.
 *
 * The first WindowCount entries of Windows are the memory windows of every
 * PCI root that a requester sits below, in bus addresses. The kernel never
 * hands out a device address inside them, because another device on the bus
 * can claim such an address before it reaches the IOMMU. The kernel cannot
 * find these windows itself, so a missing window is not caught. WindowCount
 * may be 0 (a root without memory windows) and at most
 * DMA_DOMAIN_MAX_WINDOWS. Each entry must be PciAddressMemory32 or
 * PciAddressMemory64, have no attribute other than PCI_WINDOW_PREFETCHABLE,
 * have a nonzero length, and must not wrap past the end of the address space
 * on the bus or the CPU side. An entry equal in every field to an earlier one
 * is refused. Unused entries must be 0.
 *
 * AcpiPath holds the NUL-terminated absolute ACPI path (starting with '\\')
 * when Requester[0].Kind is DMA_REQUESTER_ACPI, with every byte after the
 * terminator set to 0. For all other requester kinds, AcpiPath must be all 0.
 */
typedef struct OSDmaDomainParameters {
    uint32_t                Version;
    uint32_t                Flags;
    uuid_t                  Host;
    uint32_t                RequesterCount;
    uint32_t                DeviceCount;
    uint32_t                WindowCount;
    uint64_t                AddressLimit;
    OSDmaRequester_t        Requesters[DMA_DOMAIN_MAX_MEMBERS];
    uuid_t                  Devices[DMA_DOMAIN_MAX_MEMBERS];
    struct PciAddressWindow Windows[DMA_DOMAIN_MAX_WINDOWS];
    char                    AcpiPath[DMA_ACPI_PATH_MAX];
} OSDmaDomainParameters_t;

/**
 * @brief Identifies one translated DMA domain inside a DMA manager.
 * Zero is invalid, and IDs are never reused.
 */
typedef struct OSDmaDomainId {
    uint64_t Value;
} OSDmaDomainId_t;

/**
 * @brief Request to register one device of a translated domain.
 *
 * Version must be DMA_ATTACHMENT_VERSION. Device must be listed in the
 * Devices of the domain named by Domain. ResetGroup is a nonzero key shared by
 * devices that can only be reset together, as in OSDmaAttachmentParameters_t.
 * AddressLimit is the highest device address (inclusive) that the device can
 * use. It may be above the domain's limit, which the caller cannot see. The
 * kernel then uses the domain's limit. The address ranges, the host,
 * the requester group and the cache policy come from the domain.
 */
typedef struct OSDmaTranslatedAttachmentParameters {
    uint32_t        Version;
    uuid_t          Device;
    OSDmaDomainId_t Domain;
    uint64_t        ResetGroup;
    uint64_t        AddressLimit;
} OSDmaTranslatedAttachmentParameters_t;

/**
 * @brief Event sent to the device manager when an attachment changes state.
 *
 * Attachment identifies which device entry changed inside this manager.
 * Generation identifies which driver binding session the event is for.
 * StopEpoch counts which forced-stop round this event belongs to (it starts at
 * 1 and goes up each time the recovery group is stopped and reused, or stays 0
 * when the driver closed its binding cleanly). Reasons is a bitmask of
 * DMA_ATTACHMENT_* flags, and Reserved is always 0.
 *
 * The kernel can deliver the same event more than once. An event is only a
 * signal to go inspect the device. Always check the device state and verify
 * that hardware transfers have actually stopped before freeing resources.
 */
typedef struct OSDmaAttachmentEvent {
    uint64_t Attachment;
    uint64_t Generation;
    uint64_t StopEpoch;
    uint32_t Reasons;
    uint32_t Reserved;
} OSDmaAttachmentEvent_t;

/**
 * @brief Request to let a driver perform DMA on an attachment.
 *
 * Attachment and RequestId must be nonzero. Principal is the security group ID
 * of the target driver process (the process group that owns its handles). Once
 * the first bind succeeds, only that same Principal can bind to this attachment
 * until the attachment is removed.
 *
 * Send a larger RequestId for each new bind on the same attachment, staying
 * below UINT64_MAX (hitting UINT64_MAX means the counter ran out). If a reply
 * gets lost, resending the exact same RequestId returns the existing binding
 * handle and generation, provided that binding is still active and the driver
 * still holds its handle. Failed bind attempts leave the last successful
 * RequestId unchanged.
 */
typedef struct OSDmaBindParameters {
    uint64_t Attachment;
    uint64_t Principal;
    uint64_t RequestId;
} OSDmaBindParameters_t;

/**
 * @brief Binding handle and generation returned when binding an attachment.
 *
 * The kernel puts Handle straight into the driver's handle table, so the
 * calling manager cannot use that handle itself and passing this struct to
 * another process gives that process no access. Generation is a nonzero counter
 * that never repeats within the same manager. Reserved is always 0.
 */
typedef struct OSDmaBindingResult {
    uuid_t   Handle;
    uint32_t Reserved;
    uint64_t Generation;
} OSDmaBindingResult_t;

/**
 * @brief Options passed by a driver when opening a DMA context from a binding.
 *
 * Generation must match the number returned when the binding was created.
 * AddressLimit lets the driver lower the device's allowed address ceiling (for
 * instance, if a chip revision has a smaller limit), though it can never raise
 * the ceiling set at registration.
 */
typedef struct OSDmaBoundOpenParameters {
    uint64_t Generation;
    uint64_t AddressLimit;
} OSDmaBoundOpenParameters_t;

/**
 * @brief Ticket used to confirm that a recovery group has stopped DMA.
 *
 * PrepareStop fills this in with nonzero RecoveryGroup and Epoch values below
 * UINT64_MAX, tying the stop request to one specific group and stop round so
 * an old ticket cannot affect a newer session. Physically stop every device in
 * that recovery group before passing the ticket to CompleteStop.
 */
typedef struct OSDmaStopTicket {
    uint64_t RecoveryGroup;
    uint64_t Epoch;
} OSDmaStopTicket_t;

#endif //!__OS_TYPES_DMA_ATTACHMENT_H__

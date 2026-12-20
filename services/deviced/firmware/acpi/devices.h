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
 * The list of ACPI namespace devices that the ACPI device bus publishes
 * (stages B1 and B2 of docs/acpi-device-bus-design.md). devices.c walks the
 * namespace on the AML thread and fills the list, with the _CRS resources of
 * each device it publishes (resources.c). The bus (bus/acpi) reads it,
 * publishes the devices and answers the requests of their drivers. This header does not include ACPICA, so the bus
 * cannot call ACPICA. Every namespace call goes through the AML thread.
 *
 * Only built in builds with ACPI support.
 */

#ifndef __FIRMWARE_ACPI_DEVICES_H__
#define __FIRMWARE_ACPI_DEVICES_H__

#include <ddk/devices/acpi.h>
#include <firmware/acpi/resources.h>
#include <os/osdefs.h>

// Index value that names no device of the list: the bus root.
#define ACPI_NODE_NONE UINT32_MAX

/**
 * What the bus does with one namespace device. The walk decides it once,
 * in this order: _STA (D13), then the identity (D14, D26).
 */
enum AcpiNodeRole {
    // Has a _HID, is present and enabled, and no rule leaves it out. It is
    // published, and a driver may be bound to it from stage B3 on.
    AcpiNodePublished,
    // Published with ACPI_DEVICE_KERNEL_MANAGED and never bound (D26).
    // Reason says why: a device ID the kernel drives, or the console.
    AcpiNodeKernelManaged,
    // Has a _HID the bus never publishes (D14): PCI roots and PCI interrupt
    // links (the PCI bus uses them), containers, processors, the GED and the
    // Windows power engine plug-in. Reason names the group. Its children are
    // walked.
    AcpiNodeSkipped,
    // Has _ADR and no _HID: a PCI root port, a USB hub or port. It belongs to
    // its parent's bus and is kept as a companion of Owner (D14).
    AcpiNodeCompanion,
    // Has neither _HID nor _ADR. Not published. Its children are walked.
    AcpiNodeNoIdentity,
    // _STA says present but not enabled, or not present but functioning.
    // Not published. Its children are walked (D13).
    AcpiNodeHidden,
    // _STA says neither present nor functioning. Not published, and neither
    // are its children (AcpiNodeBelowAbsent).
    AcpiNodeAbsent,
    // An ancestor is AcpiNodeAbsent. No method of it is run.
    AcpiNodeBelowAbsent,
    // _STA failed. Not published. Its children are walked, and the walk
    // logs one line for it (D13). Failure holds the ACPICA error.
    AcpiNodeStatusFailed,
    // The identity can't be described: the path or the _HID does not fit
    // AcpiDevice_t, or the _HID could not be read. Reason says which. Not
    // published. Its children are walked.
    AcpiNodeRefused
};

/**
 * How the DMA of a device relates to the CPU caches, from _CCA (D21). A
 * device inherits the _CCA of the nearest device above it that has one,
 * and then its own _CCA is not read (ACPI 6.5, section 6.2.17).
 */
enum AcpiNodeCoherency {
    // Neither the device nor a device above it has _CCA. On AArch64 such a
    // device gets no DMA (D21). On x86 its DMA is coherent.
    AcpiCoherencyMissing,
    // _CCA is 0: the device does not see data in the CPU caches, so software
    // flushes and invalidates them around each transfer.
    AcpiCoherencyNonCoherent,
    // _CCA is 1: hardware keeps the device's DMA coherent with the caches.
    AcpiCoherencyCoherent,
    // _CCA failed, or is not the integer 0 or 1. The device gets no DMA.
    AcpiCoherencyInvalid
};

/**
 * Whether the walk read a value that only some devices have: the HID
 * descriptor register of a HID over I2C device (_DSM) or the bus speed
 * table of a Qualcomm I2C controller (CLKD), stage N3 of
 * docs/acpi-input-design.md (I7, I11).
 */
enum AcpiValueState {
    // The device is not of the kind that has the value. Nothing was run.
    AcpiValueNotRead,
    // The value was read and is kept.
    AcpiValueRead,
    // The device has no such object.
    AcpiValueMissing,
    // The object failed or its answer has the wrong form. The walk logged
    // one warning.
    AcpiValueFailed
};

/**
 * @brief One device of the namespace, as the walk found it.
 * Description holds the identity in the form it is published in. Its Base is
 * zero apart from Length. Ids is empty (IdLength 0) without a _HID, and Path
 * is empty for AcpiNodeRefused when the path does not fit.
 * Parent is the index of the nearest device above it in the namespace, and
 * Owner the index of the nearest device above it that has a _HID. Both are
 * ACPI_NODE_NONE at the top. Handle is the ACPICA handle (ACPI_HANDLE), for
 * requests on the AML thread in later stages. Nothing else may use it.
 * Resources is read during the walk and does not change afterwards, so the
 * bus may read it from any thread. Coherency and HasDmaObject are read for
 * every device whose _STA does not hide its children, so its children can
 * inherit them.
 */
struct AcpiNode {
    enum AcpiNodeRole      Role;
    void*                  Handle;
    uint32_t               Parent;
    uint32_t               Owner;
    AcpiDevice_t           Description;
    // The _ADR value, when HasAddress is set.
    uint64_t               Address;
    int                    HasAddress;
    // The number of entries of _DEP. 0 without a _DEP.
    uint32_t               Dependencies;
    // A short text for the log: the group of a skipped or kernel-managed
    // device, or what made a device refused. NULL otherwise. Static text.
    const char*            Reason;
    // The ACPICA error text of a failed _STA, NULL otherwise. Static text.
    const char*            Failure;
    // The resources of _CRS (stage B2). Only read for a published or
    // kernel-managed device, AcpiResourcesNotRead for every other one.
    struct AcpiResources   Resources;
    // _CCA of the device or of the nearest device above it (stage B3).
    enum AcpiNodeCoherency Coherency;
    // Set when the device or a device above it has _DMA, which limits the
    // addresses its DMA may use. The bus does not support it (stage B3).
    int                    HasDmaObject;
    // The HID descriptor register from the HID over I2C _DSM, read for a
    // published device that lists PNP0C50 or ACPI0C50 (I7). Valid when
    // HidDescriptorState is AcpiValueRead.
    enum AcpiValueState    HidDescriptorState;
    uint32_t               HidDescriptorAddress;
    // The rows of CLKD, read for a published device that lists QCOM0F10
    // (I11). Valid when I2cClockState is AcpiValueRead.
    enum AcpiValueState    I2cClockState;
    uint32_t               I2cClockCount;
    struct DeviceI2cClock  I2cClocks[DEVICE_CONNECTIONS_MAX_I2C_CLOCKS];
};

/**
 * @brief The devices of the namespace in walk order, a parent always before
 * its children. ACPICA's own \_SB_ and \_TZ_ are left out, so Count matches
 * the device count of the namespace summary line.
 */
struct AcpiNodeList {
    struct AcpiNode* Nodes;
    uint32_t         Count;
    uint32_t         Capacity;
};

/**
 * @brief Walks the namespace on the AML thread and lists every device with
 * the role the bus gives it. Waits for the answer.
 *
 * @param list Receives the list. Must be zero-initialized. Release it with
 *             AcpiNodeListDestroy, also after a failure.
 * @return OS_EOK. OS_ENOENT when the system has no namespace (no ACPI
 *         tables). OS_EOOM when the list could not grow. The error of the
 *         namespace step when it failed. Every error is logged.
 */
__EXTERN oserr_t
AcpiNamespaceListDevices(
    _Out_ struct AcpiNodeList* list);

/**
 * @brief Frees the nodes of a list, with the resources of each, and empties
 * it.
 *
 * @param list The list. May be empty.
 */
__EXTERN void
AcpiNodeListDestroy(
    _InOut_ struct AcpiNodeList* list);

#endif //!__FIRMWARE_ACPI_DEVICES_H__

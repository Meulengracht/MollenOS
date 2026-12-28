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
 * The PCI roots of the ACPI namespace: their segment, bus range and address
 * windows, and the answer to deviced's PCI queries. See pci.h.
 *
 * Firmware describes the windows in _CRS, and some of it is wrong. A fault
 * costs as little as possible:
 *   A wrong length or two overlapping windows leave a window that is only good
 *   for the BARs in it (PCI_WINDOW_KEEP_ONLY).
 *   A range that can't be used as a window is left out (PCI_WINDOW_LEFT_OUT).
 *   A root without a usable bus range is left out. The other roots stay.
 * Every fault logs one line with the path of the root.
 *
 * The ACPI node of a PCI function is found here too. It is the device below the
 * node of the function's bus whose _ADR names the function.
 */

#include <ddk/devices/acpi.h>
#include <firmware/acpi/pci.h>
#include <os/syslog.h>
#include <stdlib.h>
#include <string.h>

// Longest namespace path of a root that is logged, with the ending zero.
#define __PCI_ROOT_PATH_LENGTH 128

struct __PciWindow {
    struct PciAddressWindow Value;
    struct __PciWindow*     Next;
};

/**
 * What the _CRS of a root says about its bus range. Exactly one bus number
 * descriptor is accepted. A wrong one leaves the root out.
 */
enum __PciBusRange {
    __PciBusRangeMissing,
    __PciBusRangeFound,
    __PciBusRangeWrong
};

/**
 * Windows holds the ranges that BARs may use. LeftOut holds the ranges that
 * the firmware names but deviced can't use.
 */
struct __PciRoot {
    struct AcpiPciRoot  Value;
    ACPI_HANDLE         Handle;
    char                Path[__PCI_ROOT_PATH_LENGTH];
    struct __PciWindow* Windows;
    struct __PciWindow* LeftOut;
    struct __PciRoot*   Next;
    enum __PciBusRange  BusRange;
};

/**
 * The ACPI node of a PCI function that a query found. An entry is never freed or
 * changed, as deviced's PCI code keeps the pointer to Path. A later query for the
 * same node gets the same entry.
 */
struct __PciNode {
    ACPI_HANDLE       Handle;
    char              Path[ACPI_DEVICE_MAX_PATH];
    struct __PciNode* Next;
};

static struct __PciNode* g_pciNodes;
static struct __PciRoot* g_pciRoots;
static uint32_t          g_pciRootCount;
static oserr_t           g_pciRootStatus = OS_ENOENT;

static ACPI_STATUS
__Integer(
    _In_  ACPI_HANDLE handle,
    _In_  const char* name,
    _Out_ UINT64*     value)
{
    ACPI_OBJECT object;
    ACPI_BUFFER buffer = { sizeof(object), &object };
    ACPI_STATUS status;

    status = AcpiEvaluateObject(handle, (char*)name, NULL, &buffer);
    if (ACPI_FAILURE(status)) {
        return status;
    }

    if (object.Type != ACPI_TYPE_INTEGER) {
        return AE_TYPE;
    }

    *value = object.Integer.Value;
    return AE_OK;
}

static void
__FreeWindows(
    _In_ struct __PciWindow* window)
{
    struct __PciWindow* next;

    while (window != NULL) {
        next = window->Next;
        free(window);
        window = next;
    }
}

static void
__FreeRoot(
    _In_ struct __PciRoot* root)
{
    __FreeWindows(root->Windows);
    __FreeWindows(root->LeftOut);
    free(root);
}

static uint32_t
__CountWindows(
    _In_ const struct __PciWindow* window)
{
    uint32_t count = 0;

    while (window != NULL) {
        count++;
        window = window->Next;
    }
    return count;
}

static void
__AppendWindow(
    _In_ struct __PciWindow** list,
    _In_ struct __PciWindow*  window)
{
    while (*list != NULL) {
        list = &(*list)->Next;
    }
    window->Next = NULL;
    *list = window;
}

static ACPI_STATUS
__AddWindow(
    _In_ struct __PciRoot*              root,
    _In_ struct __PciWindow**           list,
    _In_ const struct PciAddressWindow* value)
{
    struct __PciWindow* window;

    window = malloc(sizeof(struct __PciWindow));
    if (!window) {
        ERROR("ACPI PCI: root %s: no memory for a window", root->Path);
        return AE_NO_MEMORY;
    }

    window->Value = *value;
    __AppendWindow(list, window);
    return AE_OK;
}

static const char*
__SpaceName(
    _In_ uint32_t space)
{
    return space == PciAddressIo ? "I/O" : "memory";
}

// Returns the number of bytes from minimum to maximum. The whole 64-bit range
// has 2^64 bytes, which does not fit, so it counts one byte less.
static uint64_t
__RangeLength(
    _In_ uint64_t minimum,
    _In_ uint64_t maximum)
{
    uint64_t length = maximum - minimum;

    return length == UINT64_MAX ? length : length + 1;
}

// Turns a window into a left out range. The CPU address stays, as the new BAR
// addresses of the other roots must keep out of it. Two kinds of fault leave no
// CPU range to keep: one that passes the end of the address space, and sparse
// I/O, whose registers are spread over a larger range. The CPU address is set to
// the bus address then, as a window must be valid on both sides.
static void
__MarkLeftOut(
    _InOut_ struct PciAddressWindow* window,
    _In_    int                      isSparse)
{
    window->Attributes = PCI_WINDOW_LEFT_OUT;
    if (isSparse || !__PciWindowValid(window)) {
        window->PhysicalBase = window->BusBase;
    }
}

static void
__LogLeftOut(
    _In_ const struct __PciRoot*        root,
    _In_ const struct PciAddressWindow* window,
    _In_ const char*                    reason)
{
    WARNING("ACPI PCI: root %s: %s window 0x%llx-0x%llx is left out: %s",
            root->Path, __SpaceName(window->Space), (unsigned long long)window->BusBase,
            (unsigned long long)(window->BusBase + window->Length - 1), reason);
}

// Records a range whose addresses can't be read. The entry covers every
// address, so that code which misses PCI_WINDOW_RANGE_UNKNOWN keeps out of too
// much and never of too little.
static ACPI_STATUS
__LeaveOutUnknownRange(
    _In_ struct __PciRoot* root,
    _In_ uint32_t          space,
    _In_ const char*       reason)
{
    struct PciAddressWindow value = {
        .Space = space,
        .Attributes = PCI_WINDOW_LEFT_OUT | PCI_WINDOW_RANGE_UNKNOWN,
        .Length = UINT64_MAX
    };

    WARNING("ACPI PCI: root %s: a window of unknown range is left out: %s", root->Path, reason);
    return __AddWindow(root, &root->LeftOut, &value);
}

// Reads the bus number descriptor of a root. A fault marks the bus range as
// wrong, and __ScanRoot leaves the root out. Only the first fault is logged.
static void
__ReadBusRange(
    _In_ struct __PciRoot*              root,
    _In_ const ACPI_RESOURCE_ADDRESS64* address)
{
    uint64_t    minimum = address->Address.Minimum;
    uint64_t    maximum = address->Address.Maximum;
    uint64_t    length = address->Address.AddressLength;
    const char* reason = NULL;

    if (root->BusRange == __PciBusRangeWrong) {
        return;
    }

    if (root->BusRange == __PciBusRangeFound) {
        reason = "it is the second one";
    } else if (maximum < minimum || length - 1 != maximum - minimum) {
        reason = "its length does not match";
    } else if (maximum > 255) {
        reason = "it ends above bus 255";
    } else if (address->Address.TranslationOffset) {
        reason = "it has a translation";
    } else if (address->Decode != ACPI_POS_DECODE || !address->MinAddressFixed || !address->MaxAddressFixed ||
               address->ResourceSource.StringLength) {
        reason = "it is not a fixed range of this root";
    }

    if (reason != NULL) {
        ERROR("ACPI PCI: root %s is left out: bus range 0x%llx-0x%llx length 0x%llx is wrong, %s",
              root->Path, (unsigned long long)minimum, (unsigned long long)maximum,
              (unsigned long long)length, reason);
        root->BusRange = __PciBusRangeWrong;
        return;
    }

    root->Value.BusStart = (uint8_t)minimum;
    root->Value.BusEnd = (uint8_t)maximum;
    root->BusRange = __PciBusRangeFound;
}

// Reads one I/O or memory descriptor. It becomes a window, or a left out range
// when deviced can't use it.
static ACPI_STATUS
__ReadWindow(
    _In_ struct __PciRoot*              root,
    _In_ const ACPI_RESOURCE_ADDRESS64* address)
{
    struct PciAddressWindow value = { 0 };
    uint64_t                minimum = address->Address.Minimum;
    uint64_t                maximum = address->Address.Maximum;
    uint64_t                length = address->Address.AddressLength;
    int                     isSparse = address->ResourceType == ACPI_IO_RANGE &&
        address->Info.Io.TranslationType == ACPI_SPARSE_TRANSLATION;
    const char*             reason = NULL;

    if (address->ResourceType == ACPI_IO_RANGE) {
        value.Space = PciAddressIo;
    } else {
        value.Space = maximum > UINT32_MAX ? PciAddressMemory64 : PciAddressMemory32;
        if (address->Info.Mem.Caching == ACPI_PREFETCHABLE_MEMORY) {
            value.Attributes = PCI_WINDOW_PREFETCHABLE;
        }
    }

    if (maximum < minimum) {
        return __LeaveOutUnknownRange(root, value.Space, "its maximum is below its minimum");
    }

    value.BusBase = minimum;
    value.PhysicalBase = minimum + address->Address.TranslationOffset;
    value.Length = __RangeLength(minimum, maximum);

    // Subtractive ranges and ranges that can move need a policy of their own,
    // which deviced does not have. Sparse I/O leaves holes between register
    // addresses, and a window can only describe a range without holes.
    if (address->Decode != ACPI_POS_DECODE) {
        reason = "subtractive decode is not supported";
    } else if (!address->MinAddressFixed || !address->MaxAddressFixed) {
        reason = "its range is not fixed";
    } else if (address->ResourceSource.StringLength) {
        reason = "it belongs to another device";
    } else if (isSparse) {
        reason = "sparse I/O is not supported";
    } else if (address->Address.TranslationOffset > UINT64_MAX - minimum || !__PciWindowValid(&value)) {
        reason = "its CPU addresses pass the end of the address space";
    }

    if (reason != NULL) {
        __MarkLeftOut(&value, isSparse);
        __LogLeftOut(root, &value, reason);
        return __AddWindow(root, &root->LeftOut, &value);
    }

    // Some firmware gives a wrong length with the right minimum and maximum.
    // The BARs that it placed are used, but no new address is given out in a
    // window whose description has a fault.
    if (length != value.Length) {
        value.Attributes |= PCI_WINDOW_KEEP_ONLY;
        WARNING("ACPI PCI: root %s: %s window 0x%llx-0x%llx has the wrong length 0x%llx, "
                "nothing new is placed in it", root->Path, __SpaceName(value.Space),
                (unsigned long long)minimum, (unsigned long long)maximum, (unsigned long long)length);
    }
    return __AddWindow(root, &root->Windows, &value);
}

// Reads one descriptor of _CRS. A fault in it never ends the walk. Only a
// lack of memory does.
static ACPI_STATUS
__RootResource(
    _In_ ACPI_RESOURCE* resource,
    _In_ void*          context)
{
    struct __PciRoot*       root = context;
    ACPI_RESOURCE_ADDRESS64 address;
    ACPI_STATUS             status;

    // Only address descriptors describe ranges that the host bridge forwards
    // to PCI. Other descriptors, and extended descriptors marked as consumers,
    // describe registers of the root bridge itself. Firmware has used the
    // Consumer bit of the older address descriptors inconsistently, so we
    // cannot use it to tell the two apart.
    if (resource->Type == ACPI_RESOURCE_TYPE_EXTENDED_ADDRESS64) {
        if (resource->Data.ExtAddress64.ProducerConsumer == ACPI_CONSUMER) {
            return AE_OK;
        }

        memset(&address, 0, sizeof(ACPI_RESOURCE_ADDRESS64));
        address.ResourceType = resource->Data.ExtAddress64.ResourceType;
        address.Decode = resource->Data.ExtAddress64.Decode;
        address.MinAddressFixed = resource->Data.ExtAddress64.MinAddressFixed;
        address.MaxAddressFixed = resource->Data.ExtAddress64.MaxAddressFixed;
        address.Info = resource->Data.ExtAddress64.Info;
        address.Address = resource->Data.ExtAddress64.Address;
    } else if (resource->Type == ACPI_RESOURCE_TYPE_ADDRESS16 ||
               resource->Type == ACPI_RESOURCE_TYPE_ADDRESS32 ||
               resource->Type == ACPI_RESOURCE_TYPE_ADDRESS64) {

        status = AcpiResourceToAddress64(resource, &address);
        if (ACPI_FAILURE(status)) {
            return __LeaveOutUnknownRange(root, PciAddressMemory64, "its descriptor could not be read");
        }
    } else {
        return AE_OK;
    }

    // A length of 0 means that the firmware does not use the descriptor.
    if (!address.Address.AddressLength) {
        return AE_OK;
    }

    if (address.ResourceType == ACPI_BUS_NUMBER_RANGE) {
        __ReadBusRange(root, &address);
        return AE_OK;
    }
    if (address.ResourceType == ACPI_IO_RANGE || address.ResourceType == ACPI_MEMORY_RANGE) {
        return __ReadWindow(root, &address);
    }
    return __LeaveOutUnknownRange(root, PciAddressMemory64, "its resource type is unknown");
}

static int
__RangesOverlap(
    _In_ uint64_t firstBase,
    _In_ uint64_t firstLength,
    _In_ uint64_t secondBase,
    _In_ uint64_t secondLength)
{
    return firstBase <= secondBase + secondLength - 1 && secondBase <= firstBase + firstLength - 1;
}

// Takes a window out of the list of windows and puts it with the left out
// ranges. link points at the window in the list of windows.
static void
__LeaveOutWindow(
    _In_ struct __PciRoot*    root,
    _In_ struct __PciWindow** link,
    _In_ const char*          reason)
{
    struct __PciWindow* window = *link;

    *link = window->Next;
    __MarkLeftOut(&window->Value, 0);
    __LogLeftOut(root, &window->Value, reason);
    __AppendWindow(&root->LeftOut, window);
}

// Extends the first window so that it covers both. Reads ahead are only safe
// in the result when they were in both.
static void
__JoinWindow(
    _In_    const struct __PciRoot*        root,
    _InOut_ struct PciAddressWindow*       first,
    _In_    const struct PciAddressWindow* second)
{
    uint64_t offset = first->PhysicalBase - first->BusBase;
    uint64_t firstLimit = first->BusBase + first->Length - 1;
    uint64_t secondLimit = second->BusBase + second->Length - 1;
    uint64_t base = first->BusBase < second->BusBase ? first->BusBase : second->BusBase;
    uint64_t limit = firstLimit > secondLimit ? firstLimit : secondLimit;

    WARNING("ACPI PCI: root %s: %s windows 0x%llx-0x%llx and 0x%llx-0x%llx overlap and are joined, "
            "nothing new is placed in them", root->Path, __SpaceName(first->Space),
            (unsigned long long)first->BusBase, (unsigned long long)firstLimit,
            (unsigned long long)second->BusBase, (unsigned long long)secondLimit);

    first->BusBase = base;
    first->PhysicalBase = base + offset;
    first->Length = __RangeLength(base, limit);
    first->Attributes &= second->Attributes & PCI_WINDOW_PREFETCHABLE;
    first->Attributes |= PCI_WINDOW_KEEP_ONLY;
    if (first->Space != PciAddressIo) {
        first->Space = limit > UINT32_MAX ? PciAddressMemory64 : PciAddressMemory32;
    }
}

// Settles the first overlap between two windows of a root, on the bus or on
// the CPU side. With the same translation they are joined. Otherwise nobody
// can tell which one is right: the later one is left out, and the earlier one
// only keeps the BARs in it. Returns zero when no windows overlap.
static int
__SettleOverlap(
    _In_ struct __PciRoot* root)
{
    struct __PciWindow*  first;
    struct __PciWindow** link;
    struct __PciWindow*  second;

    for (first = root->Windows; first != NULL; first = first->Next) {
        for (link = &first->Next; *link != NULL; link = &(*link)->Next) {
            second = *link;
            if ((first->Value.Space == PciAddressIo) != (second->Value.Space == PciAddressIo)) {
                continue;
            }
            if (!__RangesOverlap(first->Value.BusBase, first->Value.Length,
                                 second->Value.BusBase, second->Value.Length) &&
                !__RangesOverlap(first->Value.PhysicalBase, first->Value.Length,
                                 second->Value.PhysicalBase, second->Value.Length)) {
                continue;
            }

            if (first->Value.PhysicalBase - first->Value.BusBase ==
                second->Value.PhysicalBase - second->Value.BusBase) {
                __JoinWindow(root, &first->Value, &second->Value);
                *link = second->Next;
                free(second);
            } else {
                first->Value.Attributes |= PCI_WINDOW_KEEP_ONLY;
                __LeaveOutWindow(root, link, "it overlaps an earlier window with another translation");
            }
            return 1;
        }
    }
    return 0;
}

// Tells whether an earlier root already uses a part of the window. The CPU
// addresses are compared, as roots of different segments may use the same bus
// addresses.
static int
__IsUsedByEarlierRoot(
    _In_ const struct PciAddressWindow* window)
{
    const struct __PciRoot*   root;
    const struct __PciWindow* other;

    for (root = g_pciRoots; root != NULL; root = root->Next) {
        for (other = root->Windows; other != NULL; other = other->Next) {
            if ((window->Space == PciAddressIo) == (other->Value.Space == PciAddressIo) &&
                __RangesOverlap(window->PhysicalBase, window->Length,
                                other->Value.PhysicalBase, other->Value.Length)) {
                return 1;
            }
        }
    }
    return 0;
}

// Leaves out the windows that an earlier root already uses.
static void
__LeaveOutSharedWindows(
    _In_ struct __PciRoot* root)
{
    struct __PciWindow** link = &root->Windows;

    while (*link != NULL) {
        if (__IsUsedByEarlierRoot(&(*link)->Value)) {
            __LeaveOutWindow(root, link, "an earlier root uses the same CPU addresses");
        } else {
            link = &(*link)->Next;
        }
    }
}

// Logs one line for a root that is kept, short enough to read on a photo of
// a screen: the path, the segment, the bus range, the number of usable
// windows and the DMA answer.
static void
__LogRoot(
    _In_ const struct __PciRoot* root)
{
    const char* dma;

    if (root->Value.DmaStatus != OS_EOK) {
        dma = "none";
    } else if (root->Value.Dma.Flags & ACPI_PCI_DMA_TRANSLATED) {
        dma = "translated";
    } else {
        dma = "direct";
    }

    DEBUG("acpi: PCI root %s segment %u buses %02x-%02x, %u windows, DMA %s (%u)",
          root->Path, root->Value.Segment, root->Value.BusStart, root->Value.BusEnd,
          __CountWindows(root->Windows), dma, root->Value.DmaStatus);
}

static struct __PciRoot*
__CreateRoot(
    _In_ ACPI_HANDLE handle)
{
    struct __PciRoot* root;
    ACPI_BUFFER       buffer;
    ACPI_STATUS       status;

    root = malloc(sizeof(struct __PciRoot));
    if (!root) {
        ERROR("ACPI PCI: no memory for a PCI root");
        return NULL;
    }

    memset(root, 0, sizeof(struct __PciRoot));
    root->Handle = handle;
    buffer.Length = sizeof(root->Path);
    buffer.Pointer = &root->Path[0];
    status = AcpiGetName(handle, ACPI_FULL_PATHNAME, &buffer);
    if (ACPI_FAILURE(status)) {
        strcpy(root->Path, "(no name)");
    }
    return root;
}

// Reads _SEG, _CRS and _BBN of a root. A fault that costs the root logs why.
// Returns AE_OK when the root can be used, AE_NO_MEMORY when the scan must
// stop, or another error when only this root is left out.
static ACPI_STATUS
__ReadRoot(
    _In_ struct __PciRoot* root)
{
    ACPI_BUFFER resources = { ACPI_ALLOCATE_BUFFER, NULL };
    ACPI_STATUS status;
    UINT64      value = 0;

    status = __Integer(root->Handle, "_SEG", &value);
    if (ACPI_FAILURE(status) && status != AE_NOT_FOUND) {
        ERROR("ACPI PCI: root %s is left out: _SEG failed: %s", root->Path, AcpiFormatException(status));
        return status;
    }
    if (value > UINT16_MAX) {
        ERROR("ACPI PCI: root %s is left out: segment 0x%llx is too large",
              root->Path, (unsigned long long)value);
        return AE_BAD_DATA;
    }
    root->Value.Segment = (uint16_t)value;

    status = AcpiGetCurrentResources(root->Handle, &resources);
    if (ACPI_FAILURE(status)) {
        ERROR("ACPI PCI: root %s is left out: _CRS failed: %s", root->Path, AcpiFormatException(status));
        return status;
    }

    status = AcpiWalkResourceBuffer(&resources, __RootResource, root);
    AcpiOsFree(resources.Pointer);
    if (ACPI_FAILURE(status)) {
        ERROR("ACPI PCI: root %s is left out: reading _CRS failed: %s",
              root->Path, AcpiFormatException(status));
        return status;
    }
    if (root->BusRange == __PciBusRangeMissing) {
        ERROR("ACPI PCI: root %s is left out: _CRS has no bus range", root->Path);
        return AE_BAD_DATA;
    }
    if (root->BusRange == __PciBusRangeWrong) {
        // __ReadBusRange has logged why.
        return AE_BAD_DATA;
    }

    // The bus range comes from _CRS. If _BBN is present, it must match the
    // first bus of that range, as mixing two descriptions that disagree would
    // make us probe the wrong devices. Without _BBN, the bus start from _CRS
    // is used.
    status = __Integer(root->Handle, "_BBN", &value);
    if (status == AE_NOT_FOUND) {
        return AE_OK;
    }
    if (ACPI_FAILURE(status)) {
        ERROR("ACPI PCI: root %s is left out: _BBN failed: %s", root->Path, AcpiFormatException(status));
        return status;
    }
    if (value != root->Value.BusStart) {
        ERROR("ACPI PCI: root %s is left out: _BBN is 0x%llx but the bus range in _CRS starts at 0x%x",
              root->Path, (unsigned long long)value, root->Value.BusStart);
        return AE_BAD_DATA;
    }
    return AE_OK;
}

// Handles one device of the namespace. A root with a fault is left out and the
// walk goes on. Only a lack of memory ends it.
static ACPI_STATUS
__ScanRoot(
    _In_ ACPI_HANDLE handle,
    _In_ UINT32      level,
    _In_ void*       context,
    _In_ void**      result)
{
    ACPI_DEVICE_INFO*  info;
    struct __PciRoot*  root;
    struct __PciRoot** link;
    ACPI_STATUS        status;
    UINT64             value;

    (void)level;
    (void)context;
    (void)result;

    // Most devices are no PCI root, so a failure here costs that device only.
    status = AcpiGetObjectInfo(handle, &info);
    if (ACPI_FAILURE(status)) {
        WARNING("ACPI PCI: a device is skipped, reading its information failed: %s",
                AcpiFormatException(status));
        return status == AE_NO_MEMORY ? status : AE_OK;
    }

    // ACPICA sets this flag when PNP0A03/PNP0A08 is in either _HID or _CID.
    value = info->Flags & ACPI_PCI_ROOT_BRIDGE;
    AcpiOsFree(info);
    if (!value) {
        return AE_OK;
    }

    root = __CreateRoot(handle);
    if (root == NULL) {
        return AE_NO_MEMORY;
    }

    status = __Integer(handle, "_STA", &value);
    if (status == AE_NOT_FOUND) {
        value = 0x0f;
    } else if (ACPI_FAILURE(status)) {
        ERROR("ACPI PCI: root %s is left out: _STA failed: %s", root->Path, AcpiFormatException(status));
        goto leave_out;
    }

    if ((value & 3) != 3) {
        __FreeRoot(root);
        return AE_OK;
    }

    status = __ReadRoot(root);
    if (ACPI_FAILURE(status)) {
        goto leave_out;
    }

    for (link = &g_pciRoots; *link != NULL; link = &(*link)->Next) {
        if ((*link)->Value.Segment == root->Value.Segment &&
            (*link)->Value.BusStart <= root->Value.BusEnd &&
            root->Value.BusStart <= (*link)->Value.BusEnd) {
            ERROR("ACPI PCI: root %s is left out: its buses %02x-%02x of segment %u overlap those of root %s",
                  root->Path, root->Value.BusStart, root->Value.BusEnd, root->Value.Segment, (*link)->Path);
            status = AE_BAD_DATA;
            goto leave_out;
        }
    }

    // Each call settles one overlap. A joined window can reach a further one.
    while (__SettleOverlap(root)) {
    }
    __LeaveOutSharedWindows(root);
    root->Value.WindowCount = __CountWindows(root->Windows) + __CountWindows(root->LeftOut);

    root->Value.Id = ++g_pciRootCount;
    // A failed DMA lookup is stored in DmaStatus. The root is still kept, so
    // configuration access and interrupts keep working.
    root->Value.DmaStatus = AcpiPciGetRootDma(handle, &root->Value, &root->Value.Dma);
    if (root->Value.DmaStatus != OS_EOK) {
        WARNING("ACPI PCI: root %u segment %u direct DMA unavailable (%u)",
                root->Value.Id, root->Value.Segment, root->Value.DmaStatus);
    }

    __LogRoot(root);
    *link = root;
    return AE_OK;

leave_out:
    __FreeRoot(root);
    return status == AE_NO_MEMORY ? status : AE_OK;
}

void
AcpiPciScan(void)
{
    struct __PciRoot* root;
    ACPI_STATUS       status;

    status = AcpiGetDevices(NULL, __ScanRoot, NULL, NULL);
    if (ACPI_FAILURE(status)) {
        ERROR("ACPI PCI: the PCI root list is rejected: %s", AcpiFormatException(status));
        while (g_pciRoots) {
            root = g_pciRoots;
            g_pciRoots = root->Next;
            __FreeRoot(root);
        }
        g_pciRootCount = 0;
        g_pciRootStatus = status == AE_NO_MEMORY ? OS_EOOM : OS_EINVALPARAMS;
        return;
    }
    g_pciRootStatus = OS_EOK;

    // A failure here is stored with the ranges and does not touch the roots.
    AcpiPciReadMotherboard();
}

// Tells whether _STA lets a device be used as the node of a function: it is
// present and enabled, or it has no _STA. A device whose _STA fails is not used.
// Firmware may list several devices with one _ADR and hide all but one.
static int
__IsUsableNode(
    _In_ ACPI_HANDLE handle)
{
    ACPI_STATUS status;
    UINT64      value;

    status = __Integer(handle, "_STA", &value);
    if (status == AE_NOT_FOUND) {
        return 1;
    }
    return ACPI_SUCCESS(status) && (value & 3) == 3;
}

// Finds the device below parent whose _ADR is address. When isUsable is given, a
// device that it refuses does not count. Returns OS_ENOENT when there is none,
// and OS_EINVALPARAMS when there are two.
static oserr_t
__FindChild(
    _In_     ACPI_HANDLE                  parent,
    _In_     const struct AcpiPciAddress* address,
    _In_Opt_ int                        (*isUsable)(ACPI_HANDLE handle),
    _Out_    ACPI_HANDLE*                 result)
{
    ACPI_HANDLE child = NULL;
    ACPI_HANDLE match = NULL;
    ACPI_STATUS status;
    UINT64      adr;

    for (;;) {
        status = AcpiGetNextObject(ACPI_TYPE_DEVICE, parent, child, &child);
        if (status == AE_NOT_FOUND) {
            break;
        }
        if (ACPI_FAILURE(status)) {
            // A namespace error does not mean the device is missing. Returning
            // OS_ENOENT here would let deviced swizzle past a firmware lookup
            // that failed.
            return OS_EUNKNOWN;
        }
        status = __Integer(child, "_ADR", &adr);
        if (status == AE_NOT_FOUND) {
            continue;
        }

        if (ACPI_FAILURE(status)) {
            return OS_EUNKNOWN;
        }

        if (adr == ((UINT64)address->Device << 16 | address->Function) &&
            (isUsable == NULL || isUsable(child))) {
            if (match) {
                return OS_EINVALPARAMS;
            }
            match = child;
        }
    }

    if (!match) {
        return OS_ENOENT;
    }

    *result = match;
    return OS_EOK;
}

// Finds the ACPI node of a function below the node of its bus, and keeps it in
// g_pciNodes. OS_ENOENT means that the function has none.
static oserr_t
__FindFunctionNode(
    _In_  ACPI_HANDLE                  bus,
    _In_  const struct AcpiPciAddress* address,
    _Out_ struct AcpiPciNode*          result)
{
    struct __PciNode* node;
    struct __PciNode* known;
    ACPI_HANDLE       handle;
    ACPI_BUFFER       buffer;
    ACPI_STATUS       acpiStatus;
    oserr_t           status;

    status = __FindChild(bus, address, __IsUsableNode, &handle);
    if (status != OS_EOK) {
        return status;
    }

    node = malloc(sizeof(struct __PciNode));
    if (node == NULL) {
        ERROR("ACPI PCI: no memory for the node of function %u.%u", address->Device, address->Function);
        return OS_EOOM;
    }

    node->Handle = handle;
    buffer.Length = sizeof(node->Path);
    buffer.Pointer = &node->Path[0];
    acpiStatus = AcpiGetName(handle, ACPI_FULL_PATHNAME, &buffer);
    if (ACPI_FAILURE(acpiStatus)) {
        ERROR("ACPI PCI: the path of the node of function %u.%u can't be read: %s",
              address->Device, address->Function, AcpiFormatException(acpiStatus));
        free(node);
        return OS_EUNKNOWN;
    }

    // The path is compared too, as ACPICA may reuse the handle of a device whose
    // table was unloaded.
    for (known = g_pciNodes; known != NULL; known = known->Next) {
        if (known->Handle == handle && !strcmp(known->Path, node->Path)) {
            free(node);
            node = known;
            break;
        }
    }
    if (known == NULL) {
        node->Next = g_pciNodes;
        g_pciNodes = node;
    }

    result->Handle = node->Handle;
    result->Path = node->Path;
    return OS_EOK;
}

// Finds the window or left out range with this index. The left out ranges come
// after the windows.
static struct __PciWindow*
__WindowAt(
    _In_ const struct __PciRoot* root,
    _In_ uint32_t                index)
{
    struct __PciWindow* window;

    for (window = root->Windows; window != NULL; window = window->Next) {
        if (index-- == 0) {
            return window;
        }
    }
    for (window = root->LeftOut; window != NULL; window = window->Next) {
        if (index-- == 0) {
            return window;
        }
    }
    return NULL;
}

oserr_t
AcpiPciQuery(
    _In_  const struct AcpiPciQuery* query,
    _Out_ union AcpiPciResult*       result)
{
    struct __PciRoot*   root;
    struct __PciWindow* window;
    ACPI_HANDLE         bus;
    uint32_t            index;
    oserr_t             status;

    if (g_pciRootStatus != OS_EOK) {
        return g_pciRootStatus;
    }

    if (query->Type > AcpiPciQueryNode || query->Reserved ||
        query->BridgeCount > ACPI_PCI_MAX_BRIDGES) {
        return OS_EINVALPARAMS;
    }

    // The motherboard ranges belong to no root.
    if (query->Type == AcpiPciQueryMotherboard) {
        if (query->RootId != 0) {
            return OS_EINVALPARAMS;
        }
        return AcpiPciMotherboardRange(query->Index, &result->Window);
    }

    index = 0;
    for (root = g_pciRoots; root != NULL; root = root->Next, index++) {
        if (query->Type == AcpiPciQueryRoot ? index == query->Index : root->Value.Id == query->RootId) {
            break;
        }
    }

    if (!root) {
        return OS_ENOENT;
    }

    if (query->Type == AcpiPciQueryRoot) {
        result->Root = root->Value;
        return OS_EOK;
    }

    if (query->Type == AcpiPciQueryWindow) {
        window = __WindowAt(root, query->Index);
        if (!window) {
            return OS_ENOENT;
        }

        result->Window = window->Value;
        return OS_EOK;
    }

    if (query->Address.Device > 31 || query->Address.Function > 7) {
        return OS_EINVALPARAMS;
    }
    if (query->Type == AcpiPciQueryNode ? query->Pin != 0 : query->Pin < 1 || query->Pin > 4) {
        return OS_EINVALPARAMS;
    }

    bus = root->Handle;
    for (index = 0; index < query->BridgeCount; index++) {
        if (query->Bridges[index].Device > 31 || query->Bridges[index].Function > 7) {
            return OS_EINVALPARAMS;
        }

        status = __FindChild(bus, &query->Bridges[index], NULL, &bus);
        if (status != OS_EOK) {
            return status;
        }
    }
    if (query->Type == AcpiPciQueryNode) {
        return __FindFunctionNode(bus, &query->Address, &result->Node);
    }
    return AcpiPciRoute(bus, query, &result->Interrupt);
}

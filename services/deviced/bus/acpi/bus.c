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
 * The ACPI device bus, stages B1 to B3 of docs/acpi-device-bus-design.md:
 * the publication of the namespace devices, their resources, and the binding
 * of drivers to them.
 *
 * The walk itself runs on the AML thread (firmware/acpi/devices.c) and hands
 * back a list, with the resources of _CRS kept for each published device.
 * This file never calls ACPICA. It publishes from the list and logs it.
 * Each published device gets the bus operations of device.c, which answer
 * its resource and interrupt requests from the kept resources.
 *
 * The log is made for a photo of a laptop screen of about 110 lines of 180
 * characters, which can't be scrolled back. The lines that matter most come
 * last:
 *   1. One line per device at trace level ("acpi: dev ..."). The screen does
 *      not show trace lines, the serial port does.
 *   2. The devices with a _HID in walk order, several per line, each as
 *      PATH:ID:STATE with \_SB_. left out of the path.
 *   3. The devices that _STA hides, one line per _STA value, and the devices
 *      whose identity can't be described.
 *   4. One warning per _STA that failed (D13).
 *   5. The kernel-managed devices (D26).
 *   6. One summary line with the counts.
 *   7. One warning per device whose _CRS failed or was refused.
 *   8. One summary line of the resources.
 * Each device whose _CRS was read also gets a trace line with its resources
 * ("acpi: res ...", see __LogResourceLines).
 *
 * After publication the bus works out the DMA route of each published
 * device (dma.c), logs one trace line per device ("acpi: dma ...") and one
 * summary line, and then enables binding.
 *
 * A device whose connections name an I2C controller, or a GpioInt pin whose
 * route is not known yet, waits for its controllers (stage N3 of
 * docs/acpi-input-design.md, I6). It is published without binding. The
 * screen gets one line with the number of waiting devices and their names,
 * and the serial port one line per device with the controllers it waits
 * for. connections.c binds it once they are there.
 */

#include <bus/acpi/bus.h>
#include <bus/acpi/device.h>
#include <core/publication.h>
#include <ddk/firmware.h>
#include <ddk/utils.h>
#include <firmware/acpi/devices.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The length of a log line that lists several devices, "acpi: " included.
// With the time and level that syslogd puts in front (about 25 characters),
// a line fits a screen line of 180 characters.
#define __PACKED_LINE_LENGTH 150
#define __LOG_PREFIX_LENGTH  6

// The prefix that is left out of paths in the packed lines.
#define __SYSTEM_BUS_PREFIX     "\\_SB_."
#define __SYSTEM_BUS_PREFIX_LEN 6

// Where the bus is in its startup step. BindingPending: every device is
// published, but the registration of their DMA routes or the binding of
// drivers failed in a way that may pass on the next startup attempt.
// Published: every device is published and binding is enabled for every
// device that may get a driver.
enum __AcpiBusState {
    __AcpiBusNotStarted,
    __AcpiBusBindingPending,
    __AcpiBusPublished,
    __AcpiBusAbsent,
    __AcpiBusFailed
};

/**
 * The bus. Nodes is the list of the walk, with the resources of each
 * device. DeviceIds holds one entry per node: its device ID, or UUID_INVALID
 * when it is not published. Devices holds one entry per node, the context
 * of the bus operations of a published device. The publication group and
 * the device manager keep pointers into both arrays, so they live as long
 * as deviced.
 */
static struct {
    enum __AcpiBusState       State;
    oserr_t                   Failure;
    struct AcpiNodeList       Nodes;
    uuid_t*                   DeviceIds;
    struct AcpiBusDevice*     Devices;
    uuid_t                    RootId;
    struct DmPublicationGroup Publication;
} g_acpiBus = { .State = __AcpiBusNotStarted, .RootId = UUID_INVALID };

/**
 * One log line that collects entries until it is full.
 */
struct __PackedLine {
    const char* Prefix;
    char        Text[__PACKED_LINE_LENGTH + 1];
    size_t      Used;
};

// The index of the nearest device above a node that was published, or
// ACPI_NODE_NONE when there is none. A parent whose publication failed is
// passed by, so its children are still published.
static uint32_t
__PublishedAncestor(
    _In_ uint32_t index)
{
    uint32_t parent = g_acpiBus.Nodes.Nodes[index].Parent;

    while (parent != ACPI_NODE_NONE) {
        if (g_acpiBus.DeviceIds[parent] != UUID_INVALID) {
            return parent;
        }
        parent = g_acpiBus.Nodes.Nodes[parent].Parent;
    }
    return ACPI_NODE_NONE;
}

/******************************************************************************
 * The log.
 *****************************************************************************/

// The path with \_SB_. left out, as nearly every device is below it.
static const char*
__ShortPath(
    _In_ const char* path)
{
    if (!strncmp(path, __SYSTEM_BUS_PREFIX, __SYSTEM_BUS_PREFIX_LEN)) {
        return path + __SYSTEM_BUS_PREFIX_LEN;
    }
    return path;
}

// The _HID of a node, or "-" without one.
static const char*
__FirstId(
    _In_ const struct AcpiNode* node)
{
    return node->Description.IdLength != 0 ? node->Description.Ids : "-";
}

// The letter of a role in the log.
static char
__RoleLetter(
    _In_ enum AcpiNodeRole role)
{
    switch (role) {
        case AcpiNodePublished:     return 'P';
        case AcpiNodeKernelManaged: return 'K';
        case AcpiNodeSkipped:       return 'S';
        case AcpiNodeCompanion:     return 'C';
        case AcpiNodeNoIdentity:    return 'N';
        case AcpiNodeHidden:        return 'H';
        case AcpiNodeAbsent:        return 'A';
        case AcpiNodeBelowAbsent:   return 'B';
        case AcpiNodeStatusFailed:  return 'F';
        case AcpiNodeRefused:       return 'R';
    }
    return '?';
}

static void
__PackedFlush(
    _InOut_ struct __PackedLine* line)
{
    if (line->Used == 0) {
        return;
    }
    DEBUG("acpi: %s%s", line->Prefix, line->Text);
    line->Used = 0;
    line->Text[0] = '\0';
}

// Adds one entry. A full line is logged first. An entry longer than a line
// gets a line of its own and is cut there, so no line is longer than
// __PACKED_LINE_LENGTH.
static void
__PackedAdd(
    _InOut_ struct __PackedLine* line,
    _In_    const char*          entry)
{
    size_t length = strlen(entry);
    size_t space = __PACKED_LINE_LENGTH - __LOG_PREFIX_LENGTH - strlen(line->Prefix);

    if (line->Used != 0 && line->Used + 1 + length > space) {
        __PackedFlush(line);
    }
    snprintf(&line->Text[line->Used], space + 1 - line->Used, "%s%s", line->Used != 0 ? " " : "", entry);
    line->Used = strlen(line->Text);
}

// The _HID and every _CID of a node, separated by commas.
static void
__JoinIds(
    _In_  const AcpiDevice_t* description,
    _Out_ char*               text,
    _In_  size_t              size)
{
    size_t used = 0;

    text[0] = '\0';
    if (description->IdLength == 0) {
        snprintf(text, size, "-");
        return;
    }
    for (uint32_t offset = 0; offset < description->IdLength && used < size; ) {
        const char* id = &description->Ids[offset];
        int         written = snprintf(&text[used], size - used, "%s%s", offset != 0 ? "," : "", id);

        if (written < 0 || (size_t)written >= size - used) {
            break;
        }
        used += (size_t)written;
        offset += (uint32_t)strlen(id) + 1;
    }
}

// The path of a node for the trace line, or "-" when it has none.
static const char*
__TracePath(
    _In_ uint32_t index)
{
    if (index == ACPI_NODE_NONE || g_acpiBus.Nodes.Nodes[index].Description.Path[0] == '\0') {
        return "-";
    }
    return g_acpiBus.Nodes.Nodes[index].Description.Path;
}

// Logs one line per device at trace level, for the serial log. The parent of
// a published device is the device it is published under ("-" for the bus
// root), of a companion its owner, and of any other device the device above
// it in the namespace.
static void
__LogTraceLines(void)
{
    char     ids[ACPI_DEVICE_MAX_IDS];
    uint32_t parent;

    for (uint32_t i = 0; i < g_acpiBus.Nodes.Count; i++) {
        const struct AcpiNode* node = &g_acpiBus.Nodes.Nodes[i];

        if (g_acpiBus.DeviceIds[i] != UUID_INVALID) {
            parent = __PublishedAncestor(i);
        } else if (node->Role == AcpiNodeCompanion) {
            parent = node->Owner;
        } else {
            parent = node->Parent;
        }

        __JoinIds(&node->Description, ids, sizeof(ids));
        NOTICE("acpi: dev %c %s ids=%s uid=%s sta=%02x dep=%u parent=%s%s%s%s",
               __RoleLetter(node->Role), __TracePath(i), ids,
               node->Description.Uid[0] != '\0' ? node->Description.Uid : "-",
               node->Description.Status, node->Dependencies,
               __TracePath(parent),
               node->Reason != NULL ? " (" : "", node->Reason != NULL ? node->Reason : "",
               node->Reason != NULL ? ")" : "");
    }
}

// Logs the devices that have a _HID, in walk order, several per line.
static void
__LogDeviceList(void)
{
    struct __PackedLine line = { .Prefix = "" };
    char                entry[ACPI_DEVICE_MAX_PATH + ACPI_DEVICE_MAX_ID + 4];

    DEBUG("acpi: devices as PATH:_HID:STATE, P published K kernel S skipped H hidden A absent F _STA failed R refused");
    for (uint32_t i = 0; i < g_acpiBus.Nodes.Count; i++) {
        const struct AcpiNode* node = &g_acpiBus.Nodes.Nodes[i];

        if (node->Description.IdLength == 0 || node->Description.Path[0] == '\0') {
            continue;
        }
        snprintf(entry, sizeof(entry), "%s:%s:%c", __ShortPath(node->Description.Path), __FirstId(node),
                 __RoleLetter(node->Role));
        __PackedAdd(&line, entry);
    }
    __PackedFlush(&line);
}

// Tells whether _STA hides a node.
static int
__IsHidden(
    _In_ const struct AcpiNode* node)
{
    return node->Role == AcpiNodeHidden || node->Role == AcpiNodeAbsent;
}

// Tells whether a hidden node is the first one with its _STA value.
static int
__IsFirstOfStatus(
    _In_ uint32_t index)
{
    uint32_t status = g_acpiBus.Nodes.Nodes[index].Description.Status;

    for (uint32_t i = 0; i < index; i++) {
        if (__IsHidden(&g_acpiBus.Nodes.Nodes[i]) && g_acpiBus.Nodes.Nodes[i].Description.Status == status) {
            return 0;
        }
    }
    return 1;
}

// Logs the devices that _STA hides, in one group per _STA value, and then
// the devices that can't be described. The IDs of hidden devices are in the
// device list already, so only their paths are listed here.
static void
__LogNotPublished(void)
{
    char                prefix[32];
    struct __PackedLine line;
    char                entry[ACPI_DEVICE_MAX_PATH + 32];

    for (uint32_t i = 0; i < g_acpiBus.Nodes.Count; i++) {
        uint32_t status = g_acpiBus.Nodes.Nodes[i].Description.Status;

        if (!__IsHidden(&g_acpiBus.Nodes.Nodes[i]) || !__IsFirstOfStatus(i)) {
            continue;
        }

        snprintf(prefix, sizeof(prefix), "not published, _STA %02x: ", status);
        line = (struct __PackedLine) { .Prefix = prefix };
        for (uint32_t j = i; j < g_acpiBus.Nodes.Count; j++) {
            if (__IsHidden(&g_acpiBus.Nodes.Nodes[j]) && g_acpiBus.Nodes.Nodes[j].Description.Status == status) {
                __PackedAdd(&line, __ShortPath(__TracePath(j)));
            }
        }
        __PackedFlush(&line);
    }

    // A path that is too long is named by its parent.
    line = (struct __PackedLine) { .Prefix = "refused: " };
    for (uint32_t i = 0; i < g_acpiBus.Nodes.Count; i++) {
        const struct AcpiNode* node = &g_acpiBus.Nodes.Nodes[i];

        if (node->Role != AcpiNodeRefused) {
            continue;
        }
        if (node->Description.Path[0] != '\0') {
            snprintf(entry, sizeof(entry), "%s(%s)", __ShortPath(node->Description.Path), node->Reason);
        } else {
            snprintf(entry, sizeof(entry), "below %s(%s)", __ShortPath(__TracePath(node->Parent)), node->Reason);
        }
        __PackedAdd(&line, entry);
    }
    __PackedFlush(&line);
}

// Logs one warning for each _STA that failed (D13).
static void
__LogStatusFailures(void)
{
    for (uint32_t i = 0; i < g_acpiBus.Nodes.Count; i++) {
        const struct AcpiNode* node = &g_acpiBus.Nodes.Nodes[i];

        if (node->Role == AcpiNodeStatusFailed) {
            WARNING("acpi: _STA of %s failed (%s), not published, its children are walked",
                    __TracePath(i), node->Failure);
        }
    }
}

// Logs the kernel-managed devices and why the kernel has them.
static void
__LogKernelManaged(void)
{
    struct __PackedLine line = { .Prefix = "kernel managed: " };
    char                entry[ACPI_DEVICE_MAX_PATH + ACPI_DEVICE_MAX_ID + 32];

    for (uint32_t i = 0; i < g_acpiBus.Nodes.Count; i++) {
        const struct AcpiNode* node = &g_acpiBus.Nodes.Nodes[i];

        if (node->Role == AcpiNodeKernelManaged) {
            snprintf(entry, sizeof(entry), "%s:%s %s", __ShortPath(node->Description.Path), __FirstId(node),
                     node->Reason);
            __PackedAdd(&line, entry);
        }
    }
    __PackedFlush(&line);
}

// Logs the summary line, which is the last line of the bus.
static void
__LogSummary(void)
{
    // One counter per role. AcpiNodeRefused is the last role.
    uint32_t counts[AcpiNodeRefused + 1] = { 0 };
    uint32_t dependencies = 0;

    for (uint32_t i = 0; i < g_acpiBus.Nodes.Count; i++) {
        counts[g_acpiBus.Nodes.Nodes[i].Role]++;
        if (g_acpiBus.Nodes.Nodes[i].Dependencies != 0) {
            dependencies++;
        }
    }

    DEBUG("acpi: bus: %u devices, published %u, kernel %u, companions %u, skipped %u, no ID %u, "
          "_STA hidden %u below %u failed %u, refused %u, with _DEP %u",
          g_acpiBus.Nodes.Count, counts[AcpiNodePublished], counts[AcpiNodeKernelManaged],
          counts[AcpiNodeCompanion], counts[AcpiNodeSkipped], counts[AcpiNodeNoIdentity],
          counts[AcpiNodeHidden] + counts[AcpiNodeAbsent], counts[AcpiNodeBelowAbsent],
          counts[AcpiNodeStatusFailed], counts[AcpiNodeRefused], dependencies);
}

// The length of a resource trace line. It goes to the serial port only, so
// it may be longer than a screen line. A longer line is cut and ends in "...".
#define __RESOURCE_LINE_LENGTH 400

// The extended SPI range of a GICv3.1 (GIC IDs 4096 to 5119). On AArch64 a
// GSIV is the GIC ID, so the summary counts the lines in this range: they
// need a GIC and a kernel that know extended SPIs.
#define __EXTENDED_SPI_FIRST 4096U
#define __EXTENDED_SPI_COUNT 1024U

/**
 * One resource trace line while it is written.
 */
struct __ResourceLine {
    char   Text[__RESOURCE_LINE_LENGTH + 1];
    size_t Used;
};

// Appends to a resource trace line. Once it is full, the end is "...".
static void
__ResourceAppend(
    _InOut_ struct __ResourceLine* line,
    _In_    const char*            format,
    ...)
{
    size_t  space = sizeof(line->Text) - line->Used;
    va_list arguments;
    int     written;

    if (space <= 1) {
        return;
    }

    va_start(arguments, format);
    written = vsnprintf(&line->Text[line->Used], space, format, arguments);
    va_end(arguments);
    if (written < 0 || (size_t)written >= space) {
        memcpy(&line->Text[sizeof(line->Text) - 4], "...", 4);
        line->Used = sizeof(line->Text) - 1;
        return;
    }
    line->Used += (size_t)written;
}

// Appends the kept ranges of one kind as "base+length,base+length", or "-".
static void
__ResourceAppendRanges(
    _InOut_ struct __ResourceLine*      line,
    _In_    const struct AcpiResources* resources,
    _In_    enum AcpiRangeKind          kind)
{
    int listed = 0;

    for (uint32_t i = 0; i < resources->RangeCount; i++) {
        if (resources->Ranges[i].Kind != kind) {
            continue;
        }
        __ResourceAppend(line, "%s0x%llx+0x%llx", listed ? "," : "",
                         (unsigned long long)resources->Ranges[i].Base,
                         (unsigned long long)resources->Ranges[i].Length);
        listed = 1;
    }
    if (!listed) {
        __ResourceAppend(line, "-");
    }
}

// Appends the interrupt lines as GSIV, then L for level or E for edge
// triggered, "-" when active low, s when shared and w when it can wake the
// system: "164L,165Es".
static void
__ResourceAppendInterrupts(
    _InOut_ struct __ResourceLine*      line,
    _In_    const struct AcpiResources* resources)
{
    const struct AcpiInterrupt* interrupt;

    if (resources->InterruptCount == 0) {
        __ResourceAppend(line, "-");
        return;
    }
    for (uint32_t i = 0; i < resources->InterruptCount; i++) {
        interrupt = &resources->Interrupts[i];
        __ResourceAppend(line, "%s%u%c%s%s%s", i != 0 ? "," : "", interrupt->Gsiv,
                         (interrupt->AcpiConform & INTERRUPT_ACPICONFORM_TRIGGERMODE) ? 'L' : 'E',
                         (interrupt->AcpiConform & INTERRUPT_ACPICONFORM_POLARITY) ? "-" : "",
                         (interrupt->AcpiConform & INTERRUPT_ACPICONFORM_SHAREABLE) ? "s" : "",
                         interrupt->WakeCapable ? "w" : "");
    }
}

// The name of a connection kind in the trace lines.
static const char*
__ConnectionName(
    _In_ enum AcpiConnectionKind kind)
{
    switch (kind) {
        case AcpiConnectionGpioInterrupt: return "gpio-int";
        case AcpiConnectionGpioIo:        return "gpio-io";
        case AcpiConnectionI2c:           return "i2c";
        case AcpiConnectionSpi:           return "spi";
        case AcpiConnectionUart:          return "uart";
    }
    return "?";
}

// Logs one trace line per connection of a device. GPIO connections show the
// first pin and the number of pins, serial buses the address and the speed:
//   acpi: conn \_SB_.USB3 gpio-io \_SB_.GIO0 pins=12+1
//   acpi: conn \_SB_.TPAD i2c \_SB_.I2C1 address=0x15 speed=400000
static void
__LogConnectionLines(
    _In_ uint32_t index)
{
    const struct AcpiResources* resources = &g_acpiBus.Nodes.Nodes[index].Resources;

    for (uint32_t i = 0; i < resources->ConnectionCount; i++) {
        const struct AcpiConnection* connection = &resources->Connections[i];
        const char*                  controller = connection->Controller[0] != '\0' ? connection->Controller : "-";

        if (connection->Kind == AcpiConnectionGpioInterrupt || connection->Kind == AcpiConnectionGpioIo) {
            NOTICE("acpi: conn %s %s %s pins=%u+%u", __TracePath(index), __ConnectionName(connection->Kind),
                   controller, connection->FirstPin, connection->PinCount);
        } else {
            NOTICE("acpi: conn %s %s %s address=0x%x speed=%u", __TracePath(index),
                   __ConnectionName(connection->Kind), controller, connection->Address, connection->Speed);
        }
    }
}

// Logs one trace line per device whose _CRS was read, for the serial log,
// followed by the lines of its connections:
//   acpi: res \_SB_.USB3 mem=0xa400000+0xfffff io=- irq=164L,165L conn=2 unsupported=0
// A device without _CRS shows "crs=none", one whose _CRS failed or was
// refused "crs=failed" or "crs=refused" with the ACPICA status.
static void
__LogResourceLines(void)
{
    struct __ResourceLine line;

    for (uint32_t i = 0; i < g_acpiBus.Nodes.Count; i++) {
        const struct AcpiNode*      node = &g_acpiBus.Nodes.Nodes[i];
        const struct AcpiResources* resources = &node->Resources;

        line.Used = 0;
        line.Text[0] = '\0';
        switch (resources->State) {
            case AcpiResourcesNotRead:
                continue;
            case AcpiResourcesNoMethod:
                __ResourceAppend(&line, "crs=none");
                break;
            case AcpiResourcesFailed:
                __ResourceAppend(&line, "crs=failed(%s)", resources->Failure);
                break;
            case AcpiResourcesRefused:
                __ResourceAppend(&line, "crs=refused(%s)", resources->Failure);
                break;
            case AcpiResourcesDecoded:
                __ResourceAppend(&line, "mem=");
                __ResourceAppendRanges(&line, resources, AcpiRangeMemory);
                __ResourceAppend(&line, " io=");
                __ResourceAppendRanges(&line, resources, AcpiRangePort);
                __ResourceAppend(&line, " irq=");
                __ResourceAppendInterrupts(&line, resources);
                __ResourceAppend(&line, " conn=%u unsupported=%u", resources->ConnectionCount,
                                 resources->Unsupported);
                break;
        }
        NOTICE("acpi: res %s %s", __TracePath(i), line.Text);
        __LogConnectionLines(i);
    }
}

// Logs one warning for each device whose _CRS failed or was refused. The
// device is published, but without resources.
static void
__LogResourceFailures(void)
{
    for (uint32_t i = 0; i < g_acpiBus.Nodes.Count; i++) {
        const struct AcpiResources* resources = &g_acpiBus.Nodes.Nodes[i].Resources;

        if (resources->State == AcpiResourcesFailed) {
            WARNING("acpi: _CRS of %s failed (%s), it has no resources", __TracePath(i), resources->Failure);
        } else if (resources->State == AcpiResourcesRefused) {
            WARNING("acpi: _CRS of %s is no valid resource template (%s), it has no resources",
                    __TracePath(i), resources->Failure);
        }
    }
}

// Logs one warning for the devices whose HID over I2C _DSM can't be used,
// and one for those whose CLKD can't be used, each with the count and the
// first device. The walk gave each device a trace line with the reason, so
// a firmware that has the same fault on many devices costs the screen one
// line, not one per device.
static void
__LogValueFailures(void)
{
    const char* firstHid = NULL;
    const char* firstClock = NULL;
    uint32_t    hid = 0;
    uint32_t    clock = 0;

    for (uint32_t i = 0; i < g_acpiBus.Nodes.Count; i++) {
        const struct AcpiNode* node = &g_acpiBus.Nodes.Nodes[i];

        if (node->HidDescriptorState == AcpiValueMissing || node->HidDescriptorState == AcpiValueFailed) {
            firstHid = hid == 0 ? node->Description.Path : firstHid;
            hid++;
        }
        if (node->I2cClockState == AcpiValueMissing || node->I2cClockState == AcpiValueFailed) {
            firstClock = clock == 0 ? node->Description.Path : firstClock;
            clock++;
        }
    }

    if (hid != 0) {
        WARNING("acpi: the HID _DSM of %u %s can't be used, the first is %s, see the serial port", hid,
                hid == 1 ? "device" : "devices", firstHid);
    }
    if (clock != 0) {
        WARNING("acpi: CLKD of %u %s can't be used, the first is %s, see the serial port", clock,
                clock == 1 ? "device" : "devices", firstClock);
    }
}

// Logs the summary line of the resources, the last line of the bus.
static void
__LogResourceSummary(void)
{
    uint32_t devices = 0;
    uint32_t memory = 0;
    uint32_t ports = 0;
    uint32_t interrupts = 0;
    uint32_t extended = 0;
    uint32_t connections = 0;
    uint32_t unsupported = 0;
    uint32_t failed = 0;
    uint32_t missing = 0;

    for (uint32_t i = 0; i < g_acpiBus.Nodes.Count; i++) {
        const struct AcpiResources* resources = &g_acpiBus.Nodes.Nodes[i].Resources;

        switch (resources->State) {
            case AcpiResourcesNotRead:
                continue;
            case AcpiResourcesNoMethod:
                missing++;
                break;
            case AcpiResourcesFailed:
            case AcpiResourcesRefused:
                failed++;
                break;
            case AcpiResourcesDecoded:
                break;
        }

        devices++;
        for (uint32_t j = 0; j < resources->RangeCount; j++) {
            if (resources->Ranges[j].Kind == AcpiRangeMemory) {
                memory++;
            } else {
                ports++;
            }
        }
        for (uint32_t j = 0; j < resources->InterruptCount; j++) {
            if (resources->Interrupts[j].Gsiv - __EXTENDED_SPI_FIRST < __EXTENDED_SPI_COUNT) {
                extended++;
            }
        }
        interrupts += resources->InterruptCount;
        connections += resources->ConnectionCount;
        unsupported += resources->Unsupported;
    }

    DEBUG("acpi: resources: %u devices, memory %u, ports %u, interrupts %u (extended SPI %u), "
          "connections %u, unsupported %u, _CRS failed %u, without _CRS %u",
          devices, memory, ports, interrupts, extended, connections, unsupported, failed, missing);
}

/******************************************************************************
 * Publication.
 *****************************************************************************/

static oserr_t
__PublishRoot(void)
{
    DmDeviceRegistration_t registration = { .Kind = DmDeviceDescriptionGeneric };
    Device_t               root = { .Length = sizeof(Device_t), .ParentId = UUID_INVALID };
    oserr_t                status;

    registration.Description = &root;
    status = DmPublicationAddCopy(&g_acpiBus.Publication, &registration, "ACPI namespace", 0,
                                  &g_acpiBus.RootId);
    if (status != OS_EOK) {
        ERROR("acpi: the root device of the bus could not be published (%u)", status);
        return status;
    }
    return OS_EOK;
}

// The device ID a node is published under: the nearest device above it that
// was published, or the bus root.
static uuid_t
__PublishedParent(
    _In_ uint32_t index)
{
    uint32_t parent = __PublishedAncestor(index);

    if (parent == ACPI_NODE_NONE) {
        return g_acpiBus.RootId;
    }
    return g_acpiBus.DeviceIds[parent];
}

// Publishes one node with the bus operations that answer its requests. A
// published node may get a driver once the group enables binding. A
// kernel-managed node never does (D26). A failure is logged, and the node's
// children are published under its parent instead.
static void
__PublishNode(
    _In_ uint32_t index)
{
    const struct AcpiNode* node = &g_acpiBus.Nodes.Nodes[index];
    DmDeviceRegistration_t registration = { .Kind = DmDeviceDescriptionAcpi };
    AcpiDevice_t           description = node->Description;
    oserr_t                status;

    description.Base.ParentId = __PublishedParent(index);
    if (node->Role == AcpiNodeKernelManaged) {
        description.Flags |= ACPI_DEVICE_KERNEL_MANAGED;
    }

    status = AcpiBusDeviceInitialize(&g_acpiBus.Devices[index], node, &g_acpiBus.DeviceIds[index]);
    if (status != OS_EOK) {
        ERROR("acpi: %s could not be published, its requests can't be served (%u)", description.Path, status);
        return;
    }

    registration.Description = &description.Base;
    registration.Bus.Operations = &g_acpiDeviceOperations;
    registration.Bus.Context = &g_acpiBus.Devices[index];
    status = DmPublicationAddCopy(&g_acpiBus.Publication, &registration, description.Path, 0,
                                  &g_acpiBus.DeviceIds[index]);
    if (status != OS_EOK) {
        ERROR("acpi: %s could not be published (%u)", description.Path, status);
        return;
    }
}

// Marks a published node for binding, unless it waits for its controllers,
// in which case connections.c binds it later. A kernel-managed node is never
// marked. Runs once every node is published, as a GpioInt pin that another
// device names too changes whether a device waits.
static void
__AllowNode(
    _In_ uint32_t index)
{
    oserr_t status;

    if (g_acpiBus.Nodes.Nodes[index].Role != AcpiNodePublished || g_acpiBus.DeviceIds[index] == UUID_INVALID) {
        return;
    }

    if (AcpiConnectionsMustWait(&g_acpiBus.Devices[index])) {
        return;
    }

    // The device stays published without a driver when this fails.
    status = DmPublicationAllowBinding(&g_acpiBus.Publication, g_acpiBus.DeviceIds[index]);
    if (status != OS_EOK) {
        ERROR("acpi: %s could not be marked for binding, it gets no driver (%u)",
              g_acpiBus.Nodes.Nodes[index].Description.Path, status);
    }
}

// Publishes the root, then every published and kernel-managed node in walk
// order, so each parent is published before its children.
static oserr_t
__Publish(void)
{
    oserr_t status;

    status = __PublishRoot();
    if (status != OS_EOK) {
        return status;
    }

    for (uint32_t i = 0; i < g_acpiBus.Nodes.Count; i++) {
        enum AcpiNodeRole role = g_acpiBus.Nodes.Nodes[i].Role;

        if (role == AcpiNodePublished || role == AcpiNodeKernelManaged) {
            __PublishNode(i);
        }
    }

    // A GpioInt pin that two devices name gets no line for either. That is
    // settled before the waits, so such a device does not wait for its route.
    AcpiConnectionsRefuseSharedPins();
    for (uint32_t i = 0; i < g_acpiBus.Nodes.Count; i++) {
        __AllowNode(i);
    }

    status = DmPublicationFinish(&g_acpiBus.Publication);
    if (status != OS_EOK) {
        ERROR("acpi: the publication of the bus could not be finished (%u)", status);
        return status;
    }
    return OS_EOK;
}

// The number of devices a driver may be bound to now: published, not
// kernel managed and not waiting for a controller. A device whose binding
// mark failed has its own error line.
static uint32_t
__CountBindable(void)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < g_acpiBus.Nodes.Count; i++) {
        if (g_acpiBus.Nodes.Nodes[i].Role == AcpiNodePublished && g_acpiBus.DeviceIds[i] != UUID_INVALID &&
            g_acpiBus.Devices[i].Binding != AcpiBusBindingWaiting) {
            count++;
        }
    }
    return count;
}

// The length of the names in the screen line of waiting devices. Names past
// it are counted as "+N", and the serial port has them all.
#define __WAITING_NAMES_LENGTH 100

// Logs the devices that wait for their controllers. The serial port gets one
// line per device with what it waits for ("acpi: wait \_SB_.ECKB for
// IC20,GIO0"). The screen gets one line with the count and the short names
// that fit, in walk order ("acpi: 9 devices wait for controllers: SDC2 ECKB
// ..."). Each waiting device is named once, and nothing repeats while it
// waits.
static void
__LogWaiting(void)
{
    char     controllers[ACPI_DEVICE_MAX_PATH];
    char     names[__WAITING_NAMES_LENGTH + 1] = "";
    size_t   used = 0;
    uint32_t count = 0;
    uint32_t left = 0;
    int      written;

    for (uint32_t i = 0; i < g_acpiBus.Nodes.Count; i++) {
        const char* path = g_acpiBus.Nodes.Nodes[i].Description.Path;

        if (g_acpiBus.DeviceIds[i] == UUID_INVALID || g_acpiBus.Devices[i].Binding != AcpiBusBindingWaiting) {
            continue;
        }
        AcpiConnectionsDescribeWaits(&g_acpiBus.Devices[i], controllers, sizeof(controllers));
        NOTICE("acpi: wait %s for %s", path, controllers);

        count++;
        written = snprintf(&names[used], sizeof(names) - used, " %s", __ShortPath(path));
        if (left != 0 || written < 0 || (size_t)written >= sizeof(names) - used) {
            names[used] = '\0';
            left++;
            continue;
        }
        used += (size_t)written;
    }

    if (count == 0) {
        return;
    }
    if (left != 0) {
        DEBUG("acpi: %u %s for controllers:%s +%u", count, count == 1 ? "device waits" : "devices wait", names,
              left);
    } else {
        DEBUG("acpi: %u %s for controllers:%s", count, count == 1 ? "device waits" : "devices wait", names);
    }
}

static void
__Fail(
    _In_  oserr_t                 status,
    _Out_ struct DmStartupResult* result)
{
    g_acpiBus.State = __AcpiBusFailed;
    g_acpiBus.Failure = status;
    result->Status = status;
    result->Outcome = DmStartupFailed;
}

/******************************************************************************
 * DMA routes (stage B3).
 *****************************************************************************/

// Works out the DMA route of every published or kernel-managed device and
// stores it, with the bus root as DMA host, in the device's context. Runs
// before binding, so no request reads the context while it is written.
static void
__ResolveDma(void)
{
    for (uint32_t i = 0; i < g_acpiBus.Nodes.Count; i++) {
        if (g_acpiBus.DeviceIds[i] == UUID_INVALID) {
            continue;
        }
        AcpiBusDmaResolve(&g_acpiBus.Nodes.Nodes[i], &g_acpiBus.Devices[i].Dma);
        g_acpiBus.Devices[i].HostId = g_acpiBus.RootId;
    }
}

// One line per device with its DMA route, at the level of the other device
// lines (serial log only), and one summary line that counts each route.
static void
__LogDma(void)
{
    uint32_t counts[AcpiBusDmaRouteCount] = { 0 };
    uint32_t devices = 0;
    uint32_t nonCoherent = 0;

    for (uint32_t i = 0; i < g_acpiBus.Nodes.Count; i++) {
        const struct AcpiBusDma* dma = &g_acpiBus.Devices[i].Dma;
        const char*              path = g_acpiBus.Nodes.Nodes[i].Description.Path;

        if (g_acpiBus.DeviceIds[i] == UUID_INVALID) {
            continue;
        }
        devices++;
        if ((unsigned int)dma->Route < AcpiBusDmaRouteCount) {
            counts[dma->Route]++;
        }

        if (dma->Route == AcpiBusDmaDirect) {
            if (dma->CachePolicy == DmDmaCacheNonCoherent) {
                nonCoherent++;
            }
            NOTICE("acpi: dma %s direct %s limit=0x%llx", path,
                  dma->CachePolicy == DmDmaCacheCoherent ? "coherent" : "non-coherent",
                  (unsigned long long)dma->AddressLimit);
        } else if (dma->Status != OS_EOK) {
            NOTICE("acpi: dma %s none (%s, %u)", path, AcpiBusDmaRouteName(dma->Route), dma->Status);
        } else {
            NOTICE("acpi: dma %s none (%s)", path, AcpiBusDmaRouteName(dma->Route));
        }
    }

    DEBUG("acpi: dma: %u devices, direct %u (non-coherent %u), kernel %u, no _CCA %u, bad _CCA %u, _DMA %u, "
          "not in the tables %u, refused %u, translated %u, _CCA conflict %u, other %u",
          devices, counts[AcpiBusDmaDirect], nonCoherent, counts[AcpiBusDmaKernelManaged],
          counts[AcpiBusDmaNoCoherency], counts[AcpiBusDmaBadCoherency], counts[AcpiBusDmaRangesObject],
          counts[AcpiBusDmaNotNamed], counts[AcpiBusDmaRefused], counts[AcpiBusDmaTranslated],
          counts[AcpiBusDmaCoherencyConflict],
          counts[AcpiBusDmaNotResolved] + counts[AcpiBusDmaPathTooLong] + counts[AcpiBusDmaQueryFailed] +
              counts[AcpiBusDmaBadAnswer]);
}

// Registers the DMA route of every published device, then lets drivers bind.
// Drivers may ask for their resources and DMA as soon as they start, so both
// wait until every device is published. The publication group keeps what
// worked, so a later startup attempt goes on where this one stopped.
static oserr_t
__EnableBinding(void)
{
    oserr_t status;

    status = DmPublicationPrepareDma(&g_acpiBus.Publication);
    if (status != OS_EOK) {
        ERROR("acpi: the DMA routes of the bus could not be registered (%u)", status);
        return status;
    }

    status = DmPublicationEnableBinding(&g_acpiBus.Publication);
    if (status != OS_EOK) {
        ERROR("acpi: drivers could not be bound to the devices of the bus (%u)", status);
        return status;
    }
    return OS_EOK;
}

// The step's answer after __EnableBinding. A failure that may pass later
// keeps the bus in BindingPending for the next attempt.
static void
__FinishBinding(
    _In_  oserr_t                 status,
    _Out_ struct DmStartupResult* result)
{
    __DmStartupFromStatus(status, result);
    switch (result->Outcome) {
        case DmStartupComplete:
            g_acpiBus.State = __AcpiBusPublished;
            DEBUG("acpi: binding enabled for %u devices, kernel-managed devices are never bound",
                  __CountBindable());
            break;
        case DmStartupRetry:
            g_acpiBus.State = __AcpiBusBindingPending;
            break;
        default:
            __Fail(status, result);
            break;
    }
}

void
AcpiBusEnumerate(
    _Out_ struct DmStartupResult* result)
{
    OSFirmwareInfo_t info;
    oserr_t          status;

    switch (g_acpiBus.State) {
        case __AcpiBusPublished:
        case __AcpiBusAbsent:
            __DmStartupFromStatus(OS_EOK, result);
            return;
        case __AcpiBusBindingPending:
            __FinishBinding(__EnableBinding(), result);
            return;
        case __AcpiBusFailed:
            result->Status = g_acpiBus.Failure;
            result->Outcome = DmStartupFailed;
            return;
        case __AcpiBusNotStarted:
            break;
    }

    status = FirmwareQuery(&info);
    if (status != OS_EOK) {
        ERROR("AcpiBusEnumerate: FirmwareQuery failed: %u", status);
        __DmStartupFromStatus(status, result);
        return;
    }

    // The bus only describes a machine whose firmware is ACPI first.
    if (info.Primary != OSFIRMWARE_ACPI) {
        DEBUG("acpi: ACPI is not the primary firmware, no ACPI device bus");
        g_acpiBus.State = __AcpiBusAbsent;
        __DmStartupFromStatus(OS_EOK, result);
        return;
    }

    status = AcpiNamespaceListDevices(&g_acpiBus.Nodes);
    if (status == OS_ENOENT) {
        g_acpiBus.State = __AcpiBusAbsent;
        __DmStartupFromStatus(OS_EOK, result);
        return;
    }
    if (status != OS_EOK) {
        ERROR("AcpiBusEnumerate: the namespace devices could not be listed (%u)", status);
        AcpiNodeListDestroy(&g_acpiBus.Nodes);
        __Fail(status, result);
        return;
    }

    if (g_acpiBus.Nodes.Count != 0) {
        g_acpiBus.DeviceIds = malloc(g_acpiBus.Nodes.Count * sizeof(uuid_t));
        g_acpiBus.Devices = calloc(g_acpiBus.Nodes.Count, sizeof(struct AcpiBusDevice));
        if (g_acpiBus.DeviceIds == NULL || g_acpiBus.Devices == NULL) {
            ERROR("AcpiBusEnumerate: no memory for the records of %u devices", g_acpiBus.Nodes.Count);
            free(g_acpiBus.DeviceIds);
            free(g_acpiBus.Devices);
            g_acpiBus.DeviceIds = NULL;
            g_acpiBus.Devices = NULL;
            AcpiNodeListDestroy(&g_acpiBus.Nodes);
            __Fail(OS_EOOM, result);
            return;
        }
        for (uint32_t i = 0; i < g_acpiBus.Nodes.Count; i++) {
            g_acpiBus.DeviceIds[i] = UUID_INVALID;
        }
    }

    // A failed publication keeps the list and the devices that are already
    // published, as the publication group points into DeviceIds.
    status = __Publish();
    __LogTraceLines();
    __LogResourceLines();
    __LogDeviceList();
    __LogNotPublished();
    __LogStatusFailures();
    __LogKernelManaged();
    __LogSummary();
    __LogResourceFailures();
    __LogValueFailures();
    __LogResourceSummary();
    if (status != OS_EOK) {
        __Fail(status, result);
        return;
    }

    __ResolveDma();
    __LogDma();
    __LogWaiting();
    __FinishBinding(__EnableBinding(), result);
}

enum AcpiBusIdAnswer
AcpiBusListsId(
    _In_ const char* const* ids,
    _In_ uint32_t           count)
{
    if (g_acpiBus.State == __AcpiBusNotStarted) {
        return AcpiBusIdNotKnownYet;
    }

    // A failed bus may still hold the list of the walk, and a device it
    // lists is described by firmware even when it could not be published.
    for (uint32_t i = 0; i < g_acpiBus.Nodes.Count; i++) {
        const struct AcpiNode* node = &g_acpiBus.Nodes.Nodes[i];

        if (node->Role != AcpiNodePublished) {
            continue;
        }
        for (uint32_t j = 0; j < count; j++) {
            if (AcpiDeviceHasId(&node->Description, ids[j])) {
                return AcpiBusIdListed;
            }
        }
    }
    return AcpiBusIdNotListed;
}

uint32_t
AcpiBusDeviceCount(void)
{
    // The arrays exist once the walk has listed the devices.
    return g_acpiBus.DeviceIds != NULL ? g_acpiBus.Nodes.Count : 0;
}

struct AcpiBusDevice*
AcpiBusDeviceAt(
    _In_ uint32_t index)
{
    if (index >= AcpiBusDeviceCount() || g_acpiBus.DeviceIds[index] == UUID_INVALID) {
        return NULL;
    }
    return &g_acpiBus.Devices[index];
}

const struct AcpiNode*
AcpiBusFindNode(
    _In_ const char* path)
{
    for (uint32_t i = 0; i < AcpiBusDeviceCount(); i++) {
        if (g_acpiBus.DeviceIds[i] != UUID_INVALID && !strcmp(g_acpiBus.Nodes.Nodes[i].Description.Path, path)) {
            return &g_acpiBus.Nodes.Nodes[i];
        }
    }
    return NULL;
}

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
 * The log of the ACPI device bus. bus.c calls it after the publication and
 * after the DMA routes. It only reads the list of the walk and the published
 * devices.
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
#include <bus/acpi/bus-log.h>
#include <bus/acpi/device.h>
#include <os/syslog.h>
#include <firmware/acpi/devices.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

// The length of a log line that lists several devices, "acpi: " included.
// With the time and level that syslogd puts in front (about 25 characters),
// a line fits a screen line of 180 characters.
#define __PACKED_LINE_LENGTH 150
#define __LOG_PREFIX_LENGTH  6

// The prefix that is left out of paths in the packed lines.
#define __SYSTEM_BUS_PREFIX     "\\_SB_."
#define __SYSTEM_BUS_PREFIX_LEN 6

/**
 * One log line that collects entries until it is full.
 */
struct __PackedLine {
    const char* Prefix;
    char        Text[__PACKED_LINE_LENGTH + 1];
    size_t      Used;
};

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
    _In_ const struct AcpiNodeList* nodes,
    _In_ uint32_t                   index)
{
    if (index == ACPI_NODE_NONE || nodes->Nodes[index].Description.Path[0] == '\0') {
        return "-";
    }
    return nodes->Nodes[index].Description.Path;
}

// Logs one line per device at trace level, for the serial log. The parent of
// a published device is the device it is published under ("-" for the bus
// root), of a companion its owner, and of any other device the device above
// it in the namespace.
static void
__LogTraceLines(
    _In_ const struct AcpiNodeList* nodes)
{
    char     ids[ACPI_DEVICE_MAX_IDS];
    uint32_t parent;

    for (uint32_t i = 0; i < nodes->Count; i++) {
        const struct AcpiNode* node = &nodes->Nodes[i];

        if (AcpiBusDeviceAt(i) != NULL) {
            parent = AcpiBusPublishedParent(i);
        } else if (node->Role == AcpiNodeCompanion) {
            parent = node->Owner;
        } else {
            parent = node->Parent;
        }

        __JoinIds(&node->Description, ids, sizeof(ids));
        NOTICE("acpi: dev %c %s ids=%s uid=%s sta=%02x dep=%u parent=%s%s%s%s",
               __RoleLetter(node->Role), __TracePath(nodes, i), ids,
               node->Description.Uid[0] != '\0' ? node->Description.Uid : "-",
               node->Description.Status, node->Dependencies,
               __TracePath(nodes, parent),
               node->Reason != NULL ? " (" : "", node->Reason != NULL ? node->Reason : "",
               node->Reason != NULL ? ")" : "");
    }
}

// Logs the devices that have a _HID, in walk order, several per line.
static void
__LogDeviceList(
    _In_ const struct AcpiNodeList* nodes)
{
    struct __PackedLine line = { .Prefix = "" };
    char                entry[ACPI_DEVICE_MAX_PATH + ACPI_DEVICE_MAX_ID + 4];

    DEBUG("acpi: devices as PATH:_HID:STATE, P published K kernel S skipped H hidden A absent F _STA failed R refused");
    for (uint32_t i = 0; i < nodes->Count; i++) {
        const struct AcpiNode* node = &nodes->Nodes[i];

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
    _In_ const struct AcpiNodeList* nodes,
    _In_ uint32_t                   index)
{
    uint32_t status = nodes->Nodes[index].Description.Status;

    for (uint32_t i = 0; i < index; i++) {
        if (__IsHidden(&nodes->Nodes[i]) && nodes->Nodes[i].Description.Status == status) {
            return 0;
        }
    }
    return 1;
}

// Logs the devices that _STA hides, in one group per _STA value, and then
// the devices that can't be described. The IDs of hidden devices are in the
// device list already, so only their paths are listed here.
static void
__LogNotPublished(
    _In_ const struct AcpiNodeList* nodes)
{
    char                prefix[32];
    struct __PackedLine line;
    char                entry[ACPI_DEVICE_MAX_PATH + 32];

    for (uint32_t i = 0; i < nodes->Count; i++) {
        uint32_t status = nodes->Nodes[i].Description.Status;

        if (!__IsHidden(&nodes->Nodes[i]) || !__IsFirstOfStatus(nodes, i)) {
            continue;
        }

        snprintf(prefix, sizeof(prefix), "not published, _STA %02x: ", status);
        line = (struct __PackedLine) { .Prefix = prefix };
        for (uint32_t j = i; j < nodes->Count; j++) {
            if (__IsHidden(&nodes->Nodes[j]) && nodes->Nodes[j].Description.Status == status) {
                __PackedAdd(&line, __ShortPath(__TracePath(nodes, j)));
            }
        }
        __PackedFlush(&line);
    }

    // A path that is too long is named by its parent.
    line = (struct __PackedLine) { .Prefix = "refused: " };
    for (uint32_t i = 0; i < nodes->Count; i++) {
        const struct AcpiNode* node = &nodes->Nodes[i];

        if (node->Role != AcpiNodeRefused) {
            continue;
        }
        if (node->Description.Path[0] != '\0') {
            snprintf(entry, sizeof(entry), "%s(%s)", __ShortPath(node->Description.Path), node->Reason);
        } else {
            snprintf(entry, sizeof(entry), "below %s(%s)", __ShortPath(__TracePath(nodes, node->Parent)), node->Reason);
        }
        __PackedAdd(&line, entry);
    }
    __PackedFlush(&line);
}

// Logs one warning for each _STA that failed (D13).
static void
__LogStatusFailures(
    _In_ const struct AcpiNodeList* nodes)
{
    for (uint32_t i = 0; i < nodes->Count; i++) {
        const struct AcpiNode* node = &nodes->Nodes[i];

        if (node->Role == AcpiNodeStatusFailed) {
            WARNING("acpi: _STA of %s failed (%s), not published, its children are walked",
                    __TracePath(nodes, i), node->Failure);
        }
    }
}

// Logs the kernel-managed devices and why the kernel has them.
static void
__LogKernelManaged(
    _In_ const struct AcpiNodeList* nodes)
{
    struct __PackedLine line = { .Prefix = "kernel managed: " };
    char                entry[ACPI_DEVICE_MAX_PATH + ACPI_DEVICE_MAX_ID + 32];

    for (uint32_t i = 0; i < nodes->Count; i++) {
        const struct AcpiNode* node = &nodes->Nodes[i];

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
__LogSummary(
    _In_ const struct AcpiNodeList* nodes)
{
    // One counter per role. AcpiNodeRefused is the last role.
    uint32_t counts[AcpiNodeRefused + 1] = { 0 };
    uint32_t dependencies = 0;

    for (uint32_t i = 0; i < nodes->Count; i++) {
        counts[nodes->Nodes[i].Role]++;
        if (nodes->Nodes[i].Dependencies != 0) {
            dependencies++;
        }
    }

    DEBUG("acpi: bus: %u devices, published %u, kernel %u, companions %u, skipped %u, no ID %u, "
          "_STA hidden %u below %u failed %u, refused %u, with _DEP %u",
          nodes->Count, counts[AcpiNodePublished], counts[AcpiNodeKernelManaged],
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
    _In_ const struct AcpiNodeList* nodes,
    _In_ uint32_t                   index)
{
    const struct AcpiResources* resources = &nodes->Nodes[index].Resources;

    for (uint32_t i = 0; i < resources->ConnectionCount; i++) {
        const struct AcpiConnection* connection = &resources->Connections[i];
        const char*                  controller = connection->Controller[0] != '\0' ? connection->Controller : "-";

        if (connection->Kind == AcpiConnectionGpioInterrupt || connection->Kind == AcpiConnectionGpioIo) {
            NOTICE("acpi: conn %s %s %s pins=%u+%u", __TracePath(nodes, index), __ConnectionName(connection->Kind),
                   controller, connection->FirstPin, connection->PinCount);
        } else {
            NOTICE("acpi: conn %s %s %s address=0x%x speed=%u", __TracePath(nodes, index),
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
__LogResourceLines(
    _In_ const struct AcpiNodeList* nodes)
{
    struct __ResourceLine line;

    for (uint32_t i = 0; i < nodes->Count; i++) {
        const struct AcpiNode*      node = &nodes->Nodes[i];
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
        NOTICE("acpi: res %s %s", __TracePath(nodes, i), line.Text);
        __LogConnectionLines(nodes, i);
    }
}

// Logs one warning for each device whose _CRS failed or was refused. The
// device is published, but without resources.
static void
__LogResourceFailures(
    _In_ const struct AcpiNodeList* nodes)
{
    for (uint32_t i = 0; i < nodes->Count; i++) {
        const struct AcpiResources* resources = &nodes->Nodes[i].Resources;

        if (resources->State == AcpiResourcesFailed) {
            WARNING("acpi: _CRS of %s failed (%s), it has no resources", __TracePath(nodes, i), resources->Failure);
        } else if (resources->State == AcpiResourcesRefused) {
            WARNING("acpi: _CRS of %s is no valid resource template (%s), it has no resources",
                    __TracePath(nodes, i), resources->Failure);
        }
    }
}

// Logs the summary line of the resources, the last line of the bus.
static void
__LogResourceSummary(
    _In_ const struct AcpiNodeList* nodes)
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

    for (uint32_t i = 0; i < nodes->Count; i++) {
        const struct AcpiResources* resources = &nodes->Nodes[i].Resources;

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

void
AcpiBusLogDevices(
    _In_ const struct AcpiNodeList* nodes)
{
    __LogTraceLines(nodes);
    __LogResourceLines(nodes);
    __LogDeviceList(nodes);
    __LogNotPublished(nodes);
    __LogStatusFailures(nodes);
    __LogKernelManaged(nodes);
    __LogSummary(nodes);
    __LogResourceFailures(nodes);
    __LogResourceSummary(nodes);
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
void
AcpiBusLogWaiting(
    _In_ const struct AcpiNodeList* nodes)
{
    char     controllers[ACPI_DEVICE_MAX_PATH];
    char     names[__WAITING_NAMES_LENGTH + 1] = "";
    size_t   used = 0;
    uint32_t count = 0;
    uint32_t left = 0;
    int      written;

    for (uint32_t i = 0; i < nodes->Count; i++) {
        struct AcpiBusDevice* device = AcpiBusDeviceAt(i);
        const char*           path = nodes->Nodes[i].Description.Path;

        if (device == NULL || device->Consumer.Binding != DmConsumerBindingWaiting) {
            continue;
        }
        AcpiConnectionsDescribeWaits(device, controllers, sizeof(controllers));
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

// One line per device with its DMA route, at the level of the other device
// lines (serial log only), and one summary line that counts each route.
void
AcpiBusLogDma(
    _In_ const struct AcpiNodeList* nodes)
{
    uint32_t counts[AcpiBusDmaRouteCount] = { 0 };
    uint32_t devices = 0;
    uint32_t nonCoherent = 0;

    for (uint32_t i = 0; i < nodes->Count; i++) {
        const struct AcpiBusDevice* device = AcpiBusDeviceAt(i);
        const char*                 path = nodes->Nodes[i].Description.Path;
        const struct AcpiBusDma*    dma;

        if (device == NULL) {
            continue;
        }
        dma = &device->Dma;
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
        } else if (dma->Route == AcpiBusDmaTranslated) {
            if (dma->CachePolicy == DmDmaCacheNonCoherent) {
                nonCoherent++;
            }
            NOTICE("acpi: dma %s translated %s limit=0x%llx", path,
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

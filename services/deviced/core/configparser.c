/**
 * Copyright 2022, Philip Meulengracht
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
 * Device Manager - Driver Configuration
 * Parses driver matching data, resources and capabilities from YAML.
 */

//#define __TRACE

#include <errno.h>
#include <drivers.h>
#include "configparser.h"
#include <ddk/utils.h>
#include <ddk/capabilities.h>
#include <ddk/devices/acpi.h>
#include <ddk/devices/platform.h>
#include <ds/list.h>
#include <yaml/yaml.h>

/**
 * Driver configuration format, as the parser below accepts it. The file has
 * one top-level key, "driver", and every other key sits directly under it.
 * Each key may appear in any order. Numbers are read with strtol, so 0x
 * prefixes work. A class, subclass, vendor, product or resource number that
 * does not parse in full is kept as converted, with a warning.
 *
 * driver:
 *   capabilities:            # names known to CapabilityParse
 *     - deviceio-access
 *     - interrupt-control
 *
 *   compatibles:             # device tree compatible strings, at least one
 *     - brcm,bcm2711-genet-v5
 *
 *   acpi-ids:                # ACPI _HID and _CID strings, at least one
 *     - PNP0303
 *
 *   type:                    # one mapping per field
 *     - class: 0
 *     - subclass: 0
 *
 *   vendors:                 # vendor ID, then its product IDs
 *     - 0x8086:
 *       - 0x1234
 *       - 0x5678
 *
 *   resources:               # parsed and kept, nothing reads them yet
 *     - type: 1
 *       base: 0x70
 *       length: 2
 *
 *   controller-compatibles:
 *     - raspberrypi,firmware-gpio
 *     - raspberrypi,firmware-clocks
 *
 *   clock-routes:
 *     - compatible: brcm,bcm2711-cprman
 *       clock: 51
 *       controller-clock: 12
 *
 *   register-windows:        # fixed register ranges no firmware table names
 *     - address: 0xB220000
 *       length: 0x2000
 *
 * "compatibles", "acpi-ids", "controller-compatibles" and "clock-routes" may
 * each appear once, and the three lists of names must not be empty. An ACPI ID
 * is 1 to ACPI_DEVICE_MAX_ID - 1 visible ASCII characters (a _HID is 7 or 8,
 * a _CID string can be longer), compared with case, and may appear once in
 * the list. The two controller
 * keys are used only when the driver enables its device as a GPIO or clock
 * controller. A clock route needs all three keys exactly once, and its numbers
 * must parse in full. At most DRIVER_MAX_CONTROLLER_COMPATIBLES controller
 * compatibles and DRIVER_MAX_CLOCK_ROUTES routes are accepted.
 * "register-windows" may appear once and must not be empty. A window needs
 * "address" and "length" exactly once, both must parse in full, the length
 * must not be 0 and the window must not run past the end of the address
 * space. At most DRIVER_MAX_REGISTER_WINDOWS windows are accepted. deviced
 * registers them for the driver's device (stage N4 of
 * docs/acpi-input-design.md). Only the ACPI device bus does that, so the
 * key needs "acpi-ids".
 */
enum state {
    STATE_START,    // Before the stream starts.
    STATE_STREAM,   // Between documents in the stream.
    STATE_DOCUMENT, // Before or after the top-level mapping.
    STATE_SECTION,  // Top-level mapping keys.

    STATE_DRIVER,          // Before or after the driver mapping.
    STATE_DRIVERKEY,       // Keys within the driver mapping.
    STATE_DRIVERTYPE,      // Sequence of class and subclass mappings.
    STATE_DRIVERVENDORS,   // Sequence of vendor mappings.
    STATE_DRIVERRESOURCES, // Sequence of resource mappings.

    STATE_TYPECLASS,       // Class value and its mapping end.
    STATE_TYPESUBCLASS,    // Subclass value and its mapping end.

    STATE_VENDOR,          // Vendor ID and product sequence boundaries.
    STATE_VENDORPRODUCT,   // Product IDs for the current vendor.

    STATE_RESOURCE,       // Keys within a resource mapping.
    STATE_RESOURCETYPE,   // Resource type value.
    STATE_RESOURCEBASE,   // Resource base address value.
    STATE_RESOURCELENGTH, // Resource length value.

    STATE_CONTROLLERCOMPATIBLES_LIST, // Start of the controller compatibles sequence.
    STATE_CONTROLLERCOMPATIBLES,      // Controller compatible strings.

    STATE_CLOCKROUTES,               // Sequence of clock route mappings.
    STATE_CLOCKROUTE,                // Keys within a clock route mapping.
    STATE_CLOCKROUTE_COMPATIBLE,     // Compatible string of the route.
    STATE_CLOCKROUTE_CLOCK,          // Clock cell consumers use.
    STATE_CLOCKROUTE_CONTROLLERCLOCK, // Clock number of the driver.

    STATE_WINDOWS,         // Sequence of register window mappings.
    STATE_WINDOW,          // Keys within a register window mapping.
    STATE_WINDOW_ADDRESS,  // Physical address of the window.
    STATE_WINDOW_LENGTH,   // Length of the window.

    STATE_COMPATIBLES_LIST,
    STATE_COMPATIBLES,

    STATE_ACPIIDS_LIST, // Start of the ACPI ID sequence.
    STATE_ACPIIDS,      // ACPI ID strings.

    STATE_CAPABILITIES_LIST,
    STATE_CAPABILITIES,

    STATE_STOP
};

// Keys of one clock route, recorded in __ParserState.RouteKeys.
#define __ROUTE_KEY_COMPATIBLE       0x1U
#define __ROUTE_KEY_CLOCK            0x2U
#define __ROUTE_KEY_CONTROLLER_CLOCK 0x4U
#define __ROUTE_KEYS_ALL             (__ROUTE_KEY_COMPATIBLE | __ROUTE_KEY_CLOCK | __ROUTE_KEY_CONTROLLER_CLOCK)

// Controller keys of the driver mapping, recorded in __ParserState.ControllerKeys.
#define __CONTROLLER_KEY_COMPATIBLES  0x1U
#define __CONTROLLER_KEY_CLOCK_ROUTES 0x2U
#define __CONTROLLER_KEY_WINDOWS      0x4U

// Keys of one register window, recorded in __ParserState.WindowKeys.
#define __WINDOW_KEY_ADDRESS 0x1U
#define __WINDOW_KEY_LENGTH  0x2U
#define __WINDOW_KEYS_ALL    (__WINDOW_KEY_ADDRESS | __WINDOW_KEY_LENGTH)

/**
 * @brief YAML parsing position and the configuration being assembled.
 * Vendor and Resource point to entries under construction. Completed entries
 * are added to Driver's lists when their YAML mappings end. A clock route is
 * built in Driver.ClockRoutes[Driver.ClockRouteCount], and the count grows
 * when its mapping ends. RouteKeys holds the __ROUTE_KEY_* bits of the keys
 * the route under construction has, and WindowKeys the __WINDOW_KEY_* bits
 * of the register window under construction, which is built the same way. ControllerKeys holds the __CONTROLLER_KEY_*
 * bits of the controller keys seen, so a second one is refused.
 */
struct __ParserState {
    enum state                 State;
    struct DriverConfiguration Driver;
    struct DriverVendor*       Vendor;
    struct DriverResource*     Resource;
    uint32_t                   RouteKeys;
    uint32_t                   WindowKeys;
    uint32_t                   ControllerKeys;
};

static oserr_t
__AddProduct(
    _InOut_ struct DriverVendor* vendor,
    _In_    uint32_t             productId)
{
    struct DriverProduct* product;

    product = malloc(sizeof(struct DriverProduct));
    if (!product) {
        ERROR("__AddProduct: failed to allocate product 0x%x for vendor 0x%x (%u)",
              productId, vendor->Id, OS_EOOM);
        return OS_EOOM;
    }

    ELEMENT_INIT(&product->ListHeader, 0, product);
    product->Id = productId;
    list_append(&vendor->Products, &product->ListHeader);
    return OS_EOK;
}

static int
__AddCompatible(
    _InOut_ struct __ParserState* state,
    _In_    const yaml_event_t*   event)
{
    struct DriverCompatible* compatible;
    size_t                   length = event->data.scalar.length;
    const char*              value = (const char*)event->data.scalar.value;

    if (!length || length >= PLATFORM_DEVICE_MAX_COMPATIBLES) {
        WARNING("__AddCompatible: invalid compatible length %zu", length);
        return -1;
    }
    
    if (memchr(value, 0, length) != NULL) {
        WARNING("__AddCompatible: compatible contains an embedded NUL");
        return -1;
    }

    compatible = calloc(1, sizeof(*compatible));
    if (compatible == NULL) {
        ERROR("__AddCompatible: failed to allocate compatible %s (%u)", value, OS_EOOM);
        return -1;
    }

    ELEMENT_INIT(&compatible->ListHeader, 0, compatible);
    compatible->Name = strdup(value);
    if (compatible->Name == NULL) {
        ERROR("__AddCompatible: failed to copy compatible %s (%u)", value, OS_EOOM);
        free(compatible);
        return -1;
    }

    list_append(&state->Driver.Compatibles, &compatible->ListHeader);
    return 0;
}

static int
__ParseRouteNumber(
    _In_  const char* value,
    _Out_ uint32_t*   number)
{
    unsigned long long result;
    char*              end;

    // A route number selects a clock, so a value that does not parse in full
    // is an error and is never kept partially, unlike the older keys. strtoull
    // accepts a minus sign and negates the value, so that is refused first.
    if (strchr(value, '-') != NULL) {
        ERROR("__ParseRouteNumber: invalid clock route number %s", value);
        return -1;
    }

    errno = 0;
    result = strtoull(value, &end, 0);
    if (end == value || *end != '\0' || errno != 0 || result > UINT32_MAX) {
        ERROR("__ParseRouteNumber: invalid clock route number %s", value);
        return -1;
    }
    *number = (uint32_t)result;
    return 0;
}

static int
__RouteKey(
    _InOut_ struct __ParserState* state,
    _In_    uint32_t              key,
    _In_    const char*           name)
{
    if (state->RouteKeys & key) {
        ERROR("__RouteKey: clock route %u repeats the key %s", state->Driver.Controller.ClockRouteCount, name);
        return -1;
    }
    state->RouteKeys |= key;
    return 0;
}

static int
__CopyControllerCompatible(
    _In_  const yaml_event_t* event,
    _Out_ char*               compatible)
{
    size_t      length = event->data.scalar.length;
    const char* value = (const char*)event->data.scalar.value;

    if (length == 0 || length >= DRIVER_CONTROLLER_COMPATIBLE_MAX) {
        ERROR("__CopyControllerCompatible: compatible has length %zu, the limit is %u",
              length, (uint32_t)DRIVER_CONTROLLER_COMPATIBLE_MAX - 1);
        return -1;
    }

    if (memchr(value, 0, length) != NULL) {
        ERROR("__CopyControllerCompatible: compatible contains an embedded NUL");
        return -1;
    }

    memcpy(compatible, value, length);
    compatible[length] = '\0';
    return 0;
}

// Logs an event that the current parser state does not accept. Every
// handler below ends with this for events it does not know.
static int
__UnexpectedEvent(
    _In_ const struct __ParserState* s,
    _In_ const yaml_event_t*         event)
{
    ERROR("__UnexpectedEvent: unexpected event %d in state %d.", event->type, s->State);
    return -1;
}

// The stream and document framing around the top-level mapping, and its one
// "driver" key.
static int
__ConsumeFraming(
    _InOut_ struct __ParserState* s,
    _In_    const yaml_event_t*   event)
{
    char* value;

    switch (s->State) {
        case STATE_START:
            if (event->type != YAML_STREAM_START_EVENT) {
                return __UnexpectedEvent(s, event);
            }
            s->State = STATE_STREAM;
            return 0;

        case STATE_STREAM:
            switch (event->type) {
                case YAML_DOCUMENT_START_EVENT:
                    s->State = STATE_DOCUMENT;
                    return 0;
                case YAML_STREAM_END_EVENT:
                    s->State = STATE_STOP;
                    return 0;
                default:
                    return __UnexpectedEvent(s, event);
            }

        case STATE_DOCUMENT:
            switch (event->type) {
                case YAML_MAPPING_START_EVENT:
                    s->State = STATE_SECTION;
                    return 0;
                case YAML_DOCUMENT_END_EVENT:
                    s->State = STATE_STREAM;
                    return 0;
                default:
                    return __UnexpectedEvent(s, event);
            }

        case STATE_SECTION:
            switch (event->type) {
                case YAML_SCALAR_EVENT:
                    value = (char*)event->data.scalar.value;
                    if (strcmp(value, "driver") == 0) {
                        s->State = STATE_DRIVER;
                    } else {
                        ERROR("__ConsumeFraming: unexpected scalar: %s, expected 'driver'", value);
                        return -1;
                    }
                    return 0;
                case YAML_DOCUMENT_END_EVENT:
                    s->State = STATE_STREAM;
                    return 0;
                default:
                    return __UnexpectedEvent(s, event);
            }

        default:
            // STATE_DRIVER: the driver mapping itself.
            switch (event->type) {
                case YAML_MAPPING_START_EVENT:
                    s->State = STATE_DRIVERKEY;
                    return 0;
                case YAML_MAPPING_END_EVENT:
                    s->State = STATE_SECTION;
                    return 0;
                default:
                    return __UnexpectedEvent(s, event);
            }
    }
}

// A key of the driver mapping selects the state of its value. A list that
// may appear once is refused the second time.
static int
__ConsumeDriverKey(
    _InOut_ struct __ParserState* s,
    _In_    const yaml_event_t*   event)
{
    char* value;

    switch (event->type) {
        case YAML_SCALAR_EVENT:
            value = (char*)event->data.scalar.value;
            if (strcmp(value, "capabilities") == 0) {
                s->State = STATE_CAPABILITIES_LIST;
            } else if (strcmp(value, "compatibles") == 0) {
                if (s->Driver.Compatibles.count != 0) {
                    ERROR("__ConsumeDriverKey: duplicate compatibles list");
                    return -1;
                }
                s->State = STATE_COMPATIBLES_LIST;
            } else if (strcmp(value, "acpi-ids") == 0) {
                if (s->Driver.AcpiIds.count != 0) {
                    ERROR("__ConsumeDriverKey: duplicate acpi-ids list");
                    return -1;
                }
                s->State = STATE_ACPIIDS_LIST;
            } else if (strcmp(value, "type") == 0) {
                s->State = STATE_DRIVERTYPE;
            } else if (strcmp(value, "vendors") == 0) {
                s->State = STATE_DRIVERVENDORS;
            } else if (strcmp(value, "resources") == 0) {
                s->State = STATE_DRIVERRESOURCES;
            } else if (strcmp(value, "controller-compatibles") == 0) {
                if (s->ControllerKeys & __CONTROLLER_KEY_COMPATIBLES) {
                    ERROR("__ConsumeDriverKey: duplicate controller-compatibles list");
                    return -1;
                }
                s->ControllerKeys |= __CONTROLLER_KEY_COMPATIBLES;
                s->State = STATE_CONTROLLERCOMPATIBLES_LIST;
            } else if (strcmp(value, "clock-routes") == 0) {
                if (s->ControllerKeys & __CONTROLLER_KEY_CLOCK_ROUTES) {
                    ERROR("__ConsumeDriverKey: duplicate clock-routes list");
                    return -1;
                }
                s->ControllerKeys |= __CONTROLLER_KEY_CLOCK_ROUTES;
                s->State = STATE_CLOCKROUTES;
            } else if (strcmp(value, "register-windows") == 0) {
                if (s->ControllerKeys & __CONTROLLER_KEY_WINDOWS) {
                    ERROR("__ConsumeDriverKey: duplicate register-windows list");
                    return -1;
                }
                s->ControllerKeys |= __CONTROLLER_KEY_WINDOWS;
                s->State = STATE_WINDOWS;
            } else {
                ERROR("__ConsumeDriverKey: unexpected key: %s", value);
                return -1;
            }
            return 0;
        case YAML_MAPPING_END_EVENT:
            s->State = STATE_DRIVER;
            return 0;
        default:
            return __UnexpectedEvent(s, event);
    }
}

// The "type" list: one mapping per class or subclass field. A value that does
// not parse in full is kept as converted, with a warning.
static int
__ConsumeType(
    _InOut_ struct __ParserState* s,
    _In_    const yaml_event_t*   event)
{
    char* value;
    char* end;

    if (s->State == STATE_DRIVERTYPE) {
        switch (event->type) {
            case YAML_SEQUENCE_START_EVENT:
            case YAML_MAPPING_START_EVENT:
                // Each class or subclass field has its own mapping in the sequence.
                return 0;

            case YAML_SEQUENCE_END_EVENT:
                s->State = STATE_DRIVERKEY;
                return 0;

            case YAML_SCALAR_EVENT:
                value = (char*)event->data.scalar.value;
                if (strcmp(value, "class") == 0) {
                    s->State = STATE_TYPECLASS;
                } else if (strcmp(value, "subclass") == 0) {
                    s->State = STATE_TYPESUBCLASS;
                } else {
                    ERROR("__ConsumeType: unexpected key: %s", value);
                    return -1;
                }
                return 0;
            default:
                return __UnexpectedEvent(s, event);
        }
    }

    // STATE_TYPECLASS or STATE_TYPESUBCLASS: the value and the end of its mapping.
    switch (event->type) {
        case YAML_SCALAR_EVENT:
            value = (char*)event->data.scalar.value;
            if (s->State == STATE_TYPECLASS) {
                s->Driver.Class = (uint32_t)strtol(value, &end, 0);
                if (end == value || *end != '\0') {
                    WARNING("__ConsumeType: invalid class value %s; keeping conversion result", value);
                }
            } else {
                s->Driver.Subclass = (uint32_t)strtol(value, &end, 0);
                if (end == value || *end != '\0') {
                    WARNING("__ConsumeType: invalid subclass value %s; keeping conversion result", value);
                }
            }
            return 0;

        case YAML_MAPPING_END_EVENT:
            s->State = STATE_DRIVERTYPE;
            return 0;
        default:
            return __UnexpectedEvent(s, event);
    }
}

// The "vendors" list: one mapping per vendor ID, each with a sequence of
// product IDs. A vendor joins the configuration when its mapping ends.
static int
__ConsumeVendors(
    _InOut_ struct __ParserState* s,
    _In_    const yaml_event_t*   event)
{
    char*    value;
    char*    end;
    uint32_t productId;
    oserr_t  osStatus;

    switch (s->State) {
        case STATE_DRIVERVENDORS:
            switch (event->type) {
                case YAML_SEQUENCE_START_EVENT:
                    return 0;

                case YAML_SEQUENCE_END_EVENT:
                    s->State = STATE_DRIVERKEY;
                    return 0;

                case YAML_MAPPING_START_EVENT:
                    s->State = STATE_VENDOR;
                    return 0;

                default:
                    return __UnexpectedEvent(s, event);
            }

        case STATE_VENDOR:
            switch (event->type) {
                case YAML_MAPPING_END_EVENT:
                    if (s->Vendor == NULL) {
                        ERROR("__ConsumeVendors: vendor mapping at line %zu ends without a vendor ID",
                              event->start_mark.line + 1);
                        return -1;
                    }

                    // The vendor and its products now belong to the configuration.
                    list_append(&s->Driver.Vendors, &s->Vendor->ListHeader);
                    s->Vendor = NULL;
                    s->State = STATE_DRIVERVENDORS;
                    return 0;

                case YAML_SEQUENCE_START_EVENT:
                    if (s->Vendor == NULL) {
                        ERROR("__ConsumeVendors: product list at line %zu comes before its vendor ID",
                              event->start_mark.line + 1);
                        return -1;
                    }
                    s->State = STATE_VENDORPRODUCT;
                    return 0;

                case YAML_SCALAR_EVENT:
                    // A vendor mapping has one key, the vendor ID, and its
                    // value is the product list. A second scalar is either a
                    // second key or a value that is not a list.
                    if (s->Vendor != NULL) {
                        ERROR("__ConsumeVendors: vendor 0x%x has a second key or a value that is not a "
                              "product list (%s)", s->Vendor->Id, (const char*)event->data.scalar.value);
                        return -1;
                    }

                    // The scalar key supplies the vendor ID for the product sequence.
                    s->Vendor = malloc(sizeof(struct DriverVendor));
                    if (!s->Vendor) {
                        ERROR("__ConsumeVendors: failed to allocate vendor %s (%u)",
                              event->data.scalar.value, OS_EOOM);
                        return -1;
                    }
                    ELEMENT_INIT(&s->Vendor->ListHeader, 0, s->Vendor);
                    list_construct(&s->Vendor->Products);
                    value = (char*)event->data.scalar.value;
                    s->Vendor->Id = (uint32_t)strtol(value, &end, 0);
                    if (end == value || *end != '\0') {
                        WARNING("__ConsumeVendors: invalid vendor value %s; keeping conversion result", value);
                    }
                    return 0;

                default:
                    return __UnexpectedEvent(s, event);
            }

        default:
            // STATE_VENDORPRODUCT: the product IDs of the current vendor.
            switch (event->type) {
                case YAML_SEQUENCE_END_EVENT:
                    s->State = STATE_VENDOR;
                    return 0;

                case YAML_SCALAR_EVENT:
                    value = (char*)event->data.scalar.value;
                    productId = (uint32_t)strtol(value, &end, 0);
                    if (end == value || *end != '\0') {
                        WARNING("__ConsumeVendors: invalid product value %s; keeping conversion result", value);
                    }
                    if (!productId) {
                        WARNING("__ConsumeVendors: failed to parse product id: %s",
                                (const char*)event->data.scalar.value);
                    } else {
                        osStatus = __AddProduct(s->Vendor, productId);
                        if (osStatus != OS_EOK) {
                            return -1;
                        }
                    }
                    return 0;
                default:
                    return __UnexpectedEvent(s, event);
            }
    }
}

// The "resources" list: one mapping per resource with type, base and length.
// A resource joins the configuration when its mapping ends. Nothing reads
// the parsed resources today.
static int
__ConsumeResources(
    _InOut_ struct __ParserState* s,
    _In_    const yaml_event_t*   event)
{
    char* value;
    char* end;

    switch (s->State) {
        case STATE_DRIVERRESOURCES:
            switch (event->type) {
                case YAML_SEQUENCE_START_EVENT:
                    return 0;

                case YAML_MAPPING_START_EVENT:
                    // Keep the entry separate until its mapping has been parsed.
                    s->Resource = malloc(sizeof(struct DriverResource));
                    if (!s->Resource) {
                        ERROR("__ConsumeResources: failed to allocate resource at line %zu, column %zu (%u)",
                              event->start_mark.line + 1, event->start_mark.column + 1, OS_EOOM);
                        return -1;
                    }
                    memset(s->Resource, 0, sizeof(struct DriverResource));
                    ELEMENT_INIT(&s->Resource->ListHeader, 0, s->Resource);
                    s->State = STATE_RESOURCE;
                    return 0;

                case YAML_SEQUENCE_END_EVENT:
                    s->State = STATE_DRIVERKEY;
                    return 0;

                default:
                    return __UnexpectedEvent(s, event);
            }

        case STATE_RESOURCE:
            switch (event->type) {
                case YAML_MAPPING_END_EVENT:
                    // The completed resource now belongs to the configuration.
                    list_append(&s->Driver.Resources, &s->Resource->ListHeader);
                    s->Resource = NULL;
                    s->State = STATE_DRIVERRESOURCES;
                    return 0;

                case YAML_SCALAR_EVENT:
                    value = (char*)event->data.scalar.value;
                    if (strcmp(value, "type") == 0) {
                        s->State = STATE_RESOURCETYPE;
                    } else if (strcmp(value, "base") == 0) {
                        s->State = STATE_RESOURCEBASE;
                    } else if (strcmp(value, "length") == 0) {
                        s->State = STATE_RESOURCELENGTH;
                    } else {
                        ERROR("__ConsumeResources: unexpected key: %s", value);
                        return -1;
                    }
                    return 0;

                default:
                    return __UnexpectedEvent(s, event);
            }

        default:
            // STATE_RESOURCETYPE, STATE_RESOURCEBASE or STATE_RESOURCELENGTH.
            if (event->type != YAML_SCALAR_EVENT) {
                return __UnexpectedEvent(s, event);
            }

            value = (char*)event->data.scalar.value;
            if (s->State == STATE_RESOURCETYPE) {
                s->Resource->Type = (int)strtol(value, &end, 0);
                if (end == value || *end != '\0') {
                    WARNING("__ConsumeResources: invalid resource type %s; keeping conversion result", value);
                }
            } else if (s->State == STATE_RESOURCEBASE) {
                s->Resource->Base = (uintptr_t)strtoll(value, &end, 0);
                if (end == value || *end != '\0') {
                    WARNING("__ConsumeResources: invalid resource base %s; keeping conversion result", value);
                }
            } else {
                s->Resource->Length = (size_t)strtoll(value, &end, 0);
                if (end == value || *end != '\0') {
                    WARNING("__ConsumeResources: invalid resource length %s; keeping conversion result", value);
                }
            }
            s->State = STATE_RESOURCE;
            return 0;
    }
}

// The "controller-compatibles" list. It must be a non-empty sequence of at
// most DRIVER_MAX_CONTROLLER_COMPATIBLES strings.
static int
__ConsumeControllerCompatibles(
    _InOut_ struct __ParserState* s,
    _In_    const yaml_event_t*   event)
{
    int status;

    if (s->State == STATE_CONTROLLERCOMPATIBLES_LIST) {
        if (event->type != YAML_SEQUENCE_START_EVENT) {
            ERROR("__ConsumeControllerCompatibles: controller-compatibles must be a sequence, event %d in state %d",
                  event->type, s->State);
            return -1;
        }
        s->State = STATE_CONTROLLERCOMPATIBLES;
        return 0;
    }

    if (event->type == YAML_SEQUENCE_END_EVENT) {
        if (s->Driver.Controller.CompatibleCount == 0) {
            ERROR("__ConsumeControllerCompatibles: controller-compatibles list is empty");
            return -1;
        }
        s->State = STATE_DRIVERKEY;
        return 0;
    }

    if (event->type != YAML_SCALAR_EVENT) {
        ERROR("__ConsumeControllerCompatibles: controller compatible must be a string, event %d in state %d",
              event->type, s->State);
        return -1;
    }

    if (s->Driver.Controller.CompatibleCount == DRIVER_MAX_CONTROLLER_COMPATIBLES) {
        ERROR("__ConsumeControllerCompatibles: more than %u controller compatibles",
              (uint32_t)DRIVER_MAX_CONTROLLER_COMPATIBLES);
        return -1;
    }

    status = __CopyControllerCompatible(
        event,
        &s->Driver.Controller.Compatibles[s->Driver.Controller.CompatibleCount][0]
    );
    if (status != 0) {
        return status;
    }
    s->Driver.Controller.CompatibleCount++;
    return 0;
}

// The "clock-routes" list. Each route is built in place and counts once its
// mapping has ended with all three keys, each given once.
static int
__ConsumeClockRoutes(
    _InOut_ struct __ParserState* s,
    _In_    const yaml_event_t*   event)
{
    char* value;
    int   status;

    switch (s->State) {
        case STATE_CLOCKROUTES:
            switch (event->type) {
                case YAML_SEQUENCE_START_EVENT:
                    return 0;

                case YAML_MAPPING_START_EVENT:
                    // The route is built in place. It counts once its mapping
                    // has ended with every key.
                    if (s->Driver.Controller.ClockRouteCount == DRIVER_MAX_CLOCK_ROUTES) {
                        ERROR("__ConsumeClockRoutes: more than %u clock routes", (uint32_t)DRIVER_MAX_CLOCK_ROUTES);
                        return -1;
                    }
                    memset(&s->Driver.Controller.ClockRoutes[s->Driver.Controller.ClockRouteCount], 0, sizeof(struct DriverClockRoute));
                    s->RouteKeys = 0;
                    s->State = STATE_CLOCKROUTE;
                    return 0;

                case YAML_SEQUENCE_END_EVENT:
                    s->State = STATE_DRIVERKEY;
                    return 0;

                default:
                    return __UnexpectedEvent(s, event);
            }

        case STATE_CLOCKROUTE:
            switch (event->type) {
                case YAML_MAPPING_END_EVENT:
                    if (s->RouteKeys != __ROUTE_KEYS_ALL) {
                        ERROR("__ConsumeClockRoutes: clock route %u lacks compatible, clock or controller-clock",
                              s->Driver.Controller.ClockRouteCount);
                        return -1;
                    }
                    s->Driver.Controller.ClockRouteCount++;
                    s->State = STATE_CLOCKROUTES;
                    return 0;

                case YAML_SCALAR_EVENT:
                    value = (char*)event->data.scalar.value;
                    if (strcmp(value, "compatible") == 0) {
                        status = __RouteKey(s, __ROUTE_KEY_COMPATIBLE, value);
                        s->State = STATE_CLOCKROUTE_COMPATIBLE;
                    } else if (strcmp(value, "clock") == 0) {
                        status = __RouteKey(s, __ROUTE_KEY_CLOCK, value);
                        s->State = STATE_CLOCKROUTE_CLOCK;
                    } else if (strcmp(value, "controller-clock") == 0) {
                        status = __RouteKey(s, __ROUTE_KEY_CONTROLLER_CLOCK, value);
                        s->State = STATE_CLOCKROUTE_CONTROLLERCLOCK;
                    } else {
                        ERROR("__ConsumeClockRoutes: unexpected clock route key: %s", value);
                        return -1;
                    }
                    if (status != 0) {
                        return status;
                    }
                    return 0;

                default:
                    return __UnexpectedEvent(s, event);
            }

        case STATE_CLOCKROUTE_COMPATIBLE:
            if (event->type != YAML_SCALAR_EVENT) {
                ERROR("__ConsumeClockRoutes: clock route compatible must be a string, event %d", event->type);
                return -1;
            }
            status = __CopyControllerCompatible(
                event,
                &s->Driver.Controller.ClockRoutes[s->Driver.Controller.ClockRouteCount].Compatible[0]
            );
            if (status != 0) {
                return status;
            }
            s->State = STATE_CLOCKROUTE;
            return 0;

        default:
            // STATE_CLOCKROUTE_CLOCK or STATE_CLOCKROUTE_CONTROLLERCLOCK.
            if (event->type != YAML_SCALAR_EVENT) {
                ERROR("__ConsumeClockRoutes: clock route number must be a scalar, event %d", event->type);
                return -1;
            }
            status = __ParseRouteNumber(
                (const char*)event->data.scalar.value,
                s->State == STATE_CLOCKROUTE_CLOCK ?
                    &s->Driver.Controller.ClockRoutes[s->Driver.Controller.ClockRouteCount].Clock :
                    &s->Driver.Controller.ClockRoutes[s->Driver.Controller.ClockRouteCount].ControllerClock
            );
            if (status != 0) {
                return status;
            }
            s->State = STATE_CLOCKROUTE;
            return 0;
    }
}

// Parses one number of a register window in full: an address or a length of
// up to 64 bits, never negative.
static int
__ParseWindowNumber(
    _In_  const char* value,
    _Out_ uint64_t*   number)
{
    unsigned long long result;
    char*              end;

    if (strchr(value, '-') != NULL) {
        ERROR("__ParseWindowNumber: invalid register window number %s", value);
        return -1;
    }

    // A value too large for 64 bits saturates to the largest one, which is
    // no usable address or length either, so it is refused as well.
    errno = 0;
    result = strtoull(value, &end, 0);
    if (end == value || *end != '\0' || errno != 0 || result == ULLONG_MAX) {
        ERROR("__ParseWindowNumber: invalid register window number %s", value);
        return -1;
    }
    *number = (uint64_t)result;
    return 0;
}

// Checks the window under construction once its mapping has ended: both
// keys given, a length that is not 0 and no wrap past the end of the
// address space.
static int
__CheckWindow(
    _In_ const struct __ParserState* s)
{
    const struct DriverRegisterWindow* window = &s->Driver.RegisterWindows.Windows[s->Driver.RegisterWindows.Count];

    if (s->WindowKeys != __WINDOW_KEYS_ALL) {
        ERROR("__CheckWindow: register window %u lacks address or length", s->Driver.RegisterWindows.Count);
        return -1;
    }
    if (window->Length == 0 || window->Length - 1 > UINT64_MAX - window->Address) {
        ERROR("__CheckWindow: register window %u at 0x%llx of 0x%llx bytes is empty or wraps",
              s->Driver.RegisterWindows.Count, (unsigned long long)window->Address,
              (unsigned long long)window->Length);
        return -1;
    }
    return 0;
}

// The "register-windows" list. Each window is built in place and counts once
// its mapping has ended with both keys, each given once.
static int
__ConsumeWindows(
    _InOut_ struct __ParserState* s,
    _In_    const yaml_event_t*   event)
{
    struct DriverRegisterWindow* window = &s->Driver.RegisterWindows.Windows[s->Driver.RegisterWindows.Count];
    char*                        value;
    uint32_t                     key;

    switch (s->State) {
        case STATE_WINDOWS:
            switch (event->type) {
                case YAML_SEQUENCE_START_EVENT:
                    return 0;

                case YAML_MAPPING_START_EVENT:
                    if (s->Driver.RegisterWindows.Count == DRIVER_MAX_REGISTER_WINDOWS) {
                        ERROR("__ConsumeWindows: more than %u register windows",
                              (uint32_t)DRIVER_MAX_REGISTER_WINDOWS);
                        return -1;
                    }
                    memset(window, 0, sizeof(*window));
                    s->WindowKeys = 0;
                    s->State = STATE_WINDOW;
                    return 0;

                case YAML_SEQUENCE_END_EVENT:
                    if (s->Driver.RegisterWindows.Count == 0) {
                        ERROR("__ConsumeWindows: register-windows is empty");
                        return -1;
                    }
                    s->State = STATE_DRIVERKEY;
                    return 0;

                default:
                    return __UnexpectedEvent(s, event);
            }

        case STATE_WINDOW:
            switch (event->type) {
                case YAML_MAPPING_END_EVENT:
                    if (__CheckWindow(s) != 0) {
                        return -1;
                    }
                    s->Driver.RegisterWindows.Count++;
                    s->State = STATE_WINDOWS;
                    return 0;

                case YAML_SCALAR_EVENT:
                    value = (char*)event->data.scalar.value;
                    if (strcmp(value, "address") == 0) {
                        key = __WINDOW_KEY_ADDRESS;
                        s->State = STATE_WINDOW_ADDRESS;
                    } else if (strcmp(value, "length") == 0) {
                        key = __WINDOW_KEY_LENGTH;
                        s->State = STATE_WINDOW_LENGTH;
                    } else {
                        ERROR("__ConsumeWindows: unexpected register window key: %s", value);
                        return -1;
                    }
                    if (s->WindowKeys & key) {
                        ERROR("__ConsumeWindows: register window %u repeats the key %s",
                              s->Driver.RegisterWindows.Count, value);
                        return -1;
                    }
                    s->WindowKeys |= key;
                    return 0;

                default:
                    return __UnexpectedEvent(s, event);
            }

        default:
            // STATE_WINDOW_ADDRESS or STATE_WINDOW_LENGTH.
            if (event->type != YAML_SCALAR_EVENT) {
                ERROR("__ConsumeWindows: register window number must be a scalar, event %d", event->type);
                return -1;
            }
            if (__ParseWindowNumber((const char*)event->data.scalar.value,
                                    s->State == STATE_WINDOW_ADDRESS ? &window->Address : &window->Length) != 0) {
                return -1;
            }
            s->State = STATE_WINDOW;
            return 0;
    }
}

// The "compatibles" list. It must be a non-empty sequence of strings.
static int
__ConsumeCompatibles(
    _InOut_ struct __ParserState* s,
    _In_    const yaml_event_t*   event)
{
    int status;

    if (s->State == STATE_COMPATIBLES_LIST) {
        if (event->type != YAML_SEQUENCE_START_EVENT) {
            return __UnexpectedEvent(s, event);
        }
        s->State = STATE_COMPATIBLES;
        return 0;
    }

    switch (event->type) {
        case YAML_SCALAR_EVENT:
            if (event->data.scalar.value != NULL) {
                status = __AddCompatible(s, event);
                if (status != 0) {
                    return status;
                }
                return 0;
            }
            return 0;

        case YAML_SEQUENCE_END_EVENT:
            if (s->Driver.Compatibles.count == 0) {
                ERROR("__ConsumeCompatibles: compatibles list is empty");
                return -1;
            }
            s->State = STATE_DRIVERKEY;
            return 0;
        default:
            return __UnexpectedEvent(s, event);
    }
}

// Adds one entry of "acpi-ids". The ID must be visible ASCII and fit
// AcpiDevice_t, because a longer one could never match, and it must not be
// in the list already.
static int
__AddAcpiId(
    _InOut_ struct __ParserState* state,
    _In_    const yaml_event_t*   event)
{
    struct DriverCompatible* acpiId;
    size_t                   length = event->data.scalar.length;
    const char*              value = (const char*)event->data.scalar.value;

    if (length == 0 || length >= ACPI_DEVICE_MAX_ID) {
        ERROR("__AddAcpiId: an ACPI ID has length %zu, the limit is %u", length, ACPI_DEVICE_MAX_ID - 1);
        return -1;
    }

    // Visible ASCII is what the ACPI bus keeps of an ID (AcpiDeviceValidate).
    // The check also refuses an embedded NUL.
    for (size_t i = 0; i < length; i++) {
        if (value[i] < 0x21 || value[i] > 0x7E) {
            ERROR("__AddAcpiId: the ACPI ID %s holds byte 0x%x at %zu, only visible ASCII is allowed",
                  value, (unsigned char)value[i], i);
            return -1;
        }
    }

    foreach (i, &state->Driver.AcpiIds) {
        const struct DriverCompatible* entry = i->value;
        if (strcmp(entry->Name, value) == 0) {
            ERROR("__AddAcpiId: the ACPI ID %s is listed twice", value);
            return -1;
        }
    }

    acpiId = calloc(1, sizeof(*acpiId));
    if (acpiId == NULL) {
        ERROR("__AddAcpiId: failed to allocate ACPI ID %s (%u)", value, OS_EOOM);
        return -1;
    }

    ELEMENT_INIT(&acpiId->ListHeader, 0, acpiId);
    acpiId->Name = strdup(value);
    if (acpiId->Name == NULL) {
        ERROR("__AddAcpiId: failed to copy ACPI ID %s (%u)", value, OS_EOOM);
        free(acpiId);
        return -1;
    }

    list_append(&state->Driver.AcpiIds, &acpiId->ListHeader);
    return 0;
}

// The "acpi-ids" list. It must be a non-empty sequence of strings.
static int
__ConsumeAcpiIds(
    _InOut_ struct __ParserState* s,
    _In_    const yaml_event_t*   event)
{
    if (s->State == STATE_ACPIIDS_LIST) {
        if (event->type != YAML_SEQUENCE_START_EVENT) {
            ERROR("__ConsumeAcpiIds: acpi-ids must be a sequence, event %d in state %d",
                  event->type, s->State);
            return -1;
        }
        s->State = STATE_ACPIIDS;
        return 0;
    }

    switch (event->type) {
        case YAML_SCALAR_EVENT:
            return __AddAcpiId(s, event);

        case YAML_SEQUENCE_END_EVENT:
            if (s->Driver.AcpiIds.count == 0) {
                ERROR("__ConsumeAcpiIds: acpi-ids list is empty");
                return -1;
            }
            s->State = STATE_DRIVERKEY;
            return 0;

        default:
            ERROR("__ConsumeAcpiIds: an ACPI ID must be a string, event %d in state %d",
                  event->type, s->State);
            return -1;
    }
}

// The "capabilities" list. Every name must be a known capability.
static int
__ConsumeCapabilities(
    _InOut_ struct __ParserState* s,
    _In_    const yaml_event_t*   event)
{
    Capabilities_t capability;

    if (s->State == STATE_CAPABILITIES_LIST) {
        if (event->type != YAML_SEQUENCE_START_EVENT) {
            ERROR("__ConsumeCapabilities: capabilities must be a sequence, event %d in state %d",
                  event->type, s->State);
            return -1;
        }
        s->State = STATE_CAPABILITIES;
        return 0;
    }

    if (event->type == YAML_SEQUENCE_END_EVENT) {
        s->State = STATE_DRIVERKEY;
        return 0;
    }

    if (event->type != YAML_SCALAR_EVENT) {
        ERROR("__ConsumeCapabilities: capability must be a name, event %d in state %d",
              event->type, s->State);
        return -1;
    }

    capability = CapabilityParse((const char*)event->data.scalar.value);
    if (capability == 0) {
        ERROR("__ConsumeCapabilities: unknown driver capability: %s", event->data.scalar.value);
        return -1;
    }

    s->Driver.Capabilities |= capability;
    return 0;
}

// Hands one YAML event to the handler of the current parser state. Each
// handler moves the state on. A handler returns 0, or nonzero to stop parsing.
static int
__ConsumeEvent(
    _InOut_ struct __ParserState* s,
    _In_    yaml_event_t*         event)
{
    switch (s->State) {
        case STATE_START:
        case STATE_STREAM:
        case STATE_DOCUMENT:
        case STATE_SECTION:
        case STATE_DRIVER:
            return __ConsumeFraming(s, event);

        case STATE_DRIVERKEY:
            return __ConsumeDriverKey(s, event);

        case STATE_DRIVERTYPE:
        case STATE_TYPECLASS:
        case STATE_TYPESUBCLASS:
            return __ConsumeType(s, event);

        case STATE_DRIVERVENDORS:
        case STATE_VENDOR:
        case STATE_VENDORPRODUCT:
            return __ConsumeVendors(s, event);

        case STATE_DRIVERRESOURCES:
        case STATE_RESOURCE:
        case STATE_RESOURCETYPE:
        case STATE_RESOURCEBASE:
        case STATE_RESOURCELENGTH:
            return __ConsumeResources(s, event);

        case STATE_CONTROLLERCOMPATIBLES_LIST:
        case STATE_CONTROLLERCOMPATIBLES:
            return __ConsumeControllerCompatibles(s, event);

        case STATE_CLOCKROUTES:
        case STATE_CLOCKROUTE:
        case STATE_CLOCKROUTE_COMPATIBLE:
        case STATE_CLOCKROUTE_CLOCK:
        case STATE_CLOCKROUTE_CONTROLLERCLOCK:
            return __ConsumeClockRoutes(s, event);

        case STATE_WINDOWS:
        case STATE_WINDOW:
        case STATE_WINDOW_ADDRESS:
        case STATE_WINDOW_LENGTH:
            return __ConsumeWindows(s, event);

        case STATE_COMPATIBLES_LIST:
        case STATE_COMPATIBLES:
            return __ConsumeCompatibles(s, event);

        case STATE_ACPIIDS_LIST:
        case STATE_ACPIIDS:
            return __ConsumeAcpiIds(s, event);

        case STATE_CAPABILITIES_LIST:
        case STATE_CAPABILITIES:
            return __ConsumeCapabilities(s, event);

        case STATE_STOP:
            break;
    }
    return 0;
}

static void
__CleanupProduct(
    _In_ element_t* item,
    _In_ void*      context)
{
    _CRT_UNUSED(context);
    free(item);
}

static void
__CleanupVendor(
    _In_ element_t* item,
    _In_ void*      context)
{
    struct DriverVendor* vendor = item->value;

    _CRT_UNUSED(context);
    list_clear(&vendor->Products, __CleanupProduct, NULL);
    free(vendor);
}

static void
__CleanupResource(
    _In_ element_t* item,
    _In_ void*      context)
{
    struct DriverResource* resource = item->value;

    _CRT_UNUSED(context);
    free(resource);
}

static void
__CleanupCompatible(
    _In_ element_t* item,
    _In_ void*      context)
{
    struct DriverCompatible* compatible = item->value;

    (void)context;
    free(compatible->Name);
    free(compatible);
}

static void
__CleanupDriverConfiguration(
    _InOut_ struct DriverConfiguration* driverConfig)
{
    list_clear(&driverConfig->Compatibles, __CleanupCompatible, NULL);
    list_clear(&driverConfig->AcpiIds, __CleanupCompatible, NULL);
    list_clear(&driverConfig->Vendors, __CleanupVendor, NULL);
    list_clear(&driverConfig->Resources, __CleanupResource, NULL);
}

// Frees everything a failed parse has built: the finished lists, and the
// vendor or resource whose mapping had not ended yet.
static void
__CleanupParserState(
    _InOut_ struct __ParserState* state)
{
    __CleanupDriverConfiguration(&state->Driver);
    if (state->Vendor != NULL) {
        __CleanupVendor(&state->Vendor->ListHeader, NULL);
        state->Vendor = NULL;
    }
    if (state->Resource != NULL) {
        __CleanupResource(&state->Resource->ListHeader, NULL);
        state->Resource = NULL;
    }
}

oserr_t
DmDriverConfigParseYaml(
    _In_  const uint8_t*              yaml,
    _In_  size_t                      length,
    _Out_ struct DriverConfiguration* driverConfig)
{
    yaml_parser_t        parser;
    yaml_event_t         event;
    struct __ParserState state;
    int                  status;

    TRACE("DmDriverConfigParseYaml(length=%zu)", length);
    if (!yaml || !length || !driverConfig) {
        WARNING("DmDriverConfigParseYaml: missing input or output, length %zu", length);
        return OS_EINVALPARAMS;
    }

    memset(&state, 0, sizeof(state));
    state.State = STATE_START;
    list_construct(&state.Driver.Vendors);
    list_construct(&state.Driver.Compatibles);
    list_construct(&state.Driver.AcpiIds);
    list_construct(&state.Driver.Resources);

    status = yaml_parser_initialize(&parser);
    if (!status) {
        ERROR("DmDriverConfigParseYaml: failed to initialize YAML parser (%u)", OS_EOOM);
        return OS_EOOM;
    }
    yaml_parser_set_input_string(&parser, yaml, length);
    do {
        status = yaml_parser_parse(&parser, &event);
        if (status == 0) {
            ERROR("DmDriverConfigParseYaml: YAML parser failed in state %i at line %zu, column %zu: %s",
                  state.State, parser.problem_mark.line + 1, parser.problem_mark.column + 1,
                  parser.problem != NULL ? parser.problem : "unknown error");
            __CleanupParserState(&state);
            yaml_parser_delete(&parser);
            return OS_EUNKNOWN;
        }

        status = __ConsumeEvent(&state, &event);
        if (status) {
            ERROR("DmDriverConfigParseYaml: event %i rejected in state %i at line %zu, column %zu (%i)",
                  event.type, state.State, event.start_mark.line + 1,
                  event.start_mark.column + 1, status);
            __CleanupParserState(&state);
            yaml_event_delete(&event);
            yaml_parser_delete(&parser);
            return OS_EUNKNOWN;
        }
        yaml_event_delete(&event);
    } while (state.State != STATE_STOP);

    yaml_parser_delete(&parser);

    // Only the ACPI device bus hands register windows over (stage N4 of
    // docs/acpi-input-design.md). A driver that would get them on another
    // bus would wait for a window that never comes, so the manifest is
    // refused instead.
    if (state.Driver.RegisterWindows.Count != 0 && state.Driver.AcpiIds.count == 0) {
        ERROR("DmDriverConfigParseYaml: register-windows needs acpi-ids, only the ACPI device bus hands them over");
        __CleanupParserState(&state);
        return OS_EINVALPARAMS;
    }

    // Transfer the completed lists to the caller's configuration storage.
    memcpy(driverConfig, &state.Driver, sizeof(struct DriverConfiguration));
    TRACE("DmDriverConfigParseYaml: parsed class %u, subclass %u, capabilities 0x%x, "
          "%u compatibles, %u ACPI IDs, %u controller compatibles, %u clock routes",
          driverConfig->Class, driverConfig->Subclass, driverConfig->Capabilities,
          (uint32_t)driverConfig->Compatibles.count, (uint32_t)driverConfig->AcpiIds.count,
          driverConfig->Controller.CompatibleCount, driverConfig->Controller.ClockRouteCount);
    return OS_EOK;
}

void
DmDriverConfigDestroy(
    _In_ struct DriverConfiguration* driverConfig)
{
    if (!driverConfig) {
        return;
    }

    __CleanupDriverConfiguration(driverConfig);
    free(driverConfig);
}

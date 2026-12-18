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
 *
 * Logical interfaces and their adapter bindings.
 *
 * The table is bounded and allocated during setup. It is only changed by the
 * stack worker. Lookups return value copies, so no caller ever holds a pointer
 * into mutable configuration. The reference types are in types/ifref.h,
 * NET_MAC_SIZE in types/linkdefs.h, routes in route.h and interface addresses
 * in address.h. A received packet names the binding it arrived through in its
 * metadata (packet/packet.h), which is how NetInterfaceTableGetArrival finds
 * the interface of a packet.
 */

#ifndef __NETD_TABLES_INTERFACE_H__
#define __NETD_TABLES_INTERFACE_H__

#include "../../base/types/ifref.h"
#include "../../base/types/linkdefs.h"
#include "../../base/packet/packet.h"

/**
 * @brief The kind of a logical interface. An adapter interface represents a
 * network device and can have an adapter instance attached. A loopback
 * interface has no adapter and no hardware identity, so it is never attached.
 */
enum NetInterfaceKind {
    NET_INTERFACE_KIND_NONE = 0,
    NET_INTERFACE_KIND_ADAPTER,
    NET_INTERFACE_KIND_LOOPBACK
};

/**
 * @brief The state of the adapter attached to an interface. It is kept apart
 * from the administrative state and the carrier, because each one changes for
 * different reasons and a frame can only move when all three allow it.
 */
enum NetInterfaceAdapterState {
    NET_INTERFACE_ADAPTER_UNAVAILABLE = 0,
    NET_INTERFACE_ADAPTER_RUNNING,
    NET_INTERFACE_ADAPTER_STOPPED,
    NET_INTERFACE_ADAPTER_FAILED
};

/**
 * @brief The values a logical interface is registered with.
 */
typedef struct NetInterfaceConfig {
    enum NetInterfaceKind Kind;
    // Device and Port identify the hardware an adapter interface stands for,
    // and stay the same when its driver is replaced. They must be zero for a
    // loopback interface.
    uuid_t                Device;
    uint32_t              Port;
    // The payload MTU, without the link framing.
    uint32_t              Mtu;
    // The link address of the attached adapter.
    uint8_t               Mac[NET_MAC_SIZE];
    enum NetLinkFraming   Framing;
    // A bit mask of NET_RECEIVE_FILTER_* values.
    uint32_t              ReceiveFilters;
} NetInterfaceConfig_t;

#define NET_RECEIVE_FILTER_UNICAST   0x1
#define NET_RECEIVE_FILTER_BROADCAST 0x2
#define NET_RECEIVE_FILTER_MULTICAST 0x4

/**
 * @brief The values an adapter instance is attached with.
 */
typedef struct NetInterfaceTableAttach {
    // An identity of the adapter session that is never repeated. A replaced
    // driver gets a new InstanceId even if Device and Port stay the same,
    // which is how queued work tells the two apart.
    uint64_t InstanceId;
    // Mtu and Mac replace the values of the interface.
    uint32_t Mtu;
    uint8_t  Mac[NET_MAC_SIZE];
} NetInterfaceAttach_t;

/**
 * @brief The adapter attachment of an interface.
 */
typedef struct NetInterfaceBinding {
    // Zero while no adapter is attached. The carrier is then down and the
    // adapter state is unavailable.
    uint64_t                      InstanceId;
    // Changes on every attach and detach.
    uint64_t                      Generation;
    bool                          CarrierUp;
    enum NetInterfaceAdapterState AdapterState;
} NetInterfaceBinding_t;

/**
 * @brief A value copy of one interface entry.
 */
typedef struct NetInterface {
    // The reference that identifies the entry.
    NetInterfaceRef_t     Self;
    // The public zone of the interface, which IPv6 link-local and
    // interface-local addresses carry (RFC 4007). It is nonzero, unique and
    // never reused, so a zone that was given out once cannot name another
    // interface later.
    uint32_t              ZoneId;
    NetInterfaceConfig_t  Config;
    // The configured state.
    bool                  AdminUp;
    // The state of the attached adapter.
    NetInterfaceBinding_t Binding;
} NetInterface_t;

typedef struct NetInterfaceTable NetInterfaceTable_t;

/**
 * @brief Allocates a table that can hold at most capacity interfaces.
 *
 * @param capacity Number of interface slots. Must be nonzero.
 * @param tableOut Receives the table on success. Must be writable.
 * @return OS_EOK on success, OS_EINVALPARAMS for bad arguments or OS_EOOM
 *         if the table cannot be allocated.
 */
__EXTERN oserr_t
NetInterfaceTableCreate(
    _In_  uint32_t              capacity,
    _Out_ NetInterfaceTable_t** tableOut);

/**
 * @brief Frees a table. Any reference that is still held simply becomes stale.
 */
__EXTERN void
NetInterfaceTableDestroy(
    _In_ NetInterfaceTable_t* table);

/**
 * @brief Registers a new logical interface. It starts administratively down,
 * without carrier and without an adapter.
 *
 * @param table Table to add to.
 * @param config Values of the new interface. Mtu must be nonzero. An adapter
 *        interface needs a known Framing. A loopback interface needs a zero
 *        Device and Port, and does not use Framing or Mac.
 * @param refOut Receives the reference on success.
 * @return OS_EOK on success, OS_EINVALPARAMS for bad values, OS_EEXISTS if the
 *         device and port of an adapter interface are already registered,
 *         OS_EBUSY if the table is full or OS_EOVERFLOW if every zone has been
 *         given out. The table is unchanged on failure.
 */
__EXTERN oserr_t
NetInterfaceTableAdd(
    _In_  NetInterfaceTable_t*        table,
    _In_  const NetInterfaceConfig_t* config,
    _Out_ NetInterfaceRef_t*          refOut);

/**
 * @brief Removes a logical interface. Its reference and all copies of it become
 * stale. Callers drop the routes of the interface first.
 *
 * @return OS_EOK on success, OS_ENOENT if the reference is stale or OS_EBUSY if
 *         an adapter is still attached.
 */
__EXTERN oserr_t
NetInterfaceTableRemove(
    _In_ NetInterfaceTable_t*     table,
    _In_ const NetInterfaceRef_t* ref);

/**
 * @brief Copies the current entry of an interface.
 *
 * @return OS_EOK on success or OS_ENOENT if the reference is stale.
 */
__EXTERN oserr_t
NetInterfaceTableGet(
    _In_  NetInterfaceTable_t*     table,
    _In_  const NetInterfaceRef_t* ref,
    _Out_ NetInterface_t*          interfaceOut);

/**
 * @brief Finds the adapter interface of a device and port, whether or not an
 * adapter is attached to it.
 *
 * @return OS_EOK on success or OS_ENOENT if no such interface is registered.
 */
__EXTERN oserr_t
NetInterfaceTableFind(
    _In_  NetInterfaceTable_t* table,
    _In_  uuid_t               device,
    _In_  uint32_t             port,
    _Out_ NetInterfaceRef_t*   refOut);

/**
 * @brief Finds the interface that a zone names. Operations that carry a zone
 * resolve it once, when they are accepted, and keep the interface reference.
 *
 * @return OS_EOK on success, OS_EINVALPARAMS for a zero zone or OS_ENOENT if no
 *         interface has this zone, because it was removed or never existed.
 */
__EXTERN oserr_t
NetInterfaceTableFindZone(
    _In_  NetInterfaceTable_t* table,
    _In_  uint32_t             zoneId,
    _Out_ NetInterfaceRef_t*   refOut);

/**
 * @brief Finds the binding of one adapter instance. The instance must be the
 * one attached now, so a frame from a replaced driver is never attributed to its
 * successor.
 *
 * @return OS_EOK on success or OS_ENOENT if no interface has this instance
 *         attached.
 */
__EXTERN oserr_t
NetInterfaceTableFindBinding(
    _In_  NetInterfaceTable_t* table,
    _In_  uuid_t               device,
    _In_  uint32_t             port,
    _In_  uint64_t             instanceId,
    _Out_ NetBindingRef_t*     bindingOut);

/**
 * @brief Gets the binding that an interface has now.
 *
 * @return OS_EOK on success, OS_ENOENT if the reference is stale or
 *         OS_ENOTCONNECTED if no adapter is attached.
 */
__EXTERN oserr_t
NetInterfaceTableGetBinding(
    _In_  NetInterfaceTable_t*     table,
    _In_  const NetInterfaceRef_t* ref,
    _Out_ NetBindingRef_t*         bindingOut);

/**
 * @brief Finds the interface that a received packet arrived on, for a protocol
 * that is about to act on the packet. The packet names the binding it was
 * received through. That binding must still be the one the interface has, so
 * a packet from an adapter that was detached or replaced is not accepted. The
 * interface must also be usable now (see NetInterfaceIsUsable).
 *
 * @param packets Packet context that the packet belongs to.
 * @param packet Received packet. It is only read.
 * @param interfaceOut Receives a copy of the interface entry on success.
 * @return OS_EOK on success, the error of the packet layer if the packet cannot
 *         be read (it is logged here), OS_ENOENT if the interface was removed,
 *         or OS_ENOTCONNECTED if the interface has another binding by now or
 *         is not usable.
 */
__EXTERN oserr_t
NetInterfaceTableGetArrival(
    _In_  NetInterfaceTable_t*  table,
    _In_  NetPacketContext_t*   packets,
    _In_  const NetPacketRef_t* packet,
    _Out_ NetInterface_t*       interfaceOut);

/**
 * @brief Attaches an adapter instance to an adapter interface. The interface
 * takes the MTU and link address of the adapter, starts without carrier and with
 * an unavailable adapter state, and keeps its administrative state.
 *
 * @return OS_EOK on success, OS_ENOENT if the reference is stale,
 *         OS_EINVALPARAMS for bad values or a loopback interface, OS_EBUSY if
 *         an adapter is attached already (detach it first) or OS_EEXISTS if the
 *         instance is attached to another interface. Unchanged on failure.
 */
__EXTERN oserr_t
NetInterfaceTableAttach(
    _In_  NetInterfaceTable_t*      table,
    _In_  const NetInterfaceRef_t*  ref,
    _In_  const NetInterfaceAttach_t* attach,
    _Out_ NetBindingRef_t*          bindingOut);

/**
 * @brief Detaches the adapter of an interface. The binding reference and all
 * copies of it become stale. The configuration of the interface stays, and the
 * carrier goes down.
 *
 * @return OS_EOK on success, OS_ENOENT if the reference is stale or
 *         OS_ENOTCONNECTED if no adapter is attached.
 */
__EXTERN oserr_t
NetInterfaceTableDetach(
    _In_ NetInterfaceTable_t*     table,
    _In_ const NetInterfaceRef_t* ref);

/**
 * @brief Updates the administrative state of an interface. Returns OS_EOK on
 * success or OS_ENOENT if the reference is stale.
 */
__EXTERN oserr_t
NetInterfaceTableSetAdminState(
    _In_ NetInterfaceTable_t*     table,
    _In_ const NetInterfaceRef_t* ref,
    _In_ bool                     adminUp);

/**
 * @brief Updates the state of the attached adapter. Returns OS_EOK on success
 * or OS_ENOENT if the binding is stale.
 */
__EXTERN oserr_t
NetInterfaceTableSetAdapterState(
    _In_ NetInterfaceTable_t*          table,
    _In_ const NetBindingRef_t*        binding,
    _In_ enum NetInterfaceAdapterState state);

/**
 * @brief Updates the carrier state of the attached adapter. Returns OS_EOK on
 * success or OS_ENOENT if the binding is stale.
 */
__EXTERN oserr_t
NetInterfaceTableSetCarrier(
    _In_ NetInterfaceTable_t*   table,
    _In_ const NetBindingRef_t* binding,
    _In_ bool                   carrierUp);

/**
 * @brief Updates the effective MTU. Returns OS_EINVALPARAMS for a zero MTU or
 * OS_ENOENT if the reference is stale.
 */
__EXTERN oserr_t
NetInterfaceTableSetMtu(
    _In_ NetInterfaceTable_t*     table,
    _In_ const NetInterfaceRef_t* ref,
    _In_ uint32_t                 mtu);

/**
 * @return The generation of the table. It changes on every add, remove, attach,
 *         detach and state change of an interface.
 */
__EXTERN uint64_t
NetInterfaceTableGetGeneration(
    _In_ NetInterfaceTable_t* table);

/**
 * @return The number of interface slots in the table, or 0 if table is NULL.
 */
__EXTERN uint32_t
NetInterfaceTableGetCapacity(
    _In_ const NetInterfaceTable_t* table);

/**
 * @return true if frames can currently move through the interface. A loopback
 *         interface needs the administrative state. An adapter interface also
 *         needs an attached adapter that is running and has carrier.
 */
static inline bool
NetInterfaceIsUsable(
    _In_ const NetInterface_t* entry)
{
    if (entry->Config.Kind == NET_INTERFACE_KIND_LOOPBACK) {
        return entry->AdminUp;
    }
    return entry->AdminUp &&
           entry->Binding.InstanceId != 0 &&
           entry->Binding.CarrierUp &&
           entry->Binding.AdapterState == NET_INTERFACE_ADAPTER_RUNNING;
}

/**
 * @return true if the entry still has the adapter binding that the reference
 *         names. A detach and a later attach gives a different generation.
 */
static inline bool
NetInterfaceHasBinding(
    _In_ const NetInterface_t*  entry,
    _In_ const NetBindingRef_t* binding)
{
    return entry->Binding.InstanceId != 0 &&
           NetInterfaceRefEquals(&entry->Self, &binding->Interface) &&
           entry->Binding.Generation == binding->Generation;
}

#endif //!__NETD_TABLES_INTERFACE_H__

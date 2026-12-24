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
 * Public netd adapter registry, hooks, and packet APIs.
 * 
 * netd keeps a table of every network adapter port it has discovered. The stack
 * worker handles all communication with the drivers and most state changes. It
 * reads their messages in NetworkAdapterRegistryRunMessage and sends requests in
 * NetworkAdapterRegistryEndPass. While it runs one of the two it is called the
 * registry worker here. The other functions take the registry lock, record what
 * the caller wants, mark the port as changed, and wake the worker. See
 * docs/threading.md for the threads that call in and for the hooks.
 *
 * Each session gets a unique, non-repeating instance ID when its driver
 * attaches. Passing that instance ID to packet calls prevents an operation
 * meant for an old driver from hitting a newer driver on the same device and
 * port. The ID also names the port after its session has ended. A port that
 * was closed, or whose driver is being replaced, keeps the ID of its last
 * session until the next driver attaches and gets a new one. If the port goes
 * away before that, the Removed hook reports the ID that was kept.
 *
 * A session that fails, or whose driver reports a fault, is closed. The same
 * driver then gets a new session after a delay. That session has a new instance
 * ID, just as after a driver replacement.
 */

#ifndef __NETD_ADAPTER_REGISTRY_H__
#define __NETD_ADAPTER_REGISTRY_H__

#include "../session/session.h"

// Maximum number of adapter ports the registry can hold at once. Each port with
// a session has one descriptor in the event set of the worker.
#define NET_ADAPTER_LIMIT 16

// The most driver messages one pass of the stack worker reads, over all ports.
#define NET_ADAPTER_MESSAGE_QUOTA 16

/** 
 * @brief Hooks installed by the network stack to receive adapter events. The
 * registry calls them on its consumer.
 *
 * Every hook runs with the registry lock held, so two hooks never run at the
 * same time. The thread is not fixed. Most hooks are called from the registry
 * worker, but NetworkAdapterRegistryRemove reports Removed on the thread of its
 * caller, and NetworkAdapterRegistrySetHooks replays State, Link and Removed on
 * the thread that installs the hooks. docs/threading.md lists every caller.
 * Hooks must never block or call back into NetworkAdapterRegistry* functions.
 * The registry lock is not recursive, so such a call would wait for itself
 * forever.
 *
 * ReceivePacket lets the consumer keep the packet after returning, until it
 * calls NetworkAdapterRegistryRxRelease. Every hook gets Context first, then
 * device, port, and a non-repeating instance ID so events from a replaced
 * driver are never confused with its replacement.
 */
typedef struct NetworkAdapterRegistryHooks {
    // Passed unchanged to every hook. The registry never reads it.
    void* Context;

    /**
     * @brief Report the outcome of a transmit request once hardware finishes
     * reading it, or when it is rejected or cancelled.
     */
    void (*Transmitted)(void* context, uuid_t device, uint32_t port, uint64_t instance, uint64_t cookie,
                        oserr_t status);

    /**
     * @brief Report a newer link status change (carrier, speed, or duplex).
     */
    void (*Link)(void* context, uuid_t device, uint32_t port, uint64_t instance,
                 const struct ctt_netadapter_link* link);

    /**
     * @brief Report a state change together with the session's instance ID.
     *
     * The State hook for a new instance is always called before any packet
     * hook for that instance. Terminal states (closed, failed, or quarantined)
     * mean the instance is shutting down or stuck. Installing hooks also
     * triggers an immediate state report for every adapter already present,
     * followed by its link if the driver has reported one.
     */
    void (*State)(void* context, uuid_t device, uint32_t port, uint64_t instance,
                  const NetAdapterStatus_t* status);
    
    /**
     * @brief Report that a port is gone, because its device was removed, a
     * replacement driver has fewer ports, or its driver says that it has no such
     * device. A driver replacement or restart keeps the port and is not reported
     * here.
     *
     * Each instance is reported once, also when the removal of its device
     * arrives more than once. Installing hooks repeats the report for a
     * removed port whose session is still closing. In that replay Removed
     * comes after the State and Link of the port, as the last report about it.
     * The session can still report State and Transmitted while it closes.
     */
    void (*Removed)(void* context, uuid_t device, uint32_t port, uint64_t instance);
    
    /**
     * @brief Offer a received packet for the consumer to keep and release later.
     * Return true after storing the packet in a bounded consumer queue. Return
     * false to decline it. The adapter then drops the frame, counts it in
     * RxDropped, and gives its buffer back to the driver. When this hook is
     * unset, every received frame is dropped that way.
     * Never call back into NetworkAdapterRegistry* from here.
     */
    bool (*ReceivePacket)(void* context, uuid_t device, uint32_t port, uint64_t instance,
                          const NetAdapterRxPacket_t* packet);
} NetworkAdapterRegistryHooks_t;

/** 
 * @brief Initialize the global adapter registry. The runtime calls this once,
 * before the stack worker starts. Both descriptors must stay open until netd
 * exits, because the ports use them for as long as they exist.
 *
 * The Gracht client of each port is in eventSet while the port has a session.
 * Only NetworkAdapterRegistryEndPass adds and removes clients, so the set never
 * changes while the worker waits on it.
 *
 * @param eventSet I/O set descriptor that the stack worker waits on.
 * @param wake Reset event in that set. The registry signals it when a call
 *             leaves work for the worker.
 * @return OS_EOK on success, OS_EEXISTS if already initialized, or
 *         OS_EINVALPARAMS if a descriptor is not valid.
 */
__EXTERN oserr_t
NetworkAdapterRegistryInitialize(
    _In_ int eventSet,
    _In_ int wake);

/**
 * @brief Tells if a driver message waits for one of the ports. The ports take
 * turns: the search starts behind the port whose message was read last. Takes no
 * registry lock and makes no system call. Only the stack worker may call it.
 *
 * @return true if NetworkAdapterRegistryRunMessage has a message to read.
 */
__EXTERN bool
NetworkAdapterRegistryHasMessage(void);

/**
 * @brief Read the driver message that NetworkAdapterRegistryHasMessage found, and
 * hand it to the session of its port. Does nothing if it found none. The requests
 * that follow from the message are sent by NetworkAdapterRegistryEndPass. Hooks run
 * inside this call. One message can report up to NET_ADAPTER_BATCH_MAX received
 * frames. Only the stack worker may call it, and never from a hook.
 *
 * @param now Current monotonic time in nanoseconds.
 */
__EXTERN void
NetworkAdapterRegistryRunMessage(
    _In_ uint64_t now);

/**
 * @brief Finish a pass for the drivers. Every port that changed since its last
 * visit, or whose deadline has come, is visited: a waiting driver is attached, the
 * next requests are sent and the state of the port is advanced. A port with a
 * session is visited at least once per second. Hooks run inside this call. Only
 * the stack worker may call it, after each pass and never from a hook.
 *
 * @param now Current monotonic time in nanoseconds.
 */
__EXTERN void
NetworkAdapterRegistryEndPass(
    _In_ uint64_t now);

/**
 * @brief Give the earliest time at which NetworkAdapterRegistryEndPass has work
 * without a driver message or a call. The worker must not sleep longer than that.
 * Takes no lock. Only the stack worker may call this, after
 * NetworkAdapterRegistryEndPass. A call of another thread that comes later wakes
 * the worker.
 *
 * @return Monotonic time in nanoseconds. A time that has passed means there is
 *         work now. NET_ADAPTER_DEADLINE_NONE means that every port only waits
 *         for events.
 */
__EXTERN uint64_t
NetworkAdapterRegistryNextDeadline(void);

/**
 * @brief Register a newly discovered network adapter device and its driver.
 * Port 0 is queued first, and any extra ports on the device are registered once
 * the driver reports its port count.
 * @param device UUID of the discovered network device.
 * @param driver UUID of the driver managing the device.
 */
__EXTERN void
NetworkAdapterRegistryDiscover(
    _In_ uuid_t device,
    _In_ uuid_t driver);

/**
 * @brief Remove a network adapter device that can no longer be used.
 * Call this only when the driver of the device has ended or the device is gone,
 * and its DMA has ended. The device_update event of deviced says both.
 *
 * Any driver waiting to attach to this device is dropped right away. Each port
 * is reported as removed and its session closes at once, also a quarantined
 * one. The shared memory is freed then, or once the consumer has returned the
 * last packet it holds. Hooks run on the thread of the caller, for each port in
 * this order: Removed, Transmitted with OS_ECANCELLED for every frame without a
 * result, and State with CLOSED.
 * @param device UUID of the device being removed.
 */
__EXTERN void
NetworkAdapterRegistryRemove(
    _In_ uuid_t device);

/**
 * @brief Install or clear the consumer hooks for all adapters.
 * The struct is copied under the registry lock, so the caller can pass a stack
 * variable. Passing null clears all hooks. Any context or data used by the
 * hooks must stay valid while they remain installed. Installing replays the
 * State, Link and Removed reports of every port that has a session, see
 * NetworkAdapterRegistryHooks_t.
 * @param hooks Hook table to install, or null to clear.
 */
__EXTERN void
NetworkAdapterRegistrySetHooks(
    _In_Opt_ const NetworkAdapterRegistryHooks_t* hooks);

/**
 * @brief How long callers waited for the registry lock, and how long the
 * registry worker held it. The consumer (the stack worker) takes the same lock
 * for every transmit acquire, submit, cancel and receive release, so the wait
 * adds to the time of whatever stack work item made the call. Times are
 * monotonic nanoseconds. A zero time means the clock is not available.
 *
 * Taken counts every time a caller other than the registry worker took the
 * lock. Contended is how many of those found the lock taken and had to wait,
 * and the two Wait fields are the total and the longest of those waits. Worker
 * sections are the stretches in which the worker held the lock to visit a port at
 * the end of a pass. A pass adds one section for each port it visits, and one
 * section is bounded by the work of one port. The worker also takes the lock for
 * each driver message it reads. These are not counted here, because they are work
 * items of the pass, whose time the stack measures.
 */
typedef struct NetworkAdapterRegistryLockStats {
    uint64_t Taken;
    uint64_t Contended;
    uint64_t WaitTotalNanoseconds;
    uint64_t WaitMaxNanoseconds;
    uint64_t WorkerSections;
    uint64_t WorkerHoldTotalNanoseconds;
    uint64_t WorkerHoldMaxNanoseconds;
} NetworkAdapterRegistryLockStats_t;

/**
 * @brief Copies the lock statistics. Counters only grow, so a caller that wants
 * the values for an interval keeps the previous copy and subtracts.
 */
__EXTERN void
NetworkAdapterRegistryGetLockStats(
    _Out_ NetworkAdapterRegistryLockStats_t* statsOut);

/**
 * @brief Reserve a TX slot so the caller can write a frame directly into shared
 * memory without copying it first.
 *
 * The caller can fill Data without holding any netd lock. Only the caller may
 * write to Data until the packet is passed to NetworkAdapterRegistryTxSubmit or
 * NetworkAdapterRegistryTxCancel. Because these functions take the registry
 * lock, never call them from an adapter callback. If another thread writes to
 * the packet, synchronize that handoff yourself.
 *
 * If the adapter closes while you are building the frame, the buffer memory
 * stays valid, though submitting will fail. Every acquired packet must end in
 * either Submit or Cancel. Holding an unsubmitted packet keeps the port's pools
 * alive and blocks a replacement driver from attaching.
 *
 * @param device Network device UUID.
 * @param port Port index on the device.
 * @param instance Session instance ID. A stale instance returns OS_ENOENT.
 * @param packetOut Output packet handle. Cleared on failure.
 * @return OS_EOK on success, OS_EBUSY if the session is out of TX slots,
 *         OS_ENOENT if no session with this instance exists, OS_ENOTCONNECTED
 *         if TX is stopped, or OS_EINVALPARAMS if packetOut is null.
 */
__EXTERN oserr_t
NetworkAdapterRegistryTxAcquire(
    _In_ uuid_t                 device,
    _In_ uint32_t               port,
    _In_ uint64_t               instance,
    _Out_ NetAdapterTxPacket_t* packetOut);

/**
 * @brief Submit a packet from NetworkAdapterRegistryTxAcquire for transmission
 * without copying its data.
 *
 * On failure, the caller still holds packet and must retry or cancel it. On
 * success, packet is cleared and Transmitted later reports the outcome with
 * cookie.
 *
 * @param device Network device UUID.
 * @param port Port index on the device.
 * @param instance Session instance ID. A stale instance returns OS_ENOENT.
 * @param packet Acquired TX packet handle. Cleared on success.
 * @param length Total frame length in bytes, including the Ethernet header.
 * @param cookie Caller value passed back to Transmitted on completion.
 * @return OS_EOK on success, OS_ENOENT if no matching instance or valid handle
 *         exists, OS_ENOTCONNECTED if the run ended or link dropped, or
 *         OS_EINVALPARAMS for invalid arguments or frame length.
 */
__EXTERN oserr_t
NetworkAdapterRegistryTxSubmit(
    _In_ uuid_t                   device,
    _In_ uint32_t                 port,
    _In_ uint64_t                 instance,
    _InOut_ NetAdapterTxPacket_t* packet,
    _In_ uint32_t                 length,
    _In_ uint64_t                 cookie);

/**
 * @brief Cancel a packet from NetworkAdapterRegistryTxAcquire without sending
 * it. Still succeeds after the adapter closes or is removed, because the
 * registry keeps the port entry alive until every held packet is returned.
 * Cancelling clears packet and triggers no Transmitted callback.
 *
 * @param device Network device UUID.
 * @param port Port index on the device.
 * @param instance Session instance ID. A stale instance returns OS_ENOENT.
 * @param packet Acquired TX packet handle. Cleared on success.
 * @return OS_EOK on success, OS_ENOENT if no matching instance or valid handle
 *         exists, or OS_EINVALPARAMS for invalid arguments.
 */
__EXTERN oserr_t
NetworkAdapterRegistryTxCancel(
    _In_ uuid_t                   device,
    _In_ uint32_t                 port,
    _In_ uint64_t                 instance,
    _InOut_ NetAdapterTxPacket_t* packet
);

/**
 * @brief Release an RX packet that the consumer kept by returning true from
 * ReceivePacket.
 *
 * Call this from any consumer thread once it finishes reading Data, outside
 * adapter callbacks. Releasing wakes the worker so the freed receive buffer can
 * go back to the driver. A kept packet stays readable even if the adapter stops
 * or closes, though holding it delays freeing the port's memory or attaching a
 * new driver. Do not copy the packet handle or release it twice, and never read
 * Data after releasing. On success, packet is cleared.
 *
 * @param device Network device UUID.
 * @param port Port index on the device.
 * @param instance Session instance ID. A stale instance returns OS_ENOENT.
 * @param packet Accepted RX packet handle. Cleared on success.
 * @return OS_EOK on success, OS_ENOENT if stale or already released, or an
 *         OS error code.
 */
__EXTERN oserr_t
NetworkAdapterRegistryRxRelease(
    _In_ uuid_t                   device,
    _In_ uint32_t                 port,
    _In_ uint64_t                 instance,
    _InOut_ NetAdapterRxPacket_t* packet);

/**
 * @brief Read the port's cached state and queue a background counter refresh.
 * Returns immediately with cached data. Fresh hardware counters appear in a
 * later snapshot once the worker polls the driver. If a port was discovered but
 * its adapter object has not been created yet, snapshot reports NET_ADAPTER_INFO
 * with all other fields zeroed.
 *
 * @param device Network device UUID.
 * @param port Port index on the device.
 * @param snapshotOut Output snapshot struct.
 * @return OS_EOK on success, OS_ENOENT if the port is unknown, or an OS error.
 */
__EXTERN oserr_t
NetworkAdapterRegistrySnapshot(
    _In_ uuid_t                 device,
    _In_ uint32_t               port,
    _Out_ NetAdapterSnapshot_t* snapshotOut);

/**
 * @brief Start or stop a network adapter port.
 * Stopping runs in the background so packets already sent to the driver can
 * finish before the adapter enters NET_ADAPTER_STOPPED.
 *
 * @param device Network device UUID.
 * @param port Port index on the device.
 * @param start true to start a stopped port, false to stop an active one.
 * @return OS_EOK on success, OS_EBUSY if the port is still attaching or cannot
 *         start in its current state, or OS_ENOENT if the port is unknown.
 */
__EXTERN oserr_t
NetworkAdapterRegistrySetRunning(
    _In_ uuid_t   device,
    _In_ uint32_t port,
    _In_ bool     start);

/**
 * @brief Begin closing a port in the background.
 * Poll NetworkAdapterRegistrySnapshot to see when the state reaches
 * NET_ADAPTER_CLOSED. Shared memory is only freed once the driver confirms it
 * stopped using it. If that reply never arrives, the port enters
 * NET_ADAPTER_QUARANTINED and keeps its buffers allocated so the device cannot
 * corrupt freed memory.
 *
 * @param device Network device UUID.
 * @param port Port index on the device.
 * @return OS_EOK if close started, OS_ENOENT if the port is unknown, or an OS error.
 */
__EXTERN oserr_t
NetworkAdapterRegistryClose(
    _In_ uuid_t   device,
    _In_ uint32_t port);

#ifdef VALI_NET_ADAPTER_TESTS
/**
 * @brief Register a fake or test driver on port 0 for IPC integration tests.
 * @param device Test device UUID.
 * @param driver Test driver UUID.
 * @return OS_EOK if registered, or an OS error code.
 */
__EXTERN oserr_t
NetworkAdapterRegistryTestAttach(
    _In_ uuid_t device,
    _In_ uuid_t driver);

/**
 * @brief Entry point for the built-in netadapter IPC test suite.
 */
void
NetworkAdapterRegistryRunIpcTests(void);
#endif

#ifdef VALI_VIRTIO_NET_TESTS
/**
 * @brief Find the first attached virtual network adapter for Virtio tests.
 * @param deviceOut Receives the matching device UUID.
 * @return OS_EOK if found, OS_ENOENT if none, or OS_EINVALPARAMS for null input.
 */
__EXTERN oserr_t
NetworkAdapterRegistryTestFindVirtual(
    _Out_ uuid_t* deviceOut);

/**
 * @brief Entry point for the built-in Virtio hardware acceptance tests.
 */
void
NetworkAdapterRegistryRunVirtioTests(void);
#endif
#endif

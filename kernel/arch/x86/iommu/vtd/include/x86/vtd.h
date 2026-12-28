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
 * Intel VT-d unit interface (docs/iommu-patch-5b.md, D2 and D3).
 * A VT-d unit is an IOMMU: it sits between PCI devices and memory and
 * translates the addresses that devices use for DMA through page tables that
 * the kernel writes. This header has the calls that create, start, poll, stop
 * and destroy one unit, the call that names the devices that firmware still
 * uses, and the call that reads what firmware left running in the unit and what
 * it can do.
 * The x86 unit list (../units.c) makes these calls, in builds with
 * VALI_X86_IOMMU.
 *
 * Built for AMD64 only (docs/iommu-patch-5a.md, C6).
 */

#ifndef __VTD_H__
#define __VTD_H__

#include <dma/iommu/backend.h>
#include <os/osdefs.h>

DECL_STRUCT(VTDUnit);

// The most functions that VTDUnitSetPassThrough takes for one unit. A laptop has
// two of them (the graphics and a USB controller). The line that names them all
// must also fit in one log message.
#define VTD_MAX_PASS_THROUGH 16U

/**
 * @brief What the firmware says about one VT-d unit.
 *
 * The code that starts units fills this from the unit's entry in the DMAR
 * table (X86DmarUnit_t) and from the table header. This backend does not read
 * the DMAR table itself.
 *
 * RegisterBase and RegisterLength give the physical register window in bytes.
 * Segment is the PCI segment whose devices the unit serves.
 * HostAddressWidth is the number of physical address bits that DMA can reach
 * on the machine (12 to 64), from the DMAR table header. Every table and
 * buffer the unit reads must lie below that limit.
 */
typedef struct VTDDescription {
    uint64_t RegisterBase;
    uint64_t RegisterLength;
    uint16_t Segment;
    uint8_t  HostAddressWidth;
} VTDDescription_t;

// What firmware left running in a VT-d unit.
enum VTDFirmwareState {
    VTDFirmwareIdle,        // Nothing is on. The unit may be started.
    VTDFirmwareInUse,       // The queue, interrupt remapping or the
                            // protected memory regions are on.
                            // Translation is off.
    VTDFirmwareTranslating  // Translation is on.
};

/**
 * @brief What VTDReadFirmwareState found in the registers of one VT-d unit.
 *
 * State sums up what firmware left running, for the decision whether the unit
 * may be started. The other fields are for the log. GlobalStatus, Capability
 * and ExtendedCapability hold the registers as they were read.
 *
 * Left on by firmware: TranslationOn, QueueOn (the invalidation queue),
 * RemappingOn (interrupt remapping) and ProtectedMemoryOn (the regions that
 * the unit keeps all DMA away from). Several can be on together.
 *
 * What the unit can do: HasQueue, Walks3Levels and Walks4Levels (page tables of
 * that depth), NeedsBufferFlush (software must flush the unit's write buffer
 * after it changes a table), PassesThrough (it can let the DMA of a single
 * device through untranslated), DrainsReads and DrainsWrites (an invalidation
 * can wait for the reads or writes that are still running). These fields are
 * only valid while CapabilitiesValid is true. It is false when both capability
 * registers read as all ones, which no real unit reports.
 */
typedef struct VTDFirmwareReport {
    enum VTDFirmwareState State;
    uint32_t              GlobalStatus;
    uint64_t              Capability;
    uint64_t              ExtendedCapability;
    bool                  TranslationOn;
    bool                  QueueOn;
    bool                  RemappingOn;
    bool                  ProtectedMemoryOn;
    bool                  CapabilitiesValid;
    bool                  HasQueue;
    bool                  Walks3Levels;
    bool                  Walks4Levels;
    bool                  NeedsBufferFlush;
    bool                  PassesThrough;
    bool                  DrainsReads;
    bool                  DrainsWrites;
} VTDFirmwareReport_t;

/**
 * @brief Reads what firmware left running in a VT-d unit and what the unit
 * can do.
 *
 * Maps the register window and reads the global status register, the protected
 * memory enable register and the two capability registers. It writes no
 * register, so it can be called for any unit of the DMAR table, also for one
 * that VTDUnitCreate refuses. It refuses no unit for a missing ability, as
 * VTDUnitCreate does that.
 * Call it before the kernel starts the unit. Afterwards the registers show
 * what the kernel turned on.
 *
 * The register mapping stays in place for as long as the kernel runs (see
 * X86MapDevice). VTDUnitCreate maps the window again, so call this once for
 * each unit.
 *
 * @param description Firmware description of the unit.
 * @param reportOut   Receives the report on success. Unchanged on failure.
 * @return OS_EOK on success, OS_EINVALPARAMS for NULL arguments or a register
 *         window or address width that can't be right, OS_EOOM if the window
 *         could not be mapped, or OS_ENOTSUPPORTED if the global status
 *         register reads as all ones, which means that no unit answers. Every
 *         failure is logged.
 */
KERNELABI oserr_t KERNELAPI
VTDReadFirmwareState(
    _In_  const VTDDescription_t* description,
    _Out_ VTDFirmwareReport_t*    reportOut);

/**
 * @brief Probes a VT-d unit and creates its software record.
 *
 * Maps the register window and reads the version, capability, extended
 * capability and global status registers. It writes no register and takes no
 * memory that the unit can see. The unit is refused, with one error line that
 * names the reason, when:
 * - it has no invalidation queue,
 * - it can walk neither 3 level (39-bit) nor 4 level (48-bit) tables,
 * - it needs write buffer flushes after table changes,
 * - its fault recording registers lie outside the register window,
 * - it does not read its tables through the CPU caches and the CPU has no
 *   clflush and mfence instructions,
 * - its capability registers read as all ones, or report a domain count that
 *   is not valid.
 * A unit that can walk both table depths gets 4 level tables.
 *
 * Firmware may have left the unit running. Create does not check that.
 * VTDReadFirmwareState tells it before the unit is created, and VTDUnitStart
 * refuses such a unit.
 *
 * Pass *unitOut as NULL. On failure, *unitOut stays NULL. The register mapping
 * stays in place for as long as the kernel runs (see X86MapDevice).
 *
 * @param description Firmware description of the unit.
 * @param unitOut     Receives the created unit on success.
 * @return OS_EOK on success, OS_EINVALPARAMS for NULL arguments or a register
 *         window or address width that can't be right, OS_EBUSY if *unitOut
 *         is not NULL, OS_ENOTSUPPORTED if the unit lacks something the
 *         backend needs, OS_EOOM on allocation or mapping failure, or an
 *         error from creating the generic DMA unit.
 */
KERNELABI oserr_t KERNELAPI
VTDUnitCreate(
    _In_    const VTDDescription_t* description,
    _InOut_ VTDUnit_t**             unitOut);

/**
 * @brief Names the functions that keep untranslated DMA until their first connect.
 *
 * A started unit refuses every device that has no address space yet. A function
 * that firmware still uses would fail in that time, for example a display that
 * reads its picture from memory. The functions given here are passed through
 * instead: from the start of the unit until their address space is connected, a
 * device address is the physical address. Until then the unit does not confine
 * them (docs/iommu-passthrough-until-connect.md).
 *
 * The first connect of a function ends this for good. After a disconnect it is
 * refused like any other function. A function that is never connected stays
 * passed through for as long as the unit translates.
 *
 * Call this at most once, after VTDUnitCreate and before VTDUnitStart. It writes
 * no register. It takes one domain ID of the unit, which no address space gets.
 * A unit without a list takes none.
 *
 * On every failure the unit is unchanged. It can still be started, and it then
 * refuses these functions until they are connected.
 *
 * @param unit         Unit returned by VTDUnitCreate.
 * @param requesterIDs PCI requester IDs (bus in bits 15:8, device and function in
 *                     bits 7:0). Must hold count IDs, each of them once.
 * @param count        Number of requester IDs, 1 to VTD_MAX_PASS_THROUGH.
 * @return OS_EOK on success. OS_EINVALPARAMS for a NULL pointer, a count that is
 *         out of range or an ID that is listed twice. OS_EBUSY if the unit
 *         already has a list or was started. OS_ENOTSUPPORTED if the unit can't
 *         pass a device through. One warning names the unit and the functions
 *         then.
 */
KERNELABI oserr_t KERNELAPI
VTDUnitSetPassThrough(
    _In_ VTDUnit_t*      unit,
    _In_ const uint16_t* requesterIDs,
    _In_ uint32_t        count);

/**
 * @brief Takes the unit's table memory and turns translation on.
 *
 * Refuses a unit that firmware left with translation, the invalidation queue
 * or interrupt remapping on, without writing a register. Otherwise it takes
 * the 2 MiB table memory pool and writes the tables. The root table is empty, so
 * every device is blocked once translation is on. Only the functions of
 * VTDUnitSetPassThrough get an entry, and one warning names them. Then, within
 * one 100 ms time budget, the start:
 * 1. Masks the fault interrupt and clears old fault records.
 * 2. Turns the invalidation queue on.
 * 3. Gives the unit the address of the root table.
 * 4. Drops everything the unit cached about devices and translations.
 * 5. Turns translation on.
 * Stop all DMA through this unit before calling this. Only the functions of
 * VTDUnitSetPassThrough may go on, as their DMA is the same before and after.
 *
 * Calling this again on a healthy started unit succeeds at once. A call from
 * another thread while the start runs returns OS_EBUSY. If the start fails,
 * the error line names the step, and memory the unit may have seen stays
 * with the unit until VTDUnitDestroy. Translation stays off. The one
 * exception is a timeout of the last step, after which the unit may still
 * turn translation on late. VTDUnitDestroy turns it off again.
 *
 * @param unit Unit returned by VTDUnitCreate.
 * @return OS_EOK on success, OS_EINVALPARAMS if unit is NULL, OS_EBUSY if a
 *         start or teardown is already running, OS_ECANCELLED if an earlier
 *         start failed or the unit has failed, OS_ENOTSUPPORTED if firmware
 *         left the unit running, OS_ETIMEOUT if the unit did not answer within
 *         the time budget, or an error from the table memory pool.
 */
KERNELABI oserr_t KERNELAPI
VTDUnitStart(
    _In_ VTDUnit_t* unit);

/**
 * @brief Returns the generic DMA unit that belongs to this VT-d unit.
 *
 * The DMA layer creates address spaces and mappings through it. Never destroy
 * the returned unit directly. VTDUnitDestroy does that.
 *
 * @param unit VT-d unit, or NULL.
 * @return The generic DMA unit, or NULL if unit is NULL.
 */
KERNELAPI DMAIOMMUUnit_t* KERNELABI
VTDUnitGetBackend(
    _In_ VTDUnit_t* unit);

/**
 * @brief Reads the unit's fault records and the queue error bits.
 *
 * The fault interrupt stays masked, so the kernel polls in thread context
 * (docs/iommu-patch-5b.md, D9). Call without the unit mutex held. Poll takes
 * it and releases it again.
 *
 * The unit writes a fault record for each device access it refuses, into one
 * of its fault recording registers. Poll starts at the record that the fault
 * status register names (FRI) and looks at every record once, with wrap. It
 * copies each record that holds a fault and then frees it. Each record
 * becomes one DMAIOMMUFault_t with the requester ID, the page of the device
 * address (the unit does not report the byte offset), the direction, and the
 * fault reason as Code:
 * - Reason 1 or 2, root or context entry not present: NoRoute.
 * - Reason 4, address above the width of the walk: AddressRange.
 * - Reason 5 or 6, write or read refused by the page table: NoMapping when
 *   the address space of the requester has no leaf for the page at the time
 *   of the poll, Permission when it has one. A requester that no address
 *   space holds any more gives NoMapping.
 * - Any other reason: Other, logged as an error, because those reasons mean a
 *   table the kernel wrote is malformed.
 * Poll does not log device faults. The unit stays healthy.
 *
 * When every record was in use, the unit drops new faults and sets the
 * overflow bit (PFO). Poll clears the bit and writes one
 * DMAIOMMUFaultReportsLost record first. A queue error (IQE, ICE or ITE)
 * fails the unit permanently, as in VTDQueueCheck. The records are still
 * read and written to faults.
 *
 * Before the start masked the fault interrupt and cleared the records that
 * firmware left, Poll reads no register.
 *
 * One call writes at most capacity records. Records that do not fit stay in
 * their registers for the next call. A caller that receives capacity records
 * should poll again. After Poll returns, pass each record to
 * DMAManagerReportFault. Poll never calls it, because that function takes
 * manager locks that must not be taken under the unit mutex.
 *
 * @param unit     VT-d unit to poll.
 * @param faults   Receives up to capacity fault records.
 * @param capacity Number of records faults can hold. Must be at least 1.
 * @param countOut Receives the number of records written. Set on every
 *                 return when it is not NULL.
 * @return OS_EOK while the unit is healthy, also when records were written.
 *         OS_EINVALPARAMS if unit, faults or countOut is NULL or capacity is 0.
 *         OS_EBUSY if the unit has not started, is being destroyed, or failed
 *         to start. After a failed start, records are still read and may be
 *         written. OS_ECANCELLED once the unit has failed. Records written in
 *         the same call stay valid with every status.
 */
KERNELABI oserr_t KERNELAPI
VTDUnitPoll(
    _In_  VTDUnit_t*       unit,
    _Out_ DMAIOMMUFault_t* faults,
    _In_  uint32_t         capacity,
    _Out_ uint32_t*        countOut);

/**
 * @brief Turns translation off right before the machine powers off or resets.
 *
 * Firmware that runs after a reset does not expect a unit that refuses its
 * DMA. Two 32-bit registers of the unit are used. The global status register
 * shows which functions of the unit are on, and the global command register
 * turns them on and off. When the status register shows that translation is
 * off, nothing is written. Otherwise the call clears the translation bit in
 * the command register and reads the status register until its translation bit
 * is clear, for at most 100 ms. Linux does the same in
 * iommu_disable_translation.
 *
 * Call this only from the power system call, after the other cores were
 * halted. A halted core can have stopped in the middle of another call for
 * this unit, which gives these rules:
 * - No lock is taken, also not the unit mutex. The halted core may hold it
 *   and never releases it.
 * - The start and teardown progress and the pending command in the unit's
 *   record are neither read nor written, as they may be half updated. The
 *   status register alone decides what to do.
 * - The invalidation queue is not looked at. An error there must not keep
 *   translation on.
 * - The wait reads the clock in a loop and does not sleep. A sleep would hand
 *   this core to another thread in the middle of the stop.
 * The invalidation queue, the root table address, interrupt remapping and the
 * fault registers stay as they are. Without translation the unit does not
 * use its tables, so the queue can stay on.
 *
 * Logs one line when translation was turned off, and none when it was off
 * already. A thread of this core can still make a call for the unit
 * afterwards. Such a call finds the queue on and works, but no device is
 * translated any more.
 *
 * @param unit Unit returned by VTDUnitCreate, in any state.
 * @return OS_EOK if translation is off, OS_EINVALPARAMS if unit is NULL,
 *         OS_ETIMEOUT if the status register still shows translation on after
 *         100 ms, or OS_ENOTSUPPORTED if the system timer does not run. In
 *         the last case the command was written, but its effect is not known.
 */
KERNELABI oserr_t KERNELAPI
VTDUnitStop(
    _In_ VTDUnit_t* unit);

/**
 * @brief Stops the unit, frees its table memory, and clears *unit.
 *
 * All address spaces must be closed and all device DMA through the unit must
 * have stopped. A unit that was only probed, or whose start failed before any
 * register write, is freed without a register write and without the clock.
 *
 * A started unit is stopped in this order: translation off, a last wait on
 * the invalidation queue so every entry the unit has read is done, queue off,
 * memory freed. Translation is never on while its tables are freed.
 *
 * When the unit does not answer in time, the progress is kept and the call
 * returns OS_ETIMEOUT, so the caller can call it again. When the unit has
 * failed, its completions can't be trusted and its memory stays allocated:
 * the call returns OS_ECANCELLED. *unit is set to NULL only when everything
 * is done.
 *
 * @param unit Address of the unit pointer. Nothing happens if unit or *unit is
 *             NULL.
 * @return OS_EOK on success, OS_EBUSY if spaces are still open or the start
 *         is running, OS_ETIMEOUT if the unit did not answer in time, or
 *         OS_ECANCELLED if the unit's memory must stay allocated.
 */
KERNELABI oserr_t KERNELAPI
VTDUnitDestroy(
    _InOut_ VTDUnit_t** unit);

#endif //!__VTD_H__

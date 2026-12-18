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
 * GICv3 ITS units: the records of each ITS and the functions that use them
 * Only generic AArch64 builds have these functions. They compile its.c,
 * its-commands.c and its-device.c. RPi builds have no ITS.
 *   its.c:          bring-up of each unit, its tables (GITS_BASER<n>), and
 *                   the second level pages of the device table.
 *   its-commands.c: the command queue, and one function per command.
 *   its-device.c:   one message controller per device, which maps the
 *                   device's events to LPIs.
 * See docs/gic-its-lpi-design.md.
 */

#ifndef __VALI_ARM64_ITS_UNIT_H__
#define __VALI_ARM64_ITS_UNIT_H__

#include <os/osdefs.h>
#include <os/types/interrupt_controller.h>
#include <component/memory.h>
#include <spinlock.h>
#include <arm64/gic-its.h>
#include <arm64/its.h>

// Collection 0 is the only collection in use. It is bound to the boot CPU,
// which receives every LPI.
#define ARM64_ITS_BOOT_COLLECTION 0U

// The command queue is one 4 KiB page, which holds 128 commands. The kernel
// aligns it to 64 KiB.
#define ARM64_ITS_COMMAND_QUEUE_SIZE      0x1000U
#define ARM64_ITS_COMMAND_QUEUE_ALIGNMENT 0x10000U

// The ITT (Interrupt Translation Table) of a device is one 4 KiB page. An
// ITT entry is at most 16 bytes (GITS_TYPER.ITT_entry_size holds 4 bits), so
// the page always holds ARM64_ITS_DEVICE_EVENT_LIMIT events. The ITS needs
// the ITT 256 byte aligned, and the page is aligned to its size.
#define ARM64_ITS_ITT_SIZE           0x1000U
#define ARM64_ITS_DEVICE_EVENT_BITS  8U
#define ARM64_ITS_DEVICE_EVENT_LIMIT (1U << ARM64_ITS_DEVICE_EVENT_BITS)

// The record of one device that has a message controller (its-device.c).
struct Arm64ItsDevice;

// A DMA domain maps the doorbell of a unit as one 4 KiB page: the page that
// holds GITS_TRANSLATER (Arm64ItsDoorbellPage).
#define ARM64_ITS_DOORBELL_PAGE_SIZE 0x1000U

/**
 * @brief Which address a device writes its messages to. Decided when its
 * controller is created, and never changed.
 */
enum Arm64ItsDoorbellAddress {
    // The physical address of GITS_TRANSLATER. The device's DMA does not go
    // through a started SMMU.
    Arm64ItsDoorbellPhysical = 0,
    // The device's DMA goes through a started SMMU, which translates the
    // write in the device's DMA domain. The domain maps the doorbell page at
    // a device address of its own, which is asked for at every allocation
    // (DMADoorbellGetPciDeviceAddress), as the domain can be destroyed and
    // created again while the device record lives.
    Arm64ItsDoorbellTranslated
};

// The most commands one call of Arm64ItsSendCommands takes. Every call waits
// until the ITS has run all of its commands, so the queue is empty when the
// next call starts, and a group this small always fits.
#define ARM64_ITS_COMMAND_GROUP_LIMIT 8U

/**
 * @brief Where one ITS unit is in its life.
 */
enum Arm64ItsUnitState {
    // Nothing is mapped or allocated for the unit. LPIs are off, or the
    // unit was not brought up yet.
    Arm64ItsUnitUnused = 0,
    // The boot CPU brings the unit up. Only the bring-up sends commands.
    Arm64ItsUnitStarting,
    // The unit runs commands, and collection 0 is bound to the boot CPU.
    Arm64ItsUnitReady,
    // A bring-up step or a command failed. Every later call on the unit
    // answers OS_EDEVFAULT.
    Arm64ItsUnitFailed
};

/**
 * @brief How the device table is laid out in RAM.
 */
enum Arm64ItsDeviceTableLayout {
    // One table with an entry for every DeviceID it covers.
    Arm64ItsDeviceTableFlat = 0,
    // A first level of 8-byte entries, each of which points at one page of
    // entries (the second level). A second level page is only allocated
    // when a DeviceID in its range is first used.
    Arm64ItsDeviceTableTwoLevel
};

/**
 * @brief The device table of one unit, which has one entry per DeviceID.
 *
 * Layout:           Flat or two-level.
 * PageSize:         The table's page size in bytes, as the ITS accepted it.
 * EntrySize:        Bytes per device table entry, as the ITS gives it.
 * TableSize:        Bytes in the flat table, or in the first level.
 * DeviceIdCount:    DeviceIDs 0 to DeviceIdCount - 1 have an entry. Larger
 *                   DeviceIDs are refused.
 * DeviceIdsPerPage: Two-level only. The DeviceIDs each second level page
 *                   covers, so first level entry n covers DeviceIDs from
 *                   n * DeviceIdsPerPage.
 * Memory:           The flat table, or the first level.
 */
struct Arm64ItsDeviceTable {
    enum Arm64ItsDeviceTableLayout Layout;
    unsigned int                   PageSize;
    unsigned int                   EntrySize;
    size_t                         TableSize;
    uint64_t                       DeviceIdCount;
    uint64_t                       DeviceIdsPerPage;
    struct SystemMemoryAllocation  Memory;
};

/**
 * @brief One ITS command: four 64-bit words, in the order the ITS reads
 * them. The functions Arm64ItsCommand* fill one in.
 */
struct Arm64ItsCommand {
    uint64_t Words[4];
};

/**
 * @brief One ITS that the MADT lists.
 *
 * Description:     The MADT entry of the unit.
 * State:           Where the unit is in its life. Written by the boot CPU
 *                  during bring-up, and under Lock after that.
 * Registers:       The mapped control frame, or 0 before step 1.
 * DeviceIdBits:    The number of DeviceID bits the unit supports.
 * EventIdBits:     The number of EventID bits the unit supports.
 * IttEntrySize:    Bytes per entry of a device's ITT.
 * Target:          The value that names the boot CPU's redistributor in the
 *                  RDbase field of MAPC and SYNC. It is the redistributor's
 *                  physical address shifted right by 16 when GITS_TYPER.PTA
 *                  is 1, else its processor number from GICR_TYPER.
 * CollectionCount: Collections the unit holds in itself (GITS_TYPER.HCC).
 * DeviceTable:     The device table.
 * CollectionTable: The collection table, one page. Empty when the unit has
 *                  no collection table register.
 * CommandQueue:    The command queue.
 * CommandOffset:   Byte offset in the queue where the next command goes.
 *                  Protected by Lock.
 * Lock:            Serializes the use of the command queue and the change
 *                  to Failed after bring-up. Taken with interrupts disabled.
 * Devices:         The device records of the unit (its-device.c), newest
 *                  first. Read and changed only under the ITS device mutex.
 *                  A record is never removed.
 *
 * The memory of a unit is kept until shutdown once the unit has been
 * enabled. A unit that fails before it is enabled frees its tables again.
 */
typedef struct Arm64ItsUnit {
    const Arm64ItsDescription_t*  Description;
    enum Arm64ItsUnitState        State;
    uintptr_t                     Registers;
    unsigned int                  DeviceIdBits;
    unsigned int                  EventIdBits;
    unsigned int                  IttEntrySize;
    uint64_t                      Target;
    unsigned int                  CollectionCount;
    struct Arm64ItsDeviceTable    DeviceTable;
    struct SystemMemoryAllocation CollectionTable;
    struct SystemMemoryAllocation CommandQueue;
    unsigned int                  CommandOffset;
    Spinlock_t                    Lock;
    struct Arm64ItsDevice*        Devices;
} Arm64ItsUnit_t;

// Hardware bring-up runs once through Arm64ItsInitialize() (declared in
// <arm64/gic-its.h>).

/**
 * @brief Find the unit with the given MADT identifier, if it is ready.
 *
 * Can be called on any CPU once Arm64ItsInitialize has returned. A unit
 * can fail on another CPU right after this answered, and the caller then
 * gets OS_EDEVFAULT from its next call on the unit.
 *
 * @param identifier The ITS identifier (GIC ITS ID in the MADT and IORT).
 * @param unitOut    Receives the unit on success.
 * @return OS_EOK when the unit is ready. OS_ENOENT if no unit has this
 *         identifier. OS_EDEVFAULT if the unit failed. OS_ENOTSUPPORTED if
 *         it is not in use, because LPIs are off.
 */
KERNELAPI oserr_t KERNELABI
Arm64ItsFindUnit(
    _In_  uint32_t         identifier,
    _Out_ Arm64ItsUnit_t** unitOut);

/**
 * @brief Check that a DeviceID has an entry in a unit's device table,
 * without allocating anything.
 *
 * A DeviceID the table does not cover is refused with a log line that names
 * the DeviceID and the limit. Can be called on any CPU.
 *
 * @param unit     A unit from Arm64ItsFindUnit.
 * @param deviceId The DeviceID to check.
 * @return OS_EOK if the DeviceID is covered. OS_ENOTSUPPORTED if it is past
 *         the table or the unit is not in use. OS_EDEVFAULT if the unit
 *         failed.
 */
KERNELAPI oserr_t KERNELABI
Arm64ItsCheckDeviceId(
    _In_ const Arm64ItsUnit_t* unit,
    _In_ uint32_t              deviceId);

/**
 * @brief Make sure a DeviceID has a device table entry the ITS can use,
 * before its first MAPD.
 *
 * A flat table already holds every entry it covers. In a two-level table,
 * the second level page that holds the DeviceID is allocated, zeroed and
 * linked into the first level the first time a DeviceID in its range is
 * prepared. The page is kept until shutdown. Later calls for the same range
 * allocate nothing.
 *
 * Runs in thread context, as it may allocate. Calls for one unit must not
 * run at the same time. No spinlock may be held.
 *
 * @param unit     A unit from Arm64ItsFindUnit.
 * @param deviceId The DeviceID to prepare.
 * @return OS_EOK on success. The answers of Arm64ItsCheckDeviceId for a
 *         DeviceID it refuses. An error from the device pool if the page
 *         could not be allocated. That is logged, and nothing changes.
 */
KERNELAPI oserr_t KERNELABI
Arm64ItsPrepareDeviceEntry(
    _In_ Arm64ItsUnit_t* unit,
    _In_ uint32_t        deviceId);

/**
 * @brief Allocate a zeroed table for a unit from the device memory pool.
 *
 * When the CPU caches the pool, the zeros are written to RAM and the lines
 * are thrown out of the cache, so the ITS reads zeros and a cached line can
 * never be written over what the ITS wrote. A failure is logged with the
 * unit, the name and the size. Runs in thread context, as it may allocate.
 * No spinlock may be held.
 *
 * @param unit      The unit the table is for. Only used in log lines.
 * @param name      What the table is, for log lines.
 * @param length    Bytes to allocate.
 * @param alignment The alignment of the physical address, at most 64 KiB.
 * @param memory    Receives the table. Must be an empty record.
 * @return OS_EOK on success, or the error of the device pool.
 */
KERNELAPI oserr_t KERNELABI
Arm64ItsAllocateTable(
    _In_  Arm64ItsUnit_t*                unit,
    _In_  const char*                    name,
    _In_  size_t                         length,
    _In_  size_t                         alignment,
    _Out_ struct SystemMemoryAllocation* memory);

/**
 * @brief The physical address of the 4 KiB page that holds a unit's
 * doorbell register (GITS_TRANSLATER).
 *
 * @param unit A unit from Arm64ItsFindUnit.
 * @return The page address. The register is at offset 0x40 in it.
 */
KERNELAPI uint64_t KERNELABI
Arm64ItsDoorbellPage(
    _In_ const Arm64ItsUnit_t* unit);

/**
 * @brief Create the message controller of one device on a unit.
 *
 * Creates a device record for the DeviceID and registers it with
 * CreateInterruptMessageController under the given identity. Each ordinal of
 * the controller is one EventID of the device. No ITS command is sent and no
 * ITT is allocated here. That happens on the device's first allocation, so a
 * device that never uses a message costs only its record.
 *
 * doorbellAddress tells which address the device writes to. For
 * Arm64ItsDoorbellTranslated the identity must be a PciFunction identity,
 * as the device address is looked up by its segment and requester ID.
 *
 * A second record for the same DeviceID on the same unit is refused, also
 * under another identity. The same DeviceID on another unit is accepted.
 * The record and the controller live until shutdown.
 *
 * Runs in thread context. No spinlock may be held, as it takes the ITS device
 * mutex and allocates.
 *
 * @param unit            A unit from Arm64ItsFindUnit.
 * @param deviceId        The DeviceID the device's writes carry to the ITS.
 * @param identity        The identity to register the controller under.
 * @param doorbellAddress Which address the device writes its messages to.
 * @param idOut           Receives the controller ID. Unchanged on failure.
 * @return OS_EOK on success. OS_EINVALPARAMS for an unknown doorbellAddress,
 *         or a translated one with an identity that is not a PciFunction.
 *         The answers of Arm64ItsCheckDeviceId for a DeviceID it refuses.
 *         OS_EEXISTS if the unit already has a record for the DeviceID, or a
 *         controller has the identity. OS_EOOM if the record could not be
 *         allocated. Any other error of CreateInterruptMessageController. On
 *         failure nothing is left behind.
 */
KERNELAPI oserr_t KERNELABI
Arm64ItsCreateDeviceController(
    _In_  Arm64ItsUnit_t*                             unit,
    _In_  uint32_t                                    deviceId,
    _In_  const InterruptMessageControllerIdentity_t* identity,
    _In_  enum Arm64ItsDoorbellAddress                doorbellAddress,
    _Out_ uuid_t*                                     idOut);

/**
 * @brief Fill in a MAPC command: bind a collection to a redistributor.
 *
 * @param command    Receives the command.
 * @param collection The collection to bind.
 * @param target     The redistributor, as Arm64ItsUnit_t.Target names it.
 */
KERNELAPI void KERNELABI
Arm64ItsCommandMapc(
    _Out_ struct Arm64ItsCommand* command,
    _In_  uint16_t                collection,
    _In_  uint64_t                target);

/**
 * @brief Fill in a MAPD command: give the ITS a device's ITT.
 *
 * @param command     Receives the command.
 * @param deviceId    The DeviceID of the device.
 * @param eventIdBits The number of EventID bits the ITT covers, 1 to the
 *                    unit's EventIdBits.
 * @param ittPhysical The physical address of the ITT, 256 byte aligned.
 */
KERNELAPI void KERNELABI
Arm64ItsCommandMapd(
    _Out_ struct Arm64ItsCommand* command,
    _In_  uint32_t                deviceId,
    _In_  unsigned int            eventIdBits,
    _In_  uint64_t                ittPhysical);

/**
 * @brief Fill in a MAPTI command: map one event of a device to an LPI and a
 * collection.
 *
 * @param command    Receives the command.
 * @param deviceId   The DeviceID of the device. It must be mapped by MAPD.
 * @param eventId    The EventID to map.
 * @param lpi        The interrupt ID of the LPI, from 8192.
 * @param collection The collection that receives the LPI.
 */
KERNELAPI void KERNELABI
Arm64ItsCommandMapti(
    _Out_ struct Arm64ItsCommand* command,
    _In_  uint32_t                deviceId,
    _In_  uint32_t                eventId,
    _In_  uint32_t                lpi,
    _In_  uint16_t                collection);

/**
 * @brief Fill in an INV command: make the GIC read the property byte of the
 * LPI that an event is mapped to again.
 *
 * @param command  Receives the command.
 * @param deviceId The DeviceID of the device.
 * @param eventId  The mapped EventID.
 */
KERNELAPI void KERNELABI
Arm64ItsCommandInv(
    _Out_ struct Arm64ItsCommand* command,
    _In_  uint32_t                deviceId,
    _In_  uint32_t                eventId);

/**
 * @brief Fill in a DISCARD command: remove the mapping of one event, and
 * clear the pending state of its LPI.
 *
 * @param command  Receives the command.
 * @param deviceId The DeviceID of the device.
 * @param eventId  The mapped EventID.
 */
KERNELAPI void KERNELABI
Arm64ItsCommandDiscard(
    _Out_ struct Arm64ItsCommand* command,
    _In_  uint32_t                deviceId,
    _In_  uint32_t                eventId);

/**
 * @brief Fill in a SYNC command: wait until a redistributor has taken in
 * the effects of every command before it.
 *
 * @param command Receives the command.
 * @param target  The redistributor, as Arm64ItsUnit_t.Target names it.
 */
KERNELAPI void KERNELABI
Arm64ItsCommandSync(
    _Out_ struct Arm64ItsCommand* command,
    _In_  uint64_t                target);

/**
 * @brief Fill in an INT command: raise an event from software, as if the
 * device had written it to the doorbell. Only test code uses it.
 *
 * @param command  Receives the command.
 * @param deviceId The DeviceID of the device.
 * @param eventId  The mapped EventID.
 */
KERNELAPI void KERNELABI
Arm64ItsCommandInt(
    _Out_ struct Arm64ItsCommand* command,
    _In_  uint32_t                deviceId,
    _In_  uint32_t                eventId);

/**
 * @brief Hand a group of commands to a unit and wait until it has run them.
 *
 * Takes the unit's spinlock with interrupts disabled, writes the commands
 * to the queue, moves GITS_CWRITER past them and polls GITS_CREADR until it
 * has caught up. The poll gives up after one second, measured with the CPU
 * counter. A timeout or a stalled queue (GITS_CREADR.Stalled) puts the unit
 * in Arm64ItsUnitFailed and logs the queue registers.
 *
 * Can be called on any CPU, with interrupts on or off. Makes no call into
 * the interrupt core and does not allocate.
 *
 * @param unit     A unit from Arm64ItsFindUnit, or one in bring-up.
 * @param commands The commands, in the order the ITS runs them.
 * @param count    The number of commands, 1 to ARM64_ITS_COMMAND_GROUP_LIMIT.
 * @return OS_EOK when the ITS has run every command. OS_EINVALPARAMS for a
 *         bad count. OS_EDEVFAULT if the unit failed now or earlier.
 *         OS_ENOTSUPPORTED if the unit is not in use.
 */
KERNELAPI oserr_t KERNELABI
Arm64ItsSendCommands(
    _In_ Arm64ItsUnit_t*               unit,
    _In_ const struct Arm64ItsCommand* commands,
    _In_ unsigned int                  count);

#endif //!__VALI_ARM64_ITS_UNIT_H__

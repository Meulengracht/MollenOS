/**
 * MollenOS
 *
 * Copyright 2015, Philip Meulengracht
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
 */

//#define __TRACE

#include <bus/pci/msix.h>
#include <bus/pci/registers.h>
#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>

// Command register bits a reservation sets while it uses MSI-X: memory
// decoding, so the table can be reached, and the INTx disable bit, so the
// device sends messages only.
#define MSIX_COMMAND_BITS  (PCI_COMMAND_MMIO | PCI_COMMAND_INTDISABLE)

// What one table entry holds of the message its driver gave.
enum PciMsixEntryState {
    // No message was given for this entry.
    PciMsixEntryEmpty = 0,
    // Message is recorded, but the table may hold only part of it.
    PciMsixEntrySupplied,
    // The table holds the whole message.
    PciMsixEntryProgrammed
};

struct __PciMsixEntry {
    uint32_t               Original[MSIX_ENTRY_FIELD_COUNT];
    uint32_t               Message[MSIX_ENTRY_MESSAGE_FIELDS];
    enum PciMsixEntryState State;
};

/**
 * @brief How far the setup of one MSI-X reservation has come.
 *
 * The values are listed in the order setup moves through them, and the code
 * compares them with < and >. Stopping delivery moves PciMsixMayDeliver and
 * PciMsixEnabled back to PciMsixPrepared. Nothing else moves the value back,
 * because Release reads it to see what it has to put back.
 */
enum PciMsixSetup {
    // The reservation exists and the hardware is unchanged.
    PciMsixCreated = 0,
    // The command register or the MSI-X control register may have changed.
    PciMsixCommandChanged,
    // The whole table is saved in Entries. Table writes may follow.
    PciMsixTableSaved,
    // Delivery is stopped and every entry is masked.
    PciMsixPrepared,
    // The function was unmasked, but the write is not read back yet.
    // Interrupts may arrive.
    PciMsixMayDeliver,
    // The function is unmasked and the write was read back.
    PciMsixEnabled
};

/**
 * @brief How far the release of one MSI-X reservation has come.
 */
enum PciMsixCleanup {
    // Release was not asked for.
    PciMsixInUse = 0,
    // Release has started. Only Disable and Release are accepted.
    PciMsixReleasing,
    // The table holds its saved contents again and is not used any more.
    // Unmapping it or restoring the configuration may still need a retry.
    PciMsixTableRestored
};

/**
 * @brief One PCI function's MSI-X reservation and cleanup progress.
 *
 * The full table is saved once before any table write. Setup and Cleanup are
 * separate because a release still needs to know how far setup came.
 */
struct PciMsixState {
    struct PciMsixLayout   Layout;
    struct __PciMsixEntry* Entries;
    void*                  Mapping;
    uuid_t                 Allocation;
    uint32_t               Count;
    uint16_t               Command;
    enum PciMsixSetup      Setup;
    enum PciMsixCleanup    Cleanup;
};

static oserr_t
__VerifyRegionBar(
    _In_ const struct MsixDeviceOperations* access,
    _In_ uint32_t                           barIndex)
{
    const struct PciBar* bar = &access->Bars[barIndex];

    // The BAR must have an assigned address range before it can be mapped.
    if (bar->State != PciBarAssigned) {
        ERROR("__VerifyRegionBar BAR%u is not assigned (state %u)", barIndex, bar->State);
        return OS_EINVALPARAMS;
    }

    // The table and pending array must live in memory space, either 32-bit
    // (space 2) or 64-bit (space 3).
    if (bar->Space != PciAddressMemory32 && bar->Space != PciAddressMemory64) {
        ERROR("__VerifyRegionBar BAR%u is not a memory BAR (space %u)", barIndex, bar->Space);
        return OS_EINVALPARAMS;
    }

    // The upper half of a 64-bit BAR pair is not addressable on its own.
    if (barIndex != 0 && access->Bars[barIndex - 1].Space == PciAddressMemory64) {
        ERROR("__VerifyRegionBar BAR%u is the upper half of a 64-bit pair", barIndex);
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

static oserr_t
__ReadRawBarAddress(
    _In_  const struct MsixDeviceOperations* access,
    _In_  uint32_t                           barIndex,
    _In_  uint32_t                           space,
    _Out_ uint64_t*                          addressOut)
{
    uint64_t address;
    uint32_t low;

    low = access->Config.Read(access->Config.Context, PCI_BAR_OFFSET(barIndex), 4);

    // The current register encoding must match the recorded BAR type before its
    // address can be checked against the saved BAR information.
    if (low & PCI_BAR_IO_SPACE) {
        ERROR("__ReadRawBarAddress BAR%u now decodes as io space (0x%x)", barIndex, low);
        return OS_EINVALPARAMS;
    }

    if ((low & PCI_BAR_MEMORY_TYPE_MASK) !=
        (space == PciAddressMemory64 ? PCI_BAR_MEMORY_TYPE_64 : PCI_BAR_MEMORY_TYPE_32)) {
        ERROR("__ReadRawBarAddress BAR%u type 0x%x does not match space %u", barIndex, low, space);
        return OS_EINVALPARAMS;
    }

    address = low & PCI_BAR_MEMORY_ADDRESS_MASK;
    if (space == PciAddressMemory64) {
        // A 64-bit BAR consumes the following register for its upper half, so
        // the last BAR can never start a pair.
        if (barIndex == PCI_BAR_COUNT - 1U) {
            ERROR("__ReadRawBarAddress BAR5 cannot hold a 64-bit address");
            return OS_EINVALPARAMS;
        }

        address |= (uint64_t)access->Config.Read(
            access->Config.Context, PCI_BAR_OFFSET(barIndex + 1U), 4
        ) << 32U;
    }

    *addressOut = address;
    return OS_EOK;
}

static oserr_t
__MsixRegion(
    _In_  const struct MsixDeviceOperations* access,
    _In_  uint32_t                           encoded,
    _In_  size_t                             length,
    _Out_ struct PciMsixRegion*              region)
{
    const struct PciBar* bar;
    uint32_t             barIndex = encoded & MSIX_BIR_MASK;
    uint32_t             offset = encoded & ~MSIX_BIR_MASK;
    uint64_t             address;
    oserr_t              status;

    TRACE("__MsixRegion(encoded=0x%x, length=%u)", encoded, (unsigned)length);

    if (barIndex >= PCI_BAR_COUNT) {
        ERROR("__MsixRegion encoding 0x%x refers to a non-existing BAR%u", encoded, barIndex);
        return OS_EINVALPARAMS;
    }

    status = __VerifyRegionBar(access, barIndex);
    if (status != OS_EOK) {
        return status;
    }

    bar = &access->Bars[barIndex];
    status = __ReadRawBarAddress(access, barIndex, bar->Space, &address);
    if (status != OS_EOK) {
        return status;
    }

    // Raw configuration writes before reservation may have moved the BAR.
    if (address != bar->BusAddress) {
        ERROR("__MsixRegion BAR%u moved from 0x%llx to 0x%llx", barIndex,
              (unsigned long long)bar->BusAddress, (unsigned long long)address);
        return OS_EINVALPARAMS;
    }

    if (offset >= bar->Size) {
        ERROR("__MsixRegion offset 0x%x is outside BAR%u (size 0x%llx)", offset, barIndex,
              (unsigned long long)bar->Size);
        return OS_EINVALPARAMS;
    }

    if (length > bar->Size - offset) {
        ERROR("__MsixRegion region of %u bytes at 0x%x does not fit BAR%u",
              (unsigned)length, offset, barIndex);
        return OS_EINVALPARAMS;
    }

    if (bar->Size - 1 > UINT64_MAX - address) {
        ERROR("__MsixRegion BAR%u window wraps the bus address space", barIndex);
        return OS_EINVALPARAMS;
    }

    // The translated address range must fit this platform's pointer width before
    // it can be passed to the mapping layer.
    if (bar->CpuAddress > UINTPTR_MAX || offset > UINTPTR_MAX - bar->CpuAddress) {
        ERROR("__MsixRegion BAR%u is not addressable by the cpu", barIndex);
        return OS_ENOTSUPPORTED;
    }

    address = bar->CpuAddress + offset;
    if (length - 1 > UINTPTR_MAX - address) {
        ERROR("__MsixRegion region at 0x%llx wraps the cpu address space",
              (unsigned long long)address);
        return OS_ENOTSUPPORTED;
    }

    // MSI-X structures are naturally aligned. Reject an unaligned start because
    // the BAR encoding may be invalid.
    if (address & MSIX_REGION_ALIGNMENT_MASK) {
        ERROR("__MsixRegion region at 0x%llx is not qword aligned",
              (unsigned long long)address);
        return OS_ENOTSUPPORTED;
    }

    region->Bar = barIndex;
    region->Offset = offset;
    region->Length = length;
    region->Address = address;
    TRACE("__MsixRegion bar=%u, offset=0x%x, address=0x%llx", barIndex, offset,
          (unsigned long long)address);
    return OS_EOK;
}

oserr_t
PciMsixProbe(
    _In_  const struct MsixDeviceOperations* access,
    _Out_ struct PciMsixLayout*              layout)
{
    struct PciInterruptCapabilities capabilities;
    struct PciMsixLayout            result = { 0 };
    uint32_t                        table;
    uint32_t                        pending;
    oserr_t                         status;

    status = PciInterruptProbe(&access->Config, &capabilities);
    if (status != OS_EOK) {
        ERROR("PciMsixProbe: capability scan failed for config context %p (%u)",
              access->Config.Context, status);
        return status;
    }

    if (capabilities.MsixOffset == 0) {
        WARNING("PciMsixProbe: config context %p has no MSI-X capability",
                access->Config.Context);
        return OS_ENOTSUPPORTED;
    }

    result.Capability = capabilities.MsixOffset;
    result.Count = capabilities.MsixCapacity;
    result.Control = access->Config.Read(
        access->Config.Context,
        result.Capability + PCI_CAPABILITY_CONTROL_OFFSET,
        2
    );

    table = access->Config.Read(access->Config.Context, result.Capability + MSIX_TABLE_OFFSET, 4);
    pending = access->Config.Read(access->Config.Context, result.Capability + MSIX_PENDING_OFFSET, 4);
    TRACE("PciMsixProbe capability=0x%x, count=%u, table=0x%x, pending=0x%x",
          result.Capability, result.Count, table, pending);

    status = __MsixRegion(access, table, result.Count * MSIX_ENTRY_SIZE, &result.Table);
    if (status != OS_EOK) {
        ERROR("PciMsixProbe table encoding 0x%x is unusable: %u", table, status);
        return status;
    }

    status = __MsixRegion(
        access,
        pending,
        ((result.Count + MSIX_PENDING_BITS_PER_WORD - 1U) / MSIX_PENDING_BITS_PER_WORD) * MSIX_PENDING_WORD_SIZE,
        &result.Pending
    );
    if (status != OS_EOK) {
        ERROR("PciMsixProbe pending array encoding 0x%x is unusable: %u", pending, status);
        return status;
    }

    // Compare translated ranges too: two distinct BARs can alias the same memory.
    if (result.Table.Address <= result.Pending.Address + result.Pending.Length - 1 &&
        result.Pending.Address <= result.Table.Address + result.Table.Length - 1) {
        ERROR("PciMsixProbe table and pending array overlap in memory");
        return OS_EINVALPARAMS;
    }

    *layout = result;
    return OS_EOK;
}

static oserr_t
__MsixConfigWrite(
    _In_ const struct MsixDeviceOperations* access,
    _In_ size_t                             offset,
    _In_ uint32_t                           value)
{
    uint32_t readback;

    TRACE("__MsixConfigWrite(offset=%u, value=0x%x)", (unsigned)offset, value);

    access->Config.Write(access->Config.Context, offset, value, 2);

    // Confirm the write by reading the register back.
    readback = access->Config.Read(access->Config.Context, offset, 2);
    if (readback != value) {
        ERROR("__MsixConfigWrite offset %u did not accept 0x%x, read back 0x%x",
              (unsigned)offset, value, readback);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

static oserr_t
__MsixTableWrite(
    _In_ const struct MsixDeviceOperations* access,
    _In_ struct PciMsixState*               state,
    _In_ uint32_t                           index,
    _In_ uint32_t                           field,
    _In_ uint32_t                           value)
{
    size_t   offset = index * MSIX_ENTRY_SIZE + field * MSIX_ENTRY_FIELD_SIZE;
    uint32_t readback;

    access->Write(state->Mapping, offset, value);

    // Verify each table write by reading the entry back.
    readback = access->Read(state->Mapping, offset);
    if (readback != value) {
        ERROR("__MsixTableWrite entry %u field %u did not accept 0x%x, read back 0x%x",
              index, field, value, readback);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

static oserr_t
__MsixStop(
    _In_ const struct MsixDeviceOperations* access,
    _In_ struct PciMsixState*               state)
{
    oserr_t status;

    TRACE("__MsixStop(capability=0x%x)", state->Layout.Capability);

    // Function Mask must stop delivery for every entry before the table changes.
    status = __MsixConfigWrite(access, state->Layout.Capability + PCI_CAPABILITY_CONTROL_OFFSET,
        state->Layout.Control | MSIX_ENABLE | MSIX_FUNCTION_MASK);
    if (status != OS_EOK) {
        ERROR("__MsixStop failed to mask the function: %u", status);
        return status;
    }

    if (state->Setup > PciMsixPrepared) {
        state->Setup = PciMsixPrepared;
    }
    return OS_EOK;
}

static void
__SnapshotTable(
    _In_ const struct MsixDeviceOperations* access,
    _In_ struct PciMsixState*               state)
{
    // Save the full table before writing, so Release can restore its original
    // contents.
    for (uint32_t i = 0; i < state->Layout.Count; i++) {
        for (uint32_t field = 0; field < MSIX_ENTRY_FIELD_COUNT; field++) {
            state->Entries[i].Original[field] = access->Read(
                state->Mapping, i * MSIX_ENTRY_SIZE + field * MSIX_ENTRY_FIELD_SIZE
            );
        }
    }
}

static oserr_t
__MaskAllEntries(
    _In_ const struct MsixDeviceOperations* access,
    _In_ struct PciMsixState*               state)
{
    oserr_t status;

    for (uint32_t i = 0; i < state->Layout.Count; i++) {
        status = __MsixTableWrite(access, state, i, MSIX_ENTRY_VECTOR_CONTROL_FIELD,
            state->Entries[i].Original[MSIX_ENTRY_VECTOR_CONTROL_FIELD] | MSIX_VECTOR_MASK);
        if (status != OS_EOK) {
            ERROR("__MaskAllEntries failed to mask entry %u: %u", i, status);
            return status;
        }
    }
    return OS_EOK;
}

static oserr_t
__MsixPrepare(
    _In_ const struct MsixDeviceOperations* access,
    _In_ struct PciMsixState*               state)
{
    uint32_t command;
    oserr_t  status;

    if (state->Setup >= PciMsixPrepared) {
        return OS_EOK;
    }

    TRACE("__MsixPrepare(count=%u of %u)", state->Count, state->Layout.Count);

    if (state->Mapping == NULL) {
        status = access->Map(access->Config.Context, &state->Layout.Table, &state->Mapping);
        if (status != OS_EOK) {
            ERROR("__MsixPrepare failed to map the message table: %u", status);
            return status;
        }
    }

    command = access->Config.Read(access->Config.Context, PCI_COMMAND_OFFSET, 2) | MSIX_COMMAND_BITS;
    if (state->Setup == PciMsixCreated) {
        state->Setup = PciMsixCommandChanged;
    }

    status = __MsixConfigWrite(access, PCI_COMMAND_OFFSET, command);
    if (status != OS_EOK) {
        ERROR("__MsixPrepare failed to enable memory space and disable INTx: %u", status);
        return status;
    }

    // Some devices require MSI-X Enable for table access. Function Mask keeps
    // all delivery stopped while the snapshot and per-entry masks are prepared.
    status = __MsixStop(access, state);
    if (status != OS_EOK) {
        ERROR("__MsixPrepare failed to quiesce the function: %u", status);
        return status;
    }

    if (state->Setup < PciMsixTableSaved) {
        __SnapshotTable(access, state);
        state->Setup = PciMsixTableSaved;
    }

    status = __MaskAllEntries(access, state);
    if (status != OS_EOK) {
        return status;
    }

    state->Setup = PciMsixPrepared;
    return OS_EOK;
}

static oserr_t
__MsixReserve(
    _In_    const struct MsixDeviceOperations* access,
    _InOut_ struct PciMsixState**              stateOut,
    _In_    const struct PciInterruptRequest*  request)
{
    struct PciMsixLayout layout;
    struct PciMsixState* state = *stateOut;
    oserr_t              status;

    TRACE("__MsixReserve(count=%u, allocation=%u)", request->Count, request->Allocation);

    if (state != NULL) {
        // A retry must ask for the same table size, otherwise the snapshot and
        // the entry array no longer describe what the caller expects.
        if (state->Count != request->Count) {
            ERROR("__MsixReserve count changed from %u to %u between attempts",
                  state->Count, request->Count);
            return OS_EINVALPARAMS;
        }
        return __MsixPrepare(access, state);
    }

    status = PciMsixProbe(access, &layout);
    if (status != OS_EOK) {
        WARNING("__MsixReserve function does not provide usable MSI-X: %u", status);
        return status;
    }

    if (request->Count > layout.Count) {
        ERROR("__MsixReserve requested %u messages, hardware provides %u",
              request->Count, layout.Count);
        return OS_EINVALPARAMS;
    }

    state = calloc(1, sizeof(*state));
    if (state == NULL) {
        ERROR("__MsixReserve failed to allocate reservation state");
        return OS_EOOM;
    }

    state->Entries = calloc(layout.Count, sizeof(*state->Entries));
    if (state->Entries == NULL) {
        ERROR("__MsixReserve failed to allocate %u table entries", layout.Count);
        free(state);
        return OS_EOOM;
    }

    state->Layout = layout;
    state->Count = request->Count;
    state->Allocation = request->Allocation;
    state->Command = access->Config.Read(access->Config.Context, PCI_COMMAND_OFFSET, 2);

    // Hand ownership of the state to the caller before preparing hardware, so a
    // failed preparation can still be retried or released.
    *stateOut = state;
    return __MsixPrepare(access, state);
}

static oserr_t
__MsixProgram(
    _In_ const struct MsixDeviceOperations* access,
    _In_ struct PciMsixState*               state,
    _In_ const struct PciInterruptRequest*  request)
{
    struct __PciMsixEntry* entry;
    uint32_t               field;
    oserr_t                status;
    uint32_t               message[3] = {
        request->AddressLow,
        request->AddressHigh,
        request->Data
    };

    // Reservation must have masked the table before a message can be programmed.
    // Reject writes until delivery is confirmed stopped.
    if (state->Setup != PciMsixPrepared) {
        WARNING("__MsixProgram rejected at setup stage %u", state->Setup);
        return OS_EBUSY;
    }

    if (request->Index >= state->Count) {
        ERROR("__MsixProgram entry %u is outside the reservation of %u",
              request->Index, state->Count);
        return OS_EINVALPARAMS;
    }

    entry = &state->Entries[request->Index];

    // Keep the payload fixed across retries so the device and its owner
    // cannot end up with different message data.
    if (entry->State != PciMsixEntryEmpty && memcmp(entry->Message, message, sizeof(message)) != 0) {
        ERROR("__MsixProgram entry %u changed between attempts", request->Index);
        return OS_EINVALPARAMS;
    }

    if (entry->State == PciMsixEntryProgrammed) {
        return OS_EOK;
    }
    memcpy(entry->Message, message, sizeof(message));
    entry->State = PciMsixEntrySupplied;

    TRACE("__MsixProgram(index=%u, address=0x%x:0x%x, data=0x%x)",
          request->Index, request->AddressHigh, request->AddressLow, request->Data);

    // Mask the entry before its payload changes, so a stale address can never
    // be used by an interrupt raised midway through the update.
    status = __MsixTableWrite(access, state, request->Index, MSIX_ENTRY_VECTOR_CONTROL_FIELD,
        entry->Original[MSIX_ENTRY_VECTOR_CONTROL_FIELD] | MSIX_VECTOR_MASK);
    if (status != OS_EOK) {
        ERROR("__MsixProgram failed to mask entry %u: %u", request->Index, status);
        return status;
    }

    for (field = 0; field < MSIX_ENTRY_MESSAGE_FIELDS; field++) {
        status = __MsixTableWrite(access, state, request->Index, field, message[field]);
        if (status != OS_EOK) {
            ERROR("__MsixProgram failed to write entry %u field %u: %u",
                  request->Index, field, status);
            return status;
        }
    }

    entry->State = PciMsixEntryProgrammed;
    return OS_EOK;
}

static oserr_t
__AllEntriesProgrammed(
    _In_ const struct PciMsixState* state)
{
    for (uint32_t i = 0; i < state->Count; i++) {
        if (state->Entries[i].State != PciMsixEntryProgrammed) {
            WARNING("__AllEntriesProgrammed entry %u has no message yet", i);
            return OS_EBUSY;
        }
    }
    return OS_EOK;
}

static oserr_t
__MsixEnable(
    _In_ const struct MsixDeviceOperations* access,
    _In_ struct PciMsixState*               state)
{
    oserr_t status;

    if (state->Setup < PciMsixPrepared) {
        WARNING("__MsixEnable rejected, the reservation is not prepared");
        return OS_EBUSY;
    }

    status = __AllEntriesProgrammed(state);
    if (status != OS_EOK) {
        return status;
    }

    if (state->Setup == PciMsixEnabled) {
        return OS_EOK;
    }

    TRACE("__MsixEnable(count=%u)", state->Count);

    // Keep the function masked while the reserved entries are unmasked, so
    // delivery starts only once the whole table is ready.
    status = __MsixStop(access, state);
    if (status != OS_EOK) {
        ERROR("__MsixEnable failed to mask the function before unmasking: %u", status);
        return status;
    }

    for (uint32_t i = 0; i < state->Count; i++) {
        status = __MsixTableWrite(access, state, i, MSIX_ENTRY_VECTOR_CONTROL_FIELD,
            state->Entries[i].Original[MSIX_ENTRY_VECTOR_CONTROL_FIELD] & ~MSIX_VECTOR_MASK);
        if (status != OS_EOK) {
            ERROR("__MsixEnable failed to unmask entry %u: %u", i, status);
            return status;
        }
    }

    // The final write may take effect even if readback fails. Block programming
    // until a later Disable confirms that delivery has stopped.
    state->Setup = PciMsixMayDeliver;

    status = __MsixConfigWrite(access, state->Layout.Capability + PCI_CAPABILITY_CONTROL_OFFSET,
        (state->Layout.Control | MSIX_ENABLE) & ~MSIX_FUNCTION_MASK);
    if (status != OS_EOK) {
        ERROR("__MsixEnable failed to unmask the function: %u", status);
        return status;
    }

    state->Setup = PciMsixEnabled;
    OSSysLogWrite(OSSYSLOGLEVEL_TRACE,
        "PCI MSI-X enabled: allocation=%u capability=0x%x control=0x%x command=0x%x vectors=%u",
        state->Allocation, state->Layout.Capability,
        access->Config.Read(access->Config.Context, state->Layout.Capability + PCI_CAPABILITY_CONTROL_OFFSET, 2),
        access->Config.Read(access->Config.Context, PCI_COMMAND_OFFSET, 2), state->Count);
    return OS_EOK;
}

static oserr_t
__RestoreEntry(
    _In_ const struct MsixDeviceOperations* access,
    _In_ struct PciMsixState*               state,
    _In_ uint32_t                           index)
{
    struct __PciMsixEntry* entry = &state->Entries[index];
    oserr_t                status;

    // Mask before restoring the payload, then put the saved mask bit back last
    // so the entry is never live with a half-restored message.
    status = __MsixTableWrite(
        access,
        state,
        index,
        MSIX_ENTRY_VECTOR_CONTROL_FIELD,
        entry->Original[MSIX_ENTRY_VECTOR_CONTROL_FIELD] | MSIX_VECTOR_MASK
    );
    if (status != OS_EOK) {
        ERROR("__RestoreEntry failed to mask entry %u: %u", index, status);
        return status;
    }

    for (uint32_t field = 0; field < MSIX_ENTRY_MESSAGE_FIELDS; field++) {
        status = __MsixTableWrite(access, state, index, field, entry->Original[field]);
        if (status != OS_EOK) {
            ERROR("__RestoreEntry failed to restore entry %u field %u: %u", index, field, status);
            return status;
        }
    }

    status = __MsixTableWrite(
        access,
        state,
        index,
        MSIX_ENTRY_VECTOR_CONTROL_FIELD,
        entry->Original[MSIX_ENTRY_VECTOR_CONTROL_FIELD]
    );
    if (status != OS_EOK) {
        ERROR("__RestoreEntry failed to restore the mask of entry %u: %u", index, status);
        return status;
    }
    return OS_EOK;
}

static oserr_t
__RestoreTable(
    _In_ const struct MsixDeviceOperations* access,
    _In_ struct PciMsixState*               state)
{
    oserr_t status;

    if (state->Setup != PciMsixCreated) {
        status = __MsixStop(access, state);
        if (status != OS_EOK) {
            ERROR("__RestoreTable failed to stop delivery before restoring: %u", status);
            return status;
        }
    }

    // Without a snapshot, no table entries were changed.
    if (state->Setup >= PciMsixTableSaved) {
        for (uint32_t i = 0; i < state->Layout.Count; i++) {
            status = __RestoreEntry(access, state, i);
            if (status != OS_EOK) {
                return status;
            }
        }
    }

    state->Cleanup = PciMsixTableRestored;
    return OS_EOK;
}

static oserr_t
__MsixRestoreConfiguration(
    _In_ const struct MsixDeviceOperations* access,
    _In_ struct PciMsixState*               state)
{
    uint32_t command;
    oserr_t  status;

    status = __MsixConfigWrite(access, state->Layout.Capability + PCI_CAPABILITY_CONTROL_OFFSET,
        state->Layout.Control & ~MSIX_ENABLE);
    if (status != OS_EOK) {
        ERROR("__MsixRestoreConfiguration failed to disable MSI-X: %u", status);
        return status;
    }

    // Restore only the bits this reservation changed. Bus control may own the
    // rest of the command register.
    command = access->Config.Read(access->Config.Context, PCI_COMMAND_OFFSET, 2);
    command = (command & ~MSIX_COMMAND_BITS) | (state->Command & MSIX_COMMAND_BITS);

    status = __MsixConfigWrite(access, PCI_COMMAND_OFFSET, command);
    if (status != OS_EOK) {
        ERROR("__MsixRestoreConfiguration failed to restore the command register: %u", status);
        return status;
    }
    return OS_EOK;
}

static oserr_t
__MsixRelease(
    _In_    const struct MsixDeviceOperations* access,
    _InOut_ struct PciMsixState**              stateOut)
{
    struct PciMsixState* state = *stateOut;
    oserr_t              status;

    TRACE("__MsixRelease(capability=0x%x)", state->Layout.Capability);

    // Keep the reservation busy if cleanup fails partway through. A retry
    // keeps the progress of the attempt before it.
    if (state->Cleanup == PciMsixInUse) {
        state->Cleanup = PciMsixReleasing;
    }

    if (state->Cleanup != PciMsixTableRestored) {
        status = __RestoreTable(access, state);
        if (status != OS_EOK) {
            WARNING("__MsixRelease table restoration incomplete, retry required: %u", status);
            return status;
        }
    }

    // Table access is finished. Unmap it before restoring configuration, which
    // may disable memory access to the BAR.
    if (state->Mapping != NULL) {
        status = access->Unmap(access->Config.Context, state->Mapping, state->Layout.Table.Length);
        if (status != OS_EOK) {
            ERROR("__MsixRelease failed to unmap the message table: %u", status);
            return status;
        }
        state->Mapping = NULL;
    }

    if (state->Setup != PciMsixCreated) {
        status = __MsixRestoreConfiguration(access, state);
        if (status != OS_EOK) {
            WARNING("__MsixRelease configuration restoration incomplete, retry required: %u", status);
            return status;
        }
    }

    // Discard the snapshot only after every restore step succeeds.
    free(state->Entries);
    free(state);
    *stateOut = NULL;
    return OS_EOK;
}

oserr_t
PciMsixControl(
    _In_    const struct MsixDeviceOperations* access,
    _InOut_ struct PciMsixState**              state,
    _In_    const struct PciInterruptRequest*  request)
{
    if (!PciInterruptRequestIsValid(request) || request->Strategy != INTERRUPT_STRATEGY_MSIX) {
        ERROR("PciMsixControl invalid request (operation %u, strategy %u)",
              request->Operation, request->Strategy);
        return OS_EINVALPARAMS;
    }

    TRACE("PciMsixControl(operation=%u, allocation=%u)", request->Operation, request->Allocation);

    if (*state != NULL) {
        if ((*state)->Allocation != request->Allocation) {
            WARNING("PciMsixControl allocation %u does not own this reservation",
                    request->Allocation);
            return OS_EBUSY;
        }

        // Once release begins, only disable or release may continue the cleanup.
        if ((*state)->Cleanup != PciMsixInUse && request->Operation != PciInterruptRelease &&
            request->Operation != PciInterruptDisable) {
            WARNING("PciMsixControl operation %u refused while releasing", request->Operation);
            return OS_EBUSY;
        }
    }

    if (request->Operation == PciInterruptReserve) {
        return __MsixReserve(access, state, request);
    }

    if (*state == NULL) {
        // Disable and Release are safe to retry after the reservation is gone.
        if (request->Operation == PciInterruptDisable || request->Operation == PciInterruptRelease) {
            return OS_EOK;
        }
        WARNING("PciMsixControl operation %u requires an active reservation", request->Operation);
        return OS_ENOENT;
    }

    switch (request->Operation) {
        case PciInterruptProgram:
            return __MsixProgram(access, *state, request);
        case PciInterruptEnable:
            return __MsixEnable(access, *state);
        case PciInterruptDisable:
            // No configuration was changed, or table restoration is complete.
            if ((*state)->Setup == PciMsixCreated || (*state)->Cleanup == PciMsixTableRestored) {
                return OS_EOK;
            }
            return __MsixStop(access, *state);
        case PciInterruptRelease:
            return __MsixRelease(access, state);
        default:
            ERROR("PciMsixControl unhandled operation %u", request->Operation);
            return OS_EINVALPARAMS;
    }
}

void
PciMsixUpdateCommand(
    _InOut_ struct PciMsixState* state,
    _In_    uint16_t             command)
{
    state->Command = (state->Command & ~MSIX_COMMAND_BITS) | (command & MSIX_COMMAND_BITS);
    if (state->Setup == PciMsixCreated) {
        state->Setup = PciMsixCommandChanged;
    }
}

uuid_t
PciMsixGetAllocation(
    _In_ const struct PciMsixState* state)
{
    return state->Allocation;
}

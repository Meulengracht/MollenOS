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
 * The SCI (System Control Interrupt) of x86 in deviced (stage A4, step 2 of
 * docs/acpi-device-bus-design.md, D8).
 *
 * The SCI is a level triggered line. It stays asserted while any PM1 fixed
 * event or GPE has both its status bit and its enable bit set. ACPICA's SCI
 * handler can't run in the kernel, so the work is split in three:
 *
 *   The fast handler (sci-registers.c) runs in the kernel when the line
 *   fires. It clears in hardware the enable bits of the events that have
 *   status, which drops the line, notes those bits as masked and signals
 *   deviced. It never calls ACPICA.
 *   The SCI job (sci.c) wakes up, runs ACPICA's SCI handler, and then gives
 *   the masked bits back to hardware.
 *   ACPICA reads and writes the enable registers through the OS layer
 *   (AcpiSciPortAccess). It always sees the enable values it wrote itself,
 *   whatever the fast handler has masked in hardware.
 *
 * sci-registers.c holds the register rules and the fast handler, without
 * ACPICA, so the host test (testing/acpi/sci_test.py) can run them against
 * a register model. sci.c sets the SCI up and runs the SCI job.
 */

#ifndef __FIRMWARE_ACPI_SCI_H__
#define __FIRMWARE_ACPI_SCI_H__

#include <ddk/io.h>
#include <os/osdefs.h>
#include <os/types/interrupt.h>
#include <stdatomic.h>
#include <threads.h>

// The event blocks of the FADT: PM1a and PM1b event, GPE0 and GPE1. Each is
// one I/O resource of the fast handler, in this order of use. A handler can
// have at most INTERRUPT_MAX_IO_RESOURCES (4), which is exactly this.
#define ACPI_SCI_MAX_BLOCKS 4

// The enable registers the fast handler watches: two PM1 registers (PM1a and
// PM1b) and one register per byte of GPE enable. A GPE block holds at most
// 255 bytes (the FADT length field is one byte), half of them status and
// half enable, so at most 127 registers per GPE block.
#define ACPI_SCI_MAX_REGISTERS (2 + 2 * 127)

/**
 * One enable register and its status register, in the same event block.
 * A PM1 register is 2 bytes wide, a GPE register 1 byte.
 *
 * Block, Width, StatusOffset, EnableOffset and Events are set before the
 * fast handler is enabled and never change after that.
 *
 *   Block        Index of the event block (the I/O resource of the fast
 *                handler, and the window in struct AcpiSciBlocks).
 *   Width        Width of both registers in bytes (1 or 2).
 *   StatusOffset Byte offset of the status register in the block.
 *   EnableOffset Byte offset of the enable register in the block.
 *   Events       The enable bits that belong to events that raise the SCI.
 *                For PM1 these are the five fixed events ACPICA handles
 *                (timer, global lock, power button, sleep button, RTC). Other
 *                PM1 enable bits, such as PCIEXP_WAKE_DIS, are never masked.
 *                For a GPE register all 8 bits are events.
 *   Shadow       The value ACPICA last wrote to the enable register. Only
 *                the OS layer writes it, on behalf of ACPICA.
 *   Masked       Enable bits that the fast handler has cleared in hardware
 *                and that are not given back yet.
 */
struct AcpiSciRegister {
    uint8_t           Block;
    uint8_t           Width;
    uint16_t          StatusOffset;
    uint16_t          EnableOffset;
    uint16_t          Events;
    _Atomic(uint16_t) Shadow;
    _Atomic(uint16_t) Masked;
};

/**
 * The page that deviced shares with the fast handler. deviced maps it as a
 * memory resource of the handler, so the kernel and deviced see the same
 * memory.
 *
 * The rules of the protocol. Hardware enable must end up as
 * Shadow & ~Masked for every register, and a pending event must never be
 * left enabled with nobody signalled (the line would storm), nor masked with
 * nobody signalled (the event would be lost).
 *
 * 1. The fast handler, for every register: reads status and the enable
 *    value in hardware. The pending bits are status & enable & Events. If
 *    there are any, it ORs them into Masked first, writes the enable value
 *    it read without the pending bits, and only then signals deviced. It
 *    reads the hardware enable value, not Shadow, to find pending events,
 *    because only hardware raises the line. A write of deviced that came
 *    between its read and its write is lost, and rule 3 makes deviced write
 *    again. It answers handled when anything was pending, and not handled
 *    otherwise, so a shared line still reaches the other devices.
 * 2. The fast handler raises Active on entry. When it has written, it
 *    raises Generation after its writes. Then it lowers Active.
 * 3. A userspace writer (an enable write of ACPICA, or the give-back) holds
 *    the write lock of deviced. It first changes Shadow or Masked, then:
 *    reads Generation, writes Shadow & ~Masked to hardware, waits until
 *    Active is 0 and reads Generation again. If Generation changed, a fast
 *    handler finished in between. It may have masked a bit after the value
 *    was computed and written to hardware before the writer did, so the
 *    writer writes again, until Generation stays the same.
 * 4. The SCI job takes the event counter before it reads anything, then
 *    runs ACPICA's handler, then gives back: it clears Masked and writes
 *    Shadow to hardware with rule 3. A bit that is still pending raises the
 *    line again, and the fast handler masks it again and signals again.
 * 5. ACPICA reads Shadow, not hardware, for the bytes of an enable
 *    register. So it sees a masked event as enabled and handles it.
 *
 *   Active      Number of fast handlers running now.
 *   Generation  Raised by every fast handler that wrote, when its writes
 *               are done.
 *   Handled     Number of fast handler runs that found an event.
 *   NotHandled  Number of runs that found none (another device on the line).
 *   Failures    Number of enable writes or signals that failed in the fast
 *               handler. The handler can't log, so the SCI job logs it.
 *   RegisterCount, Registers  The watched registers.
 */
struct AcpiSciShared {
    _Atomic(uint32_t)      Active;
    _Atomic(uint32_t)      Generation;
    _Atomic(uint32_t)      Handled;
    _Atomic(uint32_t)      NotHandled;
    _Atomic(uint32_t)      Failures;
    uint32_t               RegisterCount;
    struct AcpiSciRegister Registers[ACPI_SCI_MAX_REGISTERS];
};

/**
 * One event block as deviced sees it: the port range and the I/O space that
 * deviced registered and acquired for it. The fast handler gets the same
 * I/O space as a resource. Length 0 means the block is not used.
 */
struct AcpiSciBlock {
    uint16_t   Base;
    uint16_t   Length;
    DeviceIo_t Io;
};

/**
 * What deviced's side of the protocol needs: the shared page, the event
 * blocks, and the write lock that keeps userspace writers one at a time
 * (rule 3).
 */
struct AcpiSciState {
    struct AcpiSciShared* Shared;
    struct AcpiSciBlock   Blocks[ACPI_SCI_MAX_BLOCKS];
    uint32_t              BlockCount;
    mtx_t                 WriteLock;
};

/**
 * @brief The fast handler of the SCI. The kernel runs it in interrupt
 * context, with the shared page as memory resource 0 and the event blocks
 * as I/O resources 0 to 3. Follows rules 1 and 2 of struct AcpiSciShared.
 *
 * It must fit in one page from its entry point, must call nothing but the
 * function table (InterruptHandler_t in os/types/interrupt.h) and must not
 * use constant data of deviced, such as strings, which the kernel does not
 * map for it.
 *
 * @param table   The kernel's function table.
 * @param context The handler's resource table (InterruptResourceTable_t),
 *                with kernel addresses.
 * @return IRQSTATUS_HANDLED when an event was pending, IRQSTATUS_NOT_HANDLED
 *         when none was.
 */
__EXTERN irqstatus_t
AcpiSciFastHandler(
    _In_ InterruptFunctionTable_t* table,
    _In_ void*                     context);

/**
 * @brief Does one port access of ACPICA that falls in an event block. Reads
 * answer Shadow for the bytes of an enable register (rule 5). Writes store
 * those bytes in Shadow and then write hardware with rule 3. Other bytes,
 * such as status, are read and written as they are.
 *
 * @param state   The SCI state.
 * @param address First port of the access.
 * @param width   Access width in bits (8, 16 or 32).
 * @param value   The value to write, or receives the value read.
 * @param write   Non-zero for a write.
 * @return OS_EOK when the access was done, OS_ENOENT when it touches no
 *         event block or has another width, or OS_EINVALPARAMS when it only
 *         partly lies in one
 *         (refused with a log line, as the OS layer refuses partial
 *         overlaps).
 */
__EXTERN oserr_t
AcpiSciRegistersAccess(
    _In_    struct AcpiSciState* state,
    _In_    uint32_t             address,
    _In_    uint32_t             width,
    _InOut_ uint32_t*            value,
    _In_    int                  write);

/**
 * @brief Gives every masked bit back to hardware (rule 4). The SCI job calls
 * it after ACPICA's SCI handler has run.
 *
 * @param state The SCI state.
 */
__EXTERN void
AcpiSciRegistersGiveBack(
    _In_ struct AcpiSciState* state);

/**
 * The two steps of one round of the SCI job that are not register work.
 * TakeSignal takes the event counter the fast handler raised. RunHandler
 * runs ACPICA's SCI handler. Both get Context.
 */
struct AcpiSciRound {
    void  (*TakeSignal)(void* context);
    void  (*RunHandler)(void* context);
    void* Context;
};

/**
 * @brief Runs one round of the SCI job in the order of rule 4: take the
 * signal, run ACPICA's handler, give the masked bits back. The signal must
 * be taken before the give-back. Otherwise a fast handler could mask an
 * event and signal between the two, and the round would take that signal
 * while the bit stays masked, and the event would be lost.
 *
 * @param state The SCI state.
 * @param round The two other steps.
 */
__EXTERN void
AcpiSciRegistersRunRound(
    _In_ struct AcpiSciState*       state,
    _In_ const struct AcpiSciRound* round);

/**
 * The event that the fast handler signals and the SCI job waits on
 * (sci-event.c): an event descriptor and the I/O set that waits on it.
 */
struct AcpiSciEvent {
    int Descriptor;
    int Set;
};

/**
 * @brief Creates the event and its I/O set. The descriptor does not block,
 * so taking a counter that is not raised returns at once.
 *
 * @param event Receives the descriptors.
 * @return OS_EOK, or OS_EUNKNOWN (logged). On failure nothing stays open.
 */
__EXTERN oserr_t
AcpiSciEventCreate(
    _Out_ struct AcpiSciEvent* event);

/**
 * @brief Closes what AcpiSciEventCreate opened. Failures are logged.
 */
__EXTERN void
AcpiSciEventDestroy(
    _InOut_ struct AcpiSciEvent* event);

/**
 * @brief Waits until the fast handler has signalled. The SCI job calls it.
 *
 * @return OS_EOK when woken, or OS_EUNKNOWN when the wait failed (logged).
 */
__EXTERN oserr_t
AcpiSciEventWait(
    _In_ struct AcpiSciEvent* event);

/**
 * @brief Takes the event counter, so the next signal wakes the job again.
 * An empty counter is normal: a signal can come between the wakeup and this
 * call, and the job then sees its state in this round. Failures are logged.
 */
__EXTERN void
AcpiSciEventTake(
    _In_ struct AcpiSciEvent* event);

/**
 * @brief Prepares the SCI and starts the SCI job (sci.c). Only for a FADT
 * that is not hardware-reduced, on x86. AcpiNamespaceStart calls it on the
 * startup job, on the main unit, before the AML thread exists and so before
 * AcpiEnableSubsystem. It reads only the FADT, which the table step parsed,
 * and calls no other ACPICA code. The port window rule in sci.c says why it
 * runs there.
 *
 * Steps: check that every event block is in I/O ports; register and acquire
 * one window per block; fill the shared page and read the enable values
 * that firmware left into Shadow; reserve the SCI as a shared line with the
 * fast handler; enable it; start the SCI job. ACPICA's SCI handler is
 * installed later, inside AcpiEnableSubsystem (AcpiOsInstallInterruptHandler).
 * Until then the fast handler masks events and the SCI job keeps them masked.
 *
 * @return OS_EOK when the SCI is ready. OS_ENOTSUPPORTED when the platform
 *         has no SCI or an event block is not in I/O ports. Another error
 *         when a step failed. Every failure is logged, and the steps done so
 *         far are undone, so the caller can go on with events off.
 */
__EXTERN oserr_t
AcpiSciPrepare(void);

#endif //!__FIRMWARE_ACPI_SCI_H__

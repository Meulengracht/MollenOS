/**
 * Copyright 2023, Philip Meulengracht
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
 * Kernel Log
 * Buffer layout:
 * - Messages are stored as records (OSKernelLogRecord_t followed by the text)
 *   in one byte buffer. Every record starts on an 8 byte boundary.
 * - Head and Tail are byte positions that only ever grow. The offset in the
 *   buffer is the position masked with (Capacity - 1). Records between Tail
 *   and Head are valid. Because positions never go back, any saved position
 *   that is still >= Tail still points at the same record.
 * - A record never wraps around the end of the buffer. If it does not fit
 *   before the end, a padding record fills the rest of the buffer and the
 *   message starts at offset 0. Padding records have no sequence number.
 *
 * Printing:
 * - One CPU at a time prints. It starts at the output cursor and prints until
 *   it reaches Head, or until another CPU takes over. Interrupts are disabled on
 *   the printing CPU all this time.
 * - A CPU that adds a message while another CPU prints takes over. It waits until
 *   the other CPU has finished its current record, and then prints the rest,
 *   which includes its own message.
 * - Only one CPU waits. A third CPU that adds a message returns at once, because
 *   the waiting CPU prints that message as well.
 * - This keeps a CPU from printing forever. The other CPUs can add messages
 *   faster than the serial port takes them. The log then never gets empty, and a
 *   CPU that prints until it is empty never takes an interrupt again. All its
 *   threads stop, also the ones that sleep.
 *
 * The states of the printing (enum __LogOutputState), and who changes them:
 *   IDLE        -> PRINTING     A CPU that wants to print.
 *   PRINTING    -> IDLE         The printing CPU, when it is done.
 *   PRINTING    -> WAITED_FOR   Another CPU, which waits from then on.
 *   WAITED_FOR  -> HANDED_OVER  The printing CPU, after its current record. It
 *                               prints nothing more.
 *   HANDED_OVER -> PRINTING     The waiting CPU, which prints from then on.
 *
 * - The ring lock is only held while copying a record in or out, never while
 *   waiting on the serial port.
 * - The kernel only prints to the serial port. It never draws on the screen.
 *   The syslog service reads the log with LogRead and draws it there.
 */

#include <arch/cpu.h>
#include <arch/console.h>
#include <arch/irqstate.h>
#include <component/timer.h>
#include <debug.h>
#include <heap.h>
#include <log.h>
#include <memoryspace.h>
#include <spinlock.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <threading.h>

// Records start on this boundary. Positions and record sizes are multiples of it.
#define __LOG_RECORD_ALIGNMENT 8

// Level value that marks a padding record. Only Size and Level are valid in a
// padding record. It is never a valid enum OSSysLogLevel value.
#define __LOG_PADDING_LEVEL 0xFF

// How many times panic mode tries to take the ring lock before it gives up and
// prints the message without storing it.
#define __LOG_PANIC_LOCK_ATTEMPTS 100000

// Room for the timestamp and the "[level-core-thread] " prefix in a printed line.
#define __LOG_LINE_PREFIX_MAX 64

// Room for the line that reports dropped messages, with the largest count.
#define __LOG_DROPPED_LINE_MAX 96

enum __LogMode {
    __LOG_MODE_NORMAL,
    __LOG_MODE_PANIC
};

enum __LogOutputState {
    // No CPU prints. Any CPU may start.
    __LOG_OUTPUT_IDLE,

    // One CPU prints, and no other CPU waits.
    __LOG_OUTPUT_PRINTING,

    // One CPU prints, and another one waits. The printing CPU stops after its
    // current record.
    __LOG_OUTPUT_WAITED_FOR,

    // The CPU that printed has stopped, and the waiting CPU has not noticed yet.
    // Only the waiting CPU may leave this state.
    __LOG_OUTPUT_HANDED_OVER
};

/**
 * @brief The kernel log ring buffer and its output cursor.
 *
 * Data, Capacity, Tail, Head, TailSequence, HeadSequence and the Output*
 * cursor fields are protected by SyncObject.
 *
 * TailSequence is the sequence number of the oldest message in the buffer.
 * HeadSequence is the number the next message gets. The buffer is empty of
 * messages when they are equal.
 *
 * OutputPosition and OutputSequence point at the next record to print.
 * OutputDropped counts the messages that were dropped before they could be
 * printed, and is reported by the next print.
 *
 * OutputCore is the ID of the CPU that prints, or that printed last. Each CPU
 * stores its own ID when it starts to print. The code that prints can log a
 * message itself, and finds its own ID here. It must not wait then, as it would
 * wait for itself.
 */
typedef struct __KernelLog {
    Spinlock_t                     SyncObject;
    uint8_t*                       Data;
    size_t                         Capacity;
    uint64_t                       Tail;
    uint64_t                       Head;
    uint64_t                       TailSequence;
    uint64_t                       HeadSequence;
    uint64_t                       OutputPosition;
    uint64_t                       OutputSequence;
    uint64_t                       OutputDropped;
    _Atomic(enum __LogOutputState) OutputState;
    _Atomic(uuid_t)                OutputCore;
    _Atomic(enum __LogMode)        Mode;
} __KernelLog_t;

static const char* g_levelNames[] = {
    "trace",
    "debug",
    "warn",
    "error"
};

static __KernelLog_t g_kernelLog = { 0 };

// Declared as uint64_t so that the records inside are 8 byte aligned.
static uint64_t g_bootLogBuffer[LOG_BOOT_BUFFER_SIZE / sizeof(uint64_t)];

static inline size_t
__AlignRecordSize(
    _In_ size_t size)
{
    return (size + (__LOG_RECORD_ALIGNMENT - 1)) & ~((size_t)__LOG_RECORD_ALIGNMENT - 1);
}

static inline OSKernelLogRecord_t*
__RecordAt(
    _In_ __KernelLog_t* log,
    _In_ uint64_t       position)
{
    return (OSKernelLogRecord_t*)&log->Data[(size_t)position & (log->Capacity - 1)];
}

static inline const char*
__RecordText(
    _In_ const OSKernelLogRecord_t* record)
{
    return (const char*)record + sizeof(OSKernelLogRecord_t);
}

static void
__ResetLog(
    _In_ __KernelLog_t* log,
    _In_ void*          buffer,
    _In_ size_t         capacity)
{
    log->Data           = buffer;
    log->Capacity       = capacity;
    log->Tail           = 0;
    log->Head           = 0;
    log->TailSequence   = 0;
    log->HeadSequence   = 0;
    log->OutputPosition = 0;
    log->OutputSequence = 0;
    log->OutputDropped  = 0;
}

/**
 * @brief Removes the oldest record. The caller holds the ring lock, and the
 * buffer must hold at least one record (Tail != Head).
 */
static void
__DropOldestRecord(
    _In_ __KernelLog_t* log)
{
    OSKernelLogRecord_t* record = __RecordAt(log, log->Tail);

    if (record->Level != __LOG_PADDING_LEVEL) {
        log->TailSequence++;
    }
    log->Tail += record->Size;
}

/**
 * @brief Drops the oldest records until at least size bytes are free. The
 * caller holds the ring lock, and size must not exceed Capacity.
 */
static void
__MakeRoom(
    _In_ __KernelLog_t* log,
    _In_ size_t         size)
{
    while (log->Capacity - (size_t)(log->Head - log->Tail) < size) {
        __DropOldestRecord(log);
    }
}

/**
 * @brief Writes a record at Head and gives it the next sequence number. The
 * caller holds the ring lock. If the record does not fit between Head and the
 * end of the buffer, the rest of the buffer is filled with a padding record
 * first, so the record starts at offset 0.
 *
 * @param log    The log to write to.
 * @param source Level, CoreID, ThreadID and Timestamp of the message. The
 *               other header fields are filled in here.
 * @param text   Message text, source->Length bytes. No zero byte is stored.
 */
static void
__AppendRecord(
    _In_ __KernelLog_t*             log,
    _In_ const OSKernelLogRecord_t* source,
    _In_ const char*                text)
{
    OSKernelLogRecord_t* record;
    size_t               recordSize;
    size_t               bytesToEnd;

    recordSize = __AlignRecordSize(sizeof(OSKernelLogRecord_t) + source->Length);
    bytesToEnd = log->Capacity - ((size_t)log->Head & (log->Capacity - 1));
    if (bytesToEnd < recordSize) {
        // Positions are 8 byte aligned and Capacity is a power of two, so
        // bytesToEnd is at least 8, which is room for Size and Level.
        __MakeRoom(log, bytesToEnd);
        record        = __RecordAt(log, log->Head);
        record->Size  = (uint32_t)bytesToEnd;
        record->Level = __LOG_PADDING_LEVEL;
        log->Head    += bytesToEnd;
    }

    __MakeRoom(log, recordSize);
    record            = __RecordAt(log, log->Head);
    *record           = *source;
    record->Size      = (uint32_t)recordSize;
    record->Reserved  = 0;
    record->Sequence  = log->HeadSequence++;
    memcpy((char*)record + sizeof(OSKernelLogRecord_t), text, source->Length);
    log->Head += recordSize;
}

/**
 * @brief Returns the position of the first message record at or after
 * position, skipping padding records. Returns Head if there is none. The
 * caller holds the ring lock, and position must be between Tail and Head.
 */
static uint64_t
__SkipPadding(
    _In_ __KernelLog_t* log,
    _In_ uint64_t       position)
{
    while (position != log->Head) {
        OSKernelLogRecord_t* record = __RecordAt(log, position);
        if (record->Level != __LOG_PADDING_LEVEL) {
            break;
        }
        position += record->Size;
    }
    return position;
}

/**
 * @brief Takes the ring lock. In panic mode it gives up after a number of
 * attempts instead of waiting forever, because the holder may be stopped or
 * may be this CPU itself.
 *
 * @return OS_EOK when the lock is held, or OS_EBUSY in panic mode when it
 *         could not be taken.
 */
static oserr_t
__LockLog(void)
{
    if (atomic_load(&g_kernelLog.Mode) == __LOG_MODE_NORMAL) {
        SpinlockAcquireIrq(&g_kernelLog.SyncObject);
        return OS_EOK;
    }

    for (int i = 0; i < __LOG_PANIC_LOCK_ATTEMPTS; i++) {
        if (SpinlockTryAcquireIrq(&g_kernelLog.SyncObject) == OS_EOK) {
            return OS_EOK;
        }
    }
    return OS_EBUSY;
}

static inline void
__UnlockLog(void)
{
    SpinlockReleaseIrq(&g_kernelLog.SyncObject);
}

/**
 * @brief Tells whether the serial port is set up. Until it is, messages stay
 * in the buffer and the output cursor does not move, so they are printed once
 * the port exists. Systems without a serial port only store messages, for the
 * syslog service to read.
 */
static int
__SerialAvailable(void)
{
    return (ArchConsoleGetTerminal()->AvailableOutputs & VIDEO_UART) != 0;
}

static const char*
__LevelName(
    _In_ unsigned int level)
{
    if (level >= sizeof(g_levelNames) / sizeof(g_levelNames[0])) {
        return "unknown";
    }
    return g_levelNames[level];
}

static void
__WriteToSerial(
    _In_ const char* line)
{
    if (!__SerialAvailable()) {
        return;
    }

    for (int i = 0; line[i]; i++) {
        ArchConsoleSerialPutChar(line[i]);
    }
}

/**
 * @brief Formats one message as a line and writes it to the serial port. The
 * format matches the one the boot tests read from serial:
 * "<milliseconds> [<level>-<core>-<thread>] <text>".
 *
 * @param record Header of the message.
 * @param text   Zero terminated message text.
 */
static void
__PrintRecord(
    _In_ const OSKernelLogRecord_t* record,
    _In_ const char*                text)
{
    char line[OSKERNELLOG_MESSAGE_MAX + __LOG_LINE_PREFIX_MAX];

    // snprintf always ends the line with a zero byte, and cuts it off if the
    // prefix is longer than expected.
    snprintf(
        &line[0],
        sizeof(line),
        "%09llu [%s-%u-%u] %s\n",
        (unsigned long long)(record->Timestamp / NSEC_PER_MSEC),
        __LevelName(record->Level),
        record->CoreID,
        record->ThreadID,
        text
    );
    __WriteToSerial(&line[0]);
}

static void
__PrintDropped(
    _In_ uint64_t dropped)
{
    char line[__LOG_DROPPED_LINE_MAX];

    snprintf(
        &line[0],
        sizeof(line),
        "[log] %llu messages were dropped before they were printed\n",
        (unsigned long long)dropped
    );
    __WriteToSerial(&line[0]);
}

/**
 * @brief Moves the output cursor to the oldest record if the record it points
 * at was dropped, and adds the skipped messages to OutputDropped. The caller
 * holds the ring lock.
 */
static void
__UpdateOutputCursor(
    _In_ __KernelLog_t* log)
{
    if (log->OutputPosition >= log->Tail) {
        return;
    }
    log->OutputDropped  += log->TailSequence - log->OutputSequence;
    log->OutputPosition  = log->Tail;
    log->OutputSequence  = log->TailSequence;
}

/**
 * @brief Copies the next unprinted record out of the buffer and moves the
 * output cursor past it.
 *
 * @param record  Receives the record header.
 * @param text    Receives the zero terminated text. Must hold
 *                OSKERNELLOG_MESSAGE_MAX + 1 bytes.
 * @param dropped Receives the number of messages dropped before they were
 *                printed, since the last call that reported any.
 * @return OS_EOK when a record was copied, OS_ENOENT when all records are
 *         printed, or OS_EBUSY in panic mode when the ring lock could not be
 *         taken.
 */
static oserr_t
__TakeNextOutputRecord(
    _Out_ OSKernelLogRecord_t* record,
    _Out_ char*                text,
    _Out_ uint64_t*            dropped)
{
    OSKernelLogRecord_t* stored;
    oserr_t              status;

    status = __LockLog();
    if (status != OS_EOK) {
        return status;
    }

    __UpdateOutputCursor(&g_kernelLog);
    *dropped = g_kernelLog.OutputDropped;
    g_kernelLog.OutputDropped = 0;

    g_kernelLog.OutputPosition = __SkipPadding(&g_kernelLog, g_kernelLog.OutputPosition);
    if (g_kernelLog.OutputPosition == g_kernelLog.Head) {
        __UnlockLog();
        return OS_ENOENT;
    }

    stored  = __RecordAt(&g_kernelLog, g_kernelLog.OutputPosition);
    
    *record = *stored;
    memcpy(text, __RecordText(stored), stored->Length);
    text[stored->Length] = '\0';

    g_kernelLog.OutputPosition += stored->Size;
    g_kernelLog.OutputSequence  = stored->Sequence + 1;
    __UnlockLog();
    return OS_EOK;
}

/**
 * @brief Prints records until all are printed, or until another CPU waits to
 * take over. The caller must be the only CPU printing (it holds OutputState), or
 * the system must be in panic mode. Panic mode always prints everything.
 */
static void
__PrintPendingRecords(void)
{
    OSKernelLogRecord_t record;
    char                text[OSKERNELLOG_MESSAGE_MAX + 1];
    uint64_t            dropped;

    while (__SerialAvailable()) {
        oserr_t status = __TakeNextOutputRecord(&record, &text[0], &dropped);
        if (dropped != 0) {
            __PrintDropped(dropped);
        }
        if (status != OS_EOK) {
            // OS_ENOENT means everything is printed. OS_EBUSY only happens in
            // panic mode, and then the caller prints its own message directly.
            break;
        }
        __PrintRecord(&record, &text[0]);

        // Another CPU waits, so leave the rest to it.
        if (atomic_load(&g_kernelLog.OutputState) == __LOG_OUTPUT_WAITED_FOR &&
            atomic_load(&g_kernelLog.Mode) == __LOG_MODE_NORMAL) {
            break;
        }
    }
}

/**
 * @brief Makes the calling CPU the printing CPU. When another CPU prints, waits
 * until that one has finished its current record.
 *
 * Call with interrupts disabled, and keep them disabled until __EndOutput has
 * returned. An interrupt handler of this CPU could otherwise log a message and
 * wait for the code that it interrupted.
 *
 * @return OS_EOK when this CPU prints now. The caller must call __EndOutput.
 *         OS_EBUSY when it must not print. The message of the caller is then
 *         printed by the CPU that prints or waits, or by the panic code.
 */
static oserr_t
__BeginOutput(void)
{
    enum __LogOutputState state = __LOG_OUTPUT_IDLE;

    while (!atomic_compare_exchange_strong(&g_kernelLog.OutputState, &state, __LOG_OUTPUT_PRINTING)) {
        // Another CPU waits already, and it has not started to print yet. Our
        // message was added before we got here, so that CPU will find it.
        if (state != __LOG_OUTPUT_PRINTING) {
            return OS_EBUSY;
        }

        // This CPU prints, and the code that prints has logged a message. The
        // loop in __PrintPendingRecords finds it after the current record. An
        // old value here can only name this CPU if the other one has not started
        // to print yet, and then that one finds our message.
        if (atomic_load(&g_kernelLog.OutputCore) == ArchProcessorCoreId()) {
            return OS_EBUSY;
        }

        if (atomic_compare_exchange_strong(&g_kernelLog.OutputState, &state, __LOG_OUTPUT_WAITED_FOR)) {
            while (atomic_load(&g_kernelLog.OutputState) != __LOG_OUTPUT_HANDED_OVER) {
                // In a panic the printing CPU may never finish its record.
                if (atomic_load(&g_kernelLog.Mode) == __LOG_MODE_PANIC) {
                    return OS_EBUSY;
                }

                // A CPU that unmaps memory waits until every other CPU has
                // answered. We do not get its interrupt here, so look for a
                // request ourselves, as SpinlockAcquire does.
                MemorySpaceSyncProcessPending();
            }
            atomic_store(&g_kernelLog.OutputState, __LOG_OUTPUT_PRINTING);
            break;
        }

        // The other CPU stopped printing in the meantime, or a third CPU waits
        // now. Look at the state again from the start.
        state = __LOG_OUTPUT_IDLE;
    }
    atomic_store(&g_kernelLog.OutputCore, ArchProcessorCoreId());
    return OS_EOK;
}

/**
 * @brief Ends the printing of this CPU. If another CPU waits, that one prints from
 * now on. Call only after __BeginOutput returned OS_EOK.
 */
static void
__EndOutput(void)
{
    enum __LogOutputState expected = __LOG_OUTPUT_PRINTING;

    if (atomic_compare_exchange_strong(&g_kernelLog.OutputState, &expected, __LOG_OUTPUT_IDLE)) {
        return;
    }

    // The state is WAITED_FOR, the only change another CPU makes to PRINTING.
    atomic_store(&g_kernelLog.OutputState, __LOG_OUTPUT_HANDED_OVER);
}

/**
 * @brief Prints the records that are not printed yet, until all are printed or
 * another CPU takes over.
 *
 * Flow:
 * 1. Disable interrupts. This thread can then not be moved off the CPU while
 *    another CPU waits for it.
 * 2. Become the printing CPU, which can mean to wait for one record of another
 *    CPU. Return if a third CPU waits already.
 * 3. Print.
 * 4. Give the printing up, or hand it to the CPU that waits. This must come before
 *    interrupts are enabled again.
 *
 * No message stays behind unprinted. A CPU adds its message to the buffer first and
 * looks at OutputState second. It then either prints the message itself or leaves
 * it to a CPU that has not looked for its next record yet.
 */
static void
__FlushOutput(void)
{
    irqstate_t irqState;

    irqState = ArchIrqStateDisable();
    if (__BeginOutput() == OS_EOK) {
        __PrintPendingRecords();
        __EndOutput();
    }
    ArchIrqStateRestore(irqState);
}

void
LogInitialize(void)
{
    SpinlockConstruct(&g_kernelLog.SyncObject);
    __ResetLog(&g_kernelLog, &g_bootLogBuffer[0], LOG_BOOT_BUFFER_SIZE);
    atomic_store(&g_kernelLog.OutputState, __LOG_OUTPUT_IDLE);
    atomic_store(&g_kernelLog.Mode, __LOG_MODE_NORMAL);

#ifdef __OSCONFIG_HAS_UART
    oserr_t status = ArchConsoleSerialInitialize();
    if (status != OS_EOK) {
        WARNING("LogInitialize failed to initialize serial output: %u", status);
    }
#endif
}

void
LogInitializeFull(void)
{
    __KernelLog_t upgraded = { 0 };
    void*         buffer;
    uint64_t      position;

    buffer = kmalloc(LOG_FULL_BUFFER_SIZE);
    if (buffer == NULL) {
        WARNING("LogInitializeFull failed to allocate %u bytes, the log stays in the %u byte boot buffer",
                LOG_FULL_BUFFER_SIZE, LOG_BOOT_BUFFER_SIZE);
        return;
    }

    // Copy the records over in order. The new buffer is larger than the boot
    // buffer, so nothing is dropped and no padding is needed. Starting the new
    // sequence count at TailSequence gives every record its old number again.
    SpinlockAcquireIrq(&g_kernelLog.SyncObject);
    __UpdateOutputCursor(&g_kernelLog);
    __ResetLog(&upgraded, buffer, LOG_FULL_BUFFER_SIZE);
    upgraded.TailSequence   = g_kernelLog.TailSequence;
    upgraded.HeadSequence   = g_kernelLog.TailSequence;
    upgraded.OutputSequence = g_kernelLog.OutputSequence;
    upgraded.OutputDropped  = g_kernelLog.OutputDropped;

    position = __SkipPadding(&g_kernelLog, g_kernelLog.Tail);
    while (position != g_kernelLog.Head) {
        OSKernelLogRecord_t* record = __RecordAt(&g_kernelLog, position);
        if (record->Sequence == g_kernelLog.OutputSequence) {
            upgraded.OutputPosition = upgraded.Head;
        }
        __AppendRecord(&upgraded, record, __RecordText(record));
        position = __SkipPadding(&g_kernelLog, position + record->Size);
    }

    // When everything was printed, the cursor waits at the new Head.
    if (g_kernelLog.OutputSequence == g_kernelLog.HeadSequence) {
        upgraded.OutputPosition = upgraded.Head;
    }

    g_kernelLog.Data           = upgraded.Data;
    g_kernelLog.Capacity       = upgraded.Capacity;
    g_kernelLog.Tail           = upgraded.Tail;
    g_kernelLog.Head           = upgraded.Head;
    g_kernelLog.TailSequence   = upgraded.TailSequence;
    g_kernelLog.HeadSequence   = upgraded.HeadSequence;
    g_kernelLog.OutputPosition = upgraded.OutputPosition;
    g_kernelLog.OutputSequence = upgraded.OutputSequence;
    g_kernelLog.OutputDropped  = upgraded.OutputDropped;
    SpinlockReleaseIrq(&g_kernelLog.SyncObject);
}

void
LogFlush(void)
{
    __FlushOutput();
}

void
LogEnterPanicMode(void)
{
    atomic_store(&g_kernelLog.Mode, __LOG_MODE_PANIC);

    // The printing CPU may have stopped, or may be this CPU, so do not wait
    // for OutputState. Print whatever has not been printed yet.
    __PrintPendingRecords();
}

void
LogAppendMessage(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    OSKernelLogRecord_t record = { 0 };
    char                text[OSKERNELLOG_MESSAGE_MAX + 1];
    va_list             arguments;
    tick_t              timestamp;
    int                 written;

    if (format == NULL) {
        return;
    }

    // Format before taking the ring lock, so the lock is held only for the copy.
    va_start(arguments, format);
    written = vsnprintf(&text[0], sizeof(text), format, arguments);
    va_end(arguments);
    if (written < 0) {
        written = 0;
        text[0] = '\0';
    } else if (written > OSKERNELLOG_MESSAGE_MAX) {
        written = OSKERNELLOG_MESSAGE_MAX;
    }

    SystemTimerGetTimestamp(&timestamp);
    record.Length    = (uint16_t)written;
    record.Level     = (uint8_t)level;
    record.CoreID    = (uint32_t)ArchProcessorCoreId();
    record.ThreadID  = (uint32_t)ThreadCurrentHandle();
    record.Timestamp = (uint64_t)timestamp;

    if (__LockLog() != OS_EOK) {
        // Panic mode, and the lock is stuck. Print the message so it is seen,
        // even though it cannot be stored.
        __PrintRecord(&record, &text[0]);
        return;
    }
    __AppendRecord(&g_kernelLog, &record, &text[0]);
    __UnlockLog();

    if (atomic_load(&g_kernelLog.Mode) == __LOG_MODE_PANIC) {
        __PrintPendingRecords();
        return;
    }
    __FlushOutput();
}

oserr_t
LogRead(
    _In_  uint64_t                 sequence,
    _In_  void*                    buffer,
    _In_  size_t                   bufferSize,
    _Out_ OSKernelLogReadResult_t* result)
{
    uint8_t* output = buffer;
    size_t   bytesRead = 0;
    uint64_t dropped = 0;
    uint64_t position;
    oserr_t  status;

    if (buffer == NULL || result == NULL) {
        return OS_EINVALPARAMS;
    }

    status = __LockLog();
    if (status != OS_EOK) {
        return status;
    }

    if (sequence > g_kernelLog.HeadSequence) {
        __UnlockLog();
        return OS_EINVALPARAMS;
    }
    if (sequence < g_kernelLog.TailSequence) {
        dropped  = g_kernelLog.TailSequence - sequence;
        sequence = g_kernelLog.TailSequence;
    }

    // Records are found by walking from the oldest one. Readers pass only a
    // sequence number, so the kernel never has to trust a position from them.
    position = __SkipPadding(&g_kernelLog, g_kernelLog.Tail);
    while (position != g_kernelLog.Head) {
        OSKernelLogRecord_t* record = __RecordAt(&g_kernelLog, position);
        size_t               outputSize;

        if (record->Sequence >= sequence) {
            outputSize = __AlignRecordSize(sizeof(OSKernelLogRecord_t) + record->Length);
            if (outputSize > bufferSize - bytesRead) {
                break;
            }
            memcpy(&output[bytesRead], record, sizeof(OSKernelLogRecord_t) + record->Length);
            ((OSKernelLogRecord_t*)&output[bytesRead])->Size = (uint32_t)outputSize;
            bytesRead += outputSize;
            sequence   = record->Sequence + 1;
        }
        position = __SkipPadding(&g_kernelLog, position + record->Size);
    }

    if (bytesRead == 0 && sequence != g_kernelLog.HeadSequence) {
        status = OS_EBUFFER;
    }
    __UnlockLog();

    // The syslog service reads this flag to decide whether it sends the log
    // to a serial port through a driver. Without it every line would be
    // printed twice on a port that the kernel also writes to.
    result->NextSequence = sequence;
    result->Dropped      = dropped;
    result->BytesRead    = (uint32_t)bytesRead;
    result->Flags        = __SerialAvailable() ? OSKERNELLOG_READ_SERIAL_CONSOLE : 0;
    return status;
}

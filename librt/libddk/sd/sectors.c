/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * Sector I/O on a ready SD card. See sectors.h.
 *
 * One operation is the step table g_sectorSteps at the end of this file, run
 * by the step sequence runner (sequence.h). It has four rows:
 *
 * 1. Tuning again, only when the card layer wants a new tuning
 *    (SDCardTuningWanted in card.h): the host asked for one, or an earlier
 *    request failed with a CRC error. Skipped otherwise. A failed tuning
 *    fails the operation without a data command.
 * 2. The data command. CMD17 or CMD18 for a read, CMD24 or CMD25 for a write.
 *    One sector needs no stop command. Several sectors end with CMD12, which
 *    the controller sends by itself (Auto CMD12) on hosts that require it,
 *    and the host engine sends otherwise. A read ends here.
 * 3. Write only: CMD13 until the card is back in the transfer state with
 *    READY_FOR_DATA set. The card may still be storing the blocks after the
 *    host has seen the end of the data phase. Only then is the write complete.
 * 4. Failed read only: CMD13 to see whether the card is back in the transfer
 *    state. If it is, the read goes back to row 1, at most __READ_RETRY_LIMIT
 *    times. So after a read with a CRC error the order is: CMD13, tuning,
 *    the read again.
 *
 * The order of rows 1 and 2 matters. A skipped tuning row and a tuning that
 * succeeded both go on with the next row (SDVerdictNext()), which must be
 * the data command. Rows 3 and 4 are reached only by a named GoTo, so their
 * place in the table does not decide what runs. No tuning runs between a
 * write and its CMD13 loop, because the card is still programming the data
 * then. Row 3 only goes back to itself, never to row 1.
 *
 * A CRC error in any command of the operation makes a card with a tuning
 * result want a new one (SDResultHasCrcError in host.h), as in Linux's
 * mmc_request_done. A write that failed is still not sent again (see
 * below). The new tuning then runs at the start of the next operation. The
 * storage adapter (storage.c) runs one operation for each chunk of a storage
 * request, so a request of several chunks is tuned again between two chunks.
 * That limits the time at a stale sampling point to one chunk.
 *
 * A write is never sent twice. After an error the card may have stored some
 * of the blocks and not others, so the outcome is unknown. The error is
 * reported, no sector of the run is counted, and the caller decides what to
 * do next.
 *
 * The same table serves MMC and eMMC devices. CMD12, CMD13, CMD17, CMD18,
 * CMD24 and CMD25 have the same numbers and answers there. Two things differ
 * and depend on SDCard_t.Kind: the card status bits that are errors
 * (SDCardR1ErrorMask), and the data timeouts (__BlockAccessUs).
 *
 * Section numbers in parentheses refer to the SD Physical Layer Simplified
 * Specification, unless they name JESD84-B51, the JEDEC eMMC standard.
 */

#include <os/syslog.h>
#include <ddk/sd/sd_commands.h>
#include <ddk/sd/sectors.h>

// Data timeouts (4.6.2). A high capacity card (SDHC, SDXC) has fixed limits:
// 100 ms to start sending each read block, and 250 ms (SDHC) or 500 ms (SDXC)
// to store each written block. Both use 500 ms here, because the CSD does not
// tell SDHC from SDXC.
#define __READ_ACCESS_HIGH_CAPACITY_US  100000U
#define __WRITE_ACCESS_HIGH_CAPACITY_US 500000U
// A standard capacity card (SDSC) has limits from its CSD: 100 times the
// typical read access time (TAAC plus NSAC clock cycles), and for writes that
// times 2^R2W_FACTOR. The specification caps them at 100 ms and 250 ms.
#define __ACCESS_TIME_MULTIPLIER        100U
#define __READ_ACCESS_STANDARD_LIMIT_US  100000U
#define __WRITE_ACCESS_STANDARD_LIMIT_US 250000U
// NSAC counts in units of 100 clock cycles.
#define __NSAC_CLOCK_UNIT               100U
// R2W_FACTOR values 6 and 7 are reserved. A larger value is treated as 5.
#define __R2W_FACTOR_MAXIMUM            5U
// An MMC device has limits from its CSD as well, with a multiplier of 10
// instead of 100: a read may take 10 times the typical read access time
// (TAAC plus NSAC clock cycles), and a write that times 2^R2W_FACTOR
// (JESD84-B51 7.3, the CSD fields TAAC, NSAC and R2W_FACTOR). The standard
// gives no upper cap. Linux computes the same in mmc_set_data_timeout
// (drivers/mmc/core/core.c, v6.18). This applies to byte and sector
// addressed devices. A sector addressed device is never given less than the
// fixed limits of a high capacity SD card above, because its CSD may name a
// short access time while the device can still stall longer for its own
// housekeeping.
#define __MMC_ACCESS_TIME_MULTIPLIER    10U

// The limits above apply to each block, and a run can have thousands. The
// summed access time of a run is capped at SD_SECTOR_ACCESS_TOTAL_LIMIT_US
// (see sectors.h for why).
// Room for a worker that wakes late, added once to every data timeout.
#define __DATA_TIMEOUT_MARGIN_US        20000U

// Wait between CMD13 attempts while a written card is still programming.
// The write limits above are 250 to 500 ms, so 1 ms notices the end of the
// write soon after it happens, and even a card that needs the whole limit
// costs at most 500 CMD13 commands. The budget for the whole wait is the
// card's write limit for one block, counted from these delays alone, as card
// setup counts its ACMD41 wait.
#define __PROGRAM_POLL_DELAY_US         1000U

// A failed read is sent again at most this many times, after CMD13 has shown
// that the card is back in the transfer state. Two more attempts get past a
// short disturbance such as a CRC error from noise on the bus. A card that
// keeps failing then reaches the slot's recovery (CMD13 and a new card setup)
// without a long wait.
#define __READ_RETRY_LIMIT              2U

// The time the bytes take on the bus is counted this many times in the data
// timeout. The bus time alone leaves out what each block adds (start bit,
// CRC, end bit and the gaps between blocks), and a host may run the card
// clock below the rate in SDCard_t.ClockHz while it waits for buffer space.
// Twice the bus time covers both.
#define __BUS_TIME_FACTOR               2U

// Name of the sector sequence, which the runner logs with a failed step, by
// the kind of card and the direction.
static const char* const g_sequenceNames[][2] = {
    [SDCardKindSd]  = { "SD read",  "SD write" },
    [SDCardKindMmc] = { "MMC read", "MMC write" },
};

// Rows of g_sectorSteps, in table order. GoTo verdicts use these names.
// __StepData must follow __StepTuning (see the top of this file).
enum __SectorStep {
    __StepTuning,
    __StepData,
    __StepProgramStatus,
    __StepReadStatus,
    __StepCount
};

/////////////////////////////////////////////////////////////////////////////
// Helpers shared by the steps.

static uint8_t
__DataOpcode(
    _In_ const SDSectorIo_t* io)
{
    if (io->Direction == SDDataRead) {
        return io->SectorCount == 1 ? SD_CMD_READ_SINGLE_BLOCK : SD_CMD_READ_MULTIPLE_BLOCK;
    }
    return io->SectorCount == 1 ? SD_CMD_WRITE_BLOCK : SD_CMD_WRITE_MULTIPLE_BLOCK;
}

// One sector needs no stop command. Several end with CMD12, sent by the
// controller itself on hosts that require Auto CMD12 and by the host engine
// otherwise.
static enum SDStopPolicy
__StopPolicy(
    _In_ const SDSectorIo_t* io)
{
    if (io->SectorCount == 1) {
        return SDStopNone;
    }
    if ((io->Card->Host->Limits.Flags & SD_HOST_FLAG_AUTO_CMD12_REQUIRED) != 0) {
        return SDStopAutoCmd12;
    }
    return SDStopCmd12;
}

// Sectors the host has proven after a failed data command. A write counts
// none, because the card may not have stored a block even when the host saw
// it leave. A read counts the leading run the host confirmed, unless the card
// reported an error, which is stronger evidence than the host's progress.
static uint32_t
__ConfirmedAfterFailure(
    _In_ const SDSectorIo_t* io,
    _In_ const SDResult_t*   result)
{
    uint64_t sectors;

    if (io->Direction == SDDataWrite || result->CardErrors != 0) {
        return 0;
    }
    sectors = result->ConfirmedBytes / SD_SECTOR_SIZE;
    return sectors < io->SectorCount ? (uint32_t)sectors : io->SectorCount;
}

// A read is worth sending again after a transport error (timeout or CRC,
// end bit and DMA faults) while attempts are left. An error the card itself
// reports, a removed card and a cancelled request are not.
static bool
__ShouldRetryRead(
    _In_ const SDSectorIo_t* io,
    _In_ const SDResult_t*   result)
{
    if (io->Direction != SDDataRead || result->CardErrors != 0) {
        return false;
    }
    if (result->Status != OS_ETIMEOUT && result->Status != OS_EDEVFAULT) {
        return false;
    }
    return io->ReadAttempts <= __READ_RETRY_LIMIT;
}

// A CRC error can mean that the host samples at a point that no longer
// works. A card with a tuning result then gets a new tuning before its next
// data command.
static void
__NoteCrcError(
    _In_ SDSectorIo_t*     io,
    _In_ const SDResult_t* result)
{
    if (!SDResultHasCrcError(result)) {
        return;
    }
    if (SDCardWantRetune(io->Card)) {
        TRACE("%s: CRC error (transport 0x%x), tuning again before the next data command",
              SDCardLogName(io->Card), result->TransportErrors);
    }
}

/////////////////////////////////////////////////////////////////////////////
// Tuning again.

// The tuning request of setup (SDCardPrepareTuning), at the timing the card
// runs at. Runs only when a new tuning is wanted (SDCardTuningWanted).
// - Success: the host samples at its new point (SDCardTuningTuned). Go on
//   with the data command in the next row.
// - Failure: the host samples at its untuned point (host.h), so the card has
//   no tuning result (SDCardTuningNone). No data command is sent, and the
//   operation fails with the tuning's error. The caller's recovery then sets
//   the card up again, which tunes it.
static SDStart_t
__TuningStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDSectorIo_t* io = context;

    if (io->Card->Tuning != SDCardTuningWanted) {
        return SDStartSkip();
    }
    NOTICE("%s: tuning the host's sampling point again for %s",
           SDCardLogName(io->Card), SDCardTimingText(io->Card->Timing));
    SDCardPrepareTuning(io->Card, request);
    return SDStartSubmit();
}

static SDVerdict_t
__TuningFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    SDSectorIo_t* io = context;

    if (result->Status == OS_EOK) {
        io->Card->Tuning = SDCardTuningTuned;
        return SDVerdictNext();
    }
    io->Card->Tuning = SDCardTuningNone;
    WARNING("%s: tuning again for %s failed: %u, the host samples at its untuned point",
            SDCardLogName(io->Card), SDCardTimingText(io->Card->Timing), result->Status);
    return SDVerdictFail(result->Status);
}

/////////////////////////////////////////////////////////////////////////////
// The data command.

// CMD17, CMD18, CMD24 or CMD25. Moves the run of sectors through the mapped
// segments (R1). The argument is the address checked in SDSectorIoStart.
// - Success on a read: every sector is confirmed. End the operation.
// - Success on a write: go on with the CMD13 programming check.
// - Failed read with a transport error and attempts left: check the card
//   state with CMD13 first.
// - Any other failure: count what the host proved (nothing for a write) and
//   fail with the error. A card error in the response becomes OS_EDEVFAULT.
static SDStart_t
__DataStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDSectorIo_t* io = context;

    if (io->Direction == SDDataRead) {
        io->ReadAttempts++;
    }
    io->SectorsConfirmed = 0;

    request->Opcode = __DataOpcode(io);
    request->Argument = io->Address;
    request->ResponseType = SDResponseR1;
    request->CardErrorMask = SDCardR1ErrorMask(io->Card);
    request->CommandTimeoutUs = SD_CARD_COMMAND_TIMEOUT_US;
    request->DataTimeoutUs = io->DataTimeoutUs;
    request->Direction = io->Direction;
    request->StopPolicy = __StopPolicy(io);
    request->BlockSize = SD_SECTOR_SIZE;
    request->BlockCount = io->SectorCount;
    request->Data = io->Data;
    return SDStartSubmit();
}

static SDVerdict_t
__DataFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    SDSectorIo_t* io = context;
    oserr_t       oserr;

    __NoteCrcError(io, result);
    oserr = SDResultR1Status(result);
    if (oserr == OS_EOK) {
        if (io->Direction == SDDataRead) {
            io->SectorsConfirmed = io->SectorCount;
            return SDVerdictEndSuccess();
        }
        return SDVerdictGoTo(__StepProgramStatus, 0);
    }

    io->SectorsConfirmed = __ConfirmedAfterFailure(io, result);
    if (__ShouldRetryRead(io, result)) {
        WARNING("%s: read of %u sectors at sector %llu failed (attempt %u): %u, transport 0x%x",
                SDCardLogName(io->Card), io->SectorCount, (unsigned long long)io->FirstSector, io->ReadAttempts,
                result->Status, result->TransportErrors);
        io->ReadFailure = oserr;
        return SDVerdictGoTo(__StepReadStatus, 0);
    }
    return SDVerdictFail(oserr);
}

/////////////////////////////////////////////////////////////////////////////
// Programming check after a write.

// The card is still storing the written blocks. Ask again after a short
// delay until the budget is used up, then fail the write with a timeout.
static SDVerdict_t
__RetryProgramStatus(
    _In_ SDSectorIo_t* io)
{
    if (io->ProgramWaitedUs >= io->ProgramBudgetUs) {
        return SDVerdictFail(OS_ETIMEOUT);
    }
    io->ProgramWaitedUs += __PROGRAM_POLL_DELAY_US;
    return SDVerdictGoTo(__StepProgramStatus, __PROGRAM_POLL_DELAY_US);
}

// CMD13 SEND_STATUS after a write. Reached only through the GoTo in
// __DataFinish. The card status (R1) says whether the card has finished
// storing the blocks (4.3.4 and 4.10.1).
// - Transfer state with READY_FOR_DATA: the write is complete and every
//   sector is confirmed. End the operation.
// - Programming or receive state, or READY_FOR_DATA still clear: wait 1 ms
//   and ask again, within the card's write limit for one block.
// - An error bit in the status: the card failed to store the data. Fail.
// - Any other state, or a transport error: the outcome is unknown. Fail.
static SDStart_t
__ProgramStatusStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDSectorIo_t* io = context;

    SDCardPrepareStatus(io->Card, request);
    return SDStartSubmit();
}

static SDVerdict_t
__ProgramStatusFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    SDSectorIo_t* io = context;
    uint32_t      status = result->Response[0];
    uint32_t      state = SD_R1_CURRENT_STATE(status);
    oserr_t       oserr;

    __NoteCrcError(io, result);
    oserr = SDResultR1Status(result);
    if (oserr != OS_EOK) {
        ERROR("%s: write of %u sectors at sector %llu not stored, card status 0x%08x, errors 0x%08x: %u",
              SDCardLogName(io->Card), io->SectorCount, (unsigned long long)io->FirstSector, status, result->CardErrors, oserr);
        return SDVerdictFail(oserr);
    }
    if (SDCardReadyForData(status)) {
        io->SectorsConfirmed = io->SectorCount;
        return SDVerdictEndSuccess();
    }
    if (state == SD_STATE_PROGRAM || state == SD_STATE_RECEIVE || state == SD_STATE_TRANSFER) {
        return __RetryProgramStatus(io);
    }
    ERROR("%s: card in state %u after a write of %u sectors at sector %llu",
          SDCardLogName(io->Card), state, io->SectorCount, (unsigned long long)io->FirstSector);
    return SDVerdictFail(OS_EPROTOCOL);
}

/////////////////////////////////////////////////////////////////////////////
// Card state check before a read is sent again.

// CMD13 SEND_STATUS after a failed read. Reached only through the GoTo in
// __DataFinish. The host has already sent CMD12 after a failed multiple
// block read, so a card that recovered is back in the transfer state.
// - Transfer state with READY_FOR_DATA and no error bit: send the read
//   again, from the tuning row, which tunes first when a new tuning is
//   wanted.
// - Anything else: fail with the error of the read, which is the cause.
static SDStart_t
__ReadStatusStart(
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    SDSectorIo_t* io = context;

    SDCardPrepareStatus(io->Card, request);
    return SDStartSubmit();
}

static SDVerdict_t
__ReadStatusFinish(
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    SDSectorIo_t* io = context;
    oserr_t       oserr;

    __NoteCrcError(io, result);
    oserr = SDResultR1Status(result);
    if (oserr != OS_EOK || !SDCardReadyForData(result->Response[0])) {
        ERROR("%s: card not ready after a failed read (status 0x%08x, %u), not sending it again",
              SDCardLogName(io->Card), result->Response[0], oserr);
        return SDVerdictFail(io->ReadFailure);
    }

    // The tuning row runs first when a new tuning is wanted, for example
    // after a CRC error of the failed read. It is skipped otherwise, and
    // the read follows.
    io->ReadFailure = OS_EOK;
    return SDVerdictGoTo(__StepTuning, 0);
}

/////////////////////////////////////////////////////////////////////////////
// The sector operation, one row per step. Row 1 goes on to row 2 when it is
// skipped or succeeds. Row 2 goes on to row 3 after a write and to row 4
// after a failed read, both by name. Row 3 asks again until the card has
// stored the data. Row 4 goes back to row 1.

static const SDStep_t g_sectorSteps[] = {
    [__StepTuning]        = { "tuning again (CMD19 or CMD21)",               __TuningStart,        __TuningFinish },
    [__StepData]          = { "data command (CMD17, CMD18, CMD24 or CMD25)", __DataStart,          __DataFinish },
    [__StepProgramStatus] = { "CMD13 SEND_STATUS after a write",             __ProgramStatusStart, __ProgramStatusFinish },
    [__StepReadStatus]    = { "CMD13 SEND_STATUS before a new read",         __ReadStatusStart,    __ReadStatusFinish },
};

// See the same check under g_setupSteps in sd_setup.c.
_Static_assert(sizeof(g_sectorSteps) / sizeof(g_sectorSteps[0]) == __StepCount,
               "g_sectorSteps needs exactly one row per __SectorStep value");

/////////////////////////////////////////////////////////////////////////////
// Timeouts.

// Time in microseconds to move bytes over the data lines at clockHz, rounded
// up. Each line is counted with one bit per clock cycle. At HS400 with
// enhanced strobe a line carries two, on both clock edges, so the result is
// twice the real time there. That only makes the data timeout longer.
// clockHz must be nonzero.
static uint64_t
__TransferTimeUs(
    _In_ uint64_t        bytes,
    _In_ enum SDBusWidth width,
    _In_ uint32_t        clockHz)
{
    uint64_t bitsPerSecond = (uint64_t)clockHz * (uint64_t)width;

    return (bytes * 8U * 1000000U + bitsPerSecond - 1U) / bitsPerSecond;
}

// Typical read access time of one block in microseconds, rounded up: TAAC
// plus NSAC clock cycles at the card clock. Zero for a reserved TAAC.
static uint64_t
__TypicalReadAccessUs(
    _In_ uint8_t  readAccessTime,
    _In_ uint8_t  readAccessClocks,
    _In_ uint32_t clockHz)
{
    uint64_t accessNs = SDCsdReadAccessNs(readAccessTime);
    uint64_t clockNs;

    if (accessNs == 0) {
        return 0;
    }
    clockNs = ((uint64_t)readAccessClocks * __NSAC_CLOCK_UNIT * 1000000000U + clockHz - 1U) / clockHz;
    return (accessNs + clockNs + 999U) / 1000U;
}

// Read access limit of one block on a standard capacity card: 100 times TAAC
// plus NSAC clock cycles, capped at 100 ms. A reserved TAAC gives the cap.
static uint64_t
__StandardReadAccessUs(
    _In_ const SDCard_t* card)
{
    uint64_t typicalUs;

    typicalUs = __TypicalReadAccessUs(card->SDRegisters.Csd.ReadAccessTime, card->SDRegisters.Csd.ReadAccessClocks, card->ClockHz);
    if (typicalUs == 0 || typicalUs * __ACCESS_TIME_MULTIPLIER > __READ_ACCESS_STANDARD_LIMIT_US) {
        return __READ_ACCESS_STANDARD_LIMIT_US;
    }
    return typicalUs * __ACCESS_TIME_MULTIPLIER;
}

// Access limit of one block on an MMC device: 10 times TAAC plus NSAC clock
// cycles for a read, and that times 2^R2W_FACTOR for a write (see
// __MMC_ACCESS_TIME_MULTIPLIER). A reserved TAAC gives the high capacity SD
// limits. A sector addressed device gets at least those limits.
static uint64_t
__MmcBlockAccessUs(
    _In_ const SDCard_t*      card,
    _In_ enum SDDataDirection direction)
{
    uint64_t floorUs = direction == SDDataRead ? __READ_ACCESS_HIGH_CAPACITY_US : __WRITE_ACCESS_HIGH_CAPACITY_US;
    uint64_t typicalUs;
    uint64_t accessUs;
    uint32_t factor;

    typicalUs = __TypicalReadAccessUs(
        card->MMCRegisters.Csd.ReadAccessTime,
        card->MMCRegisters.Csd.ReadAccessClocks,
        card->ClockHz
    );
    if (typicalUs == 0) {
        return floorUs;
    }
    accessUs = typicalUs * __MMC_ACCESS_TIME_MULTIPLIER;
    if (direction == SDDataWrite) {
        factor = card->MMCRegisters.Csd.WriteSpeedFactor;
        if (factor > __R2W_FACTOR_MAXIMUM) {
            factor = __R2W_FACTOR_MAXIMUM;
        }
        accessUs <<= factor;
    }
    if (card->Addressing == SDCardAddressingSectors && accessUs < floorUs) {
        return floorUs;
    }
    return accessUs;
}

// Access limit of one block in the given direction, from the card's kind,
// class and CSD. card->ClockHz must be nonzero.
static uint64_t
__BlockAccessUs(
    _In_ const SDCard_t*      card,
    _In_ enum SDDataDirection direction)
{
    uint64_t readUs;
    uint64_t writeUs;
    uint32_t factor;

    if (card->Kind == SDCardKindMmc) {
        return __MmcBlockAccessUs(card, direction);
    }
    if (card->Addressing == SDCardAddressingSectors) {
        return direction == SDDataRead ? __READ_ACCESS_HIGH_CAPACITY_US : __WRITE_ACCESS_HIGH_CAPACITY_US;
    }

    readUs = __StandardReadAccessUs(card);
    if (direction == SDDataRead) {
        return readUs;
    }
    factor = card->SDRegisters.Csd.WriteSpeedFactor;
    if (factor > __R2W_FACTOR_MAXIMUM) {
        factor = __R2W_FACTOR_MAXIMUM;
    }
    writeUs = readUs << factor;
    return writeUs < __WRITE_ACCESS_STANDARD_LIMIT_US ? writeUs : __WRITE_ACCESS_STANDARD_LIMIT_US;
}

// Longest wait for the data phase and the card busy after it: the access
// limit of every block (capped at 10 seconds in total), the time the bytes
// take on the bus times __BUS_TIME_FACTOR, and a margin for the worker. The
// result is capped at the largest value SDRequest_t can carry.
static uint32_t
__DataTimeoutUs(
    _In_ const SDSectorIo_t* io)
{
    const SDCard_t* card = io->Card;
    uint64_t        accessUs;
    uint64_t        timeoutUs;

    accessUs = __BlockAccessUs(card, io->Direction) * io->SectorCount;
    if (accessUs > SD_SECTOR_ACCESS_TOTAL_LIMIT_US) {
        accessUs = SD_SECTOR_ACCESS_TOTAL_LIMIT_US;
    }
    timeoutUs = accessUs + __BUS_TIME_FACTOR * __TransferTimeUs(io->Data.Length, card->Width, card->ClockHz) +
                __DATA_TIMEOUT_MARGIN_US;
    return timeoutUs < UINT32_MAX ? (uint32_t)timeoutUs : UINT32_MAX;
}

/////////////////////////////////////////////////////////////////////////////
// Entry points.

// Checks the run against the card and computes the command argument: the
// sector number on a sector addressed card, the byte offset sector * 512 on
// a byte addressed card. Both must fit the 32-bit argument. The caller
// checked this already, so a failure is the caller's error and logged.
static oserr_t
__CheckRange(
    _In_  const SDCard_t* card,
    _In_  uint64_t        firstSector,
    _In_  uint32_t        sectorCount,
    _Out_ uint32_t*       addressOut)
{
    uint64_t addressLimit = UINT32_MAX;

    if (sectorCount > card->SectorCount || firstSector > card->SectorCount - sectorCount) {
        ERROR("%s: refused %u sectors at sector %llu, the card has %llu sectors", SDCardLogName(card),
              sectorCount, (unsigned long long)firstSector, (unsigned long long)card->SectorCount);
        return OS_EINVALPARAMS;
    }
    if (card->Addressing != SDCardAddressingSectors) {
        addressLimit = UINT32_MAX / SD_SECTOR_SIZE;
    }
    if (firstSector > addressLimit) {
        ERROR("%s: refused sector %llu, its address does not fit the 32-bit command argument",
              SDCardLogName(card), (unsigned long long)firstSector);
        return OS_EOVERFLOW;
    }
    if (card->Addressing == SDCardAddressingSectors) {
        *addressOut = (uint32_t)firstSector;
    } else {
        *addressOut = (uint32_t)(firstSector * SD_SECTOR_SIZE);
    }
    return OS_EOK;
}

// The segments must cover exactly the run, with addresses and lengths the
// host can use as they are.
static bool
__SegmentsValid(
    _In_ const struct DMASegment* segments,
    _In_ uint32_t                 segmentCount,
    _In_ uint64_t                 length)
{
    uint64_t total = 0;
    uint32_t i;

    for (i = 0; i < segmentCount; i++) {
        if (segments[i].Length == 0 || (segments[i].Address % SD_DATA_ALIGNMENT) != 0 ||
            (segments[i].Length % SD_DATA_ALIGNMENT) != 0 || segments[i].Length > length - total) {
            return false;
        }
        total += segments[i].Length;
    }
    return total == length;
}

// Checks the arguments of SDSectorIoStart that do not depend on the address.
// The storage adapter checks all of them before it calls, so each failure is
// the caller's error, and each is logged with its cause.
static oserr_t
__CheckArguments(
    _In_ const SDCard_t*          card,
    _In_ enum SDDataDirection     direction,
    _In_ uint32_t                 sectorCount,
    _In_ const struct DMASegment* segments,
    _In_ uint32_t                 segmentCount)
{
    if (card->State != SDCardStateReady || card->Host == NULL || card->ClockHz == 0) {
        ERROR("%s: refused a sector operation, the card is not ready (state %u, clock %u Hz)",
              SDCardLogName(card), (unsigned int)card->State, card->ClockHz);
        return OS_EINVALPARAMS;
    }
    if (direction != SDDataRead && direction != SDDataWrite) {
        ERROR("%s: refused a sector operation with direction %u", SDCardLogName(card), (unsigned int)direction);
        return OS_EINVALPARAMS;
    }
    if (sectorCount == 0 || sectorCount > card->Host->Limits.MaximumBlockCount ||
        card->Host->Limits.MaximumBlockSize < SD_SECTOR_SIZE) {
        ERROR("%s: refused %u sectors, the host takes 1 to %u blocks of up to %u bytes", SDCardLogName(card),
              sectorCount, card->Host->Limits.MaximumBlockCount, card->Host->Limits.MaximumBlockSize);
        return OS_EINVALPARAMS;
    }
    if (segments == NULL || segmentCount == 0 ||
        !__SegmentsValid(segments, segmentCount, (uint64_t)sectorCount * SD_SECTOR_SIZE)) {
        ERROR("%s: refused %u segments, they do not cover %u sectors in aligned pieces",
              SDCardLogName(card), segmentCount, sectorCount);
        return OS_EINVALPARAMS;
    }
    if (direction == SDDataWrite && card->WriteProtected) {
        ERROR("%s: refused a write, the card is write protected", SDCardLogName(card));
        return OS_EPERMISSIONS;
    }
    return OS_EOK;
}

// Done callback of the sequence. The runner has already logged a failed step
// by name. This adds which sectors were affected.
static void
__SequenceDone(
    _In_ void*   context,
    _In_ oserr_t status)
{
    SDSectorIo_t* io = context;
    uint32_t      confirmed = io->SectorsConfirmed;

    if (status == OS_EOK) {
        confirmed = io->SectorCount;
    } else {
        // Without proof that the controller stopped, nothing is proven.
        if (SDSectorIoNoStopProof(io)) {
            confirmed = 0;
        }
        ERROR("%s: %s of %u sectors at sector %llu failed with %u sectors confirmed: %u",
              SDCardLogName(io->Card), io->Direction == SDDataRead ? "read" : "write", io->SectorCount,
              (unsigned long long)io->FirstSector, confirmed, status);
    }
    io->Done(io, status, confirmed, io->DoneContext);
}

oserr_t
SDSectorIoStart(
    _In_ SDSectorIo_t*            io,
    _In_ SDCard_t*                card,
    _In_ enum SDDataDirection     direction,
    _In_ uint64_t                 firstSector,
    _In_ uint32_t                 sectorCount,
    _In_ const struct DMASegment* segments,
    _In_ uint32_t                 segmentCount,
    _In_ SDSectorIoDoneFn         done,
    _In_ void*                    context)
{
    uint32_t address = 0;
    oserr_t  oserr;

    if (io == NULL || card == NULL || done == NULL) {
        ERROR("SD: refused a sector operation without an operation, a card or a done callback");
        return OS_EINVALPARAMS;
    }
    if (io->Sequence.State != SDSequenceStateIdle) {
        ERROR("%s: refused a sector operation while the last one still runs", SDCardLogName(card));
        return OS_EBUSY;
    }
    oserr = __CheckArguments(card, direction, sectorCount, segments, segmentCount);
    if (oserr != OS_EOK) {
        return oserr;
    }
    oserr = __CheckRange(card, firstSector, sectorCount, &address);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // Every field of the last operation is set again below. Sequence is
    // left as it is: the runner checked its state above, and
    // SDSequenceStart sets it up.
    io->Card = card;
    io->Direction = direction;
    io->FirstSector = firstSector;
    io->SectorCount = sectorCount;
    io->Address = address;
    io->Data.Segments = segments;
    io->Data.SegmentCount = segmentCount;
    io->Data.Length = (uint64_t)sectorCount * SD_SECTOR_SIZE;
    io->DataTimeoutUs = __DataTimeoutUs(io);
    io->ProgramBudgetUs = (uint32_t)__BlockAccessUs(card, SDDataWrite);
    io->Done = done;
    io->DoneContext = context;
    io->ReadAttempts = 0;
    io->ProgramWaitedUs = 0;
    io->ReadFailure = OS_EOK;
    io->SectorsConfirmed = 0;

    oserr = SDSequenceStart(
        &io->Sequence,
        card->Host,
        g_sequenceNames[card->Kind][direction == SDDataRead ? 0 : 1],
        g_sectorSteps,
        __StepCount,
        __SequenceDone,
        io
    );
    if (oserr != OS_EOK) {
        ERROR("%s: sector operation could not start: %u", SDCardLogName(card), oserr);
        return oserr;
    }
    return OS_EOK;
}

oserr_t
SDSectorIoCancel(
    _In_ SDSectorIo_t* io)
{
    if (io == NULL) {
        return OS_EINVALPARAMS;
    }
    return SDSequenceCancel(&io->Sequence);
}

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
 * Sector I/O on a ready SD card.
 *
 * One operation reads or writes a run of whole 512-byte sectors whose buffer
 * is already mapped for DMA. The caller passes the first sector, the number
 * of sectors, the direction and the device segments of exactly that run. One
 * callback reports the outcome and how many sectors are confirmed.
 *
 * The operation is a step sequence (sequence.h) on the controller worker and
 * never blocks: a new tuning first when the card wants one
 * (SDCardTuningWanted in card.h), the data command, then for a write a CMD13
 * loop until the card has finished programming, and for a failed read a
 * CMD13 check before the read is sent again. sectors.c holds the step table.
 *
 * The caller keeps the mapping. It ends the DMA transfer and unmaps only after
 * the callback, and only when SDSectorIoNoStopProof is false.
 */

#ifndef __SD_SECTORS_H__
#define __SD_SECTORS_H__

#include "card.h"
#include "sequence.h"

// Cap on the summed access time of all blocks of one run, in microseconds.
// The access limits apply to each block, and a run can have thousands. A run
// whose every block needs the worst case does not happen on a working card,
// and the controller's own data timeout catches one block that hangs. The
// data timeout of a run is this cap at most, plus the time the bytes take on
// the bus and a small margin. The slot's wait for a stopped disk is built
// from it (slot.h).
#define SD_SECTOR_ACCESS_TOTAL_LIMIT_US 10000000U

// SDSectorIoDoneFn below takes the operation before SDSectorIo_t is defined.
struct SDSectorIo;

/**
 * Called once when a sector operation ends.
 *
 * @param io The operation.
 * @param status OS_EOK when every sector was moved, and for a write, when the
 *               card has also reported that it stored them.
 *               OS_ECANCELLED after SDSectorIoCancel.
 *               Otherwise the error of the data command or of the status check
 *               after it, for example OS_ETIMEOUT or OS_EDEVFAULT, or of a
 *               new tuning that failed before the data command.
 *               Read SDSectorIoNoStopProof first: when it is true, the host
 *               could not prove that the controller stopped using the
 *               buffer, whatever the status. The mapping must then be kept,
 *               and the host needs a reset.
 * @param sectorsConfirmed Sectors the host or the card has proven, counted
 *                         from the first sector. Equal to the sector count on
 *                         success. Zero for a write that did not succeed,
 *                         because the card may not have stored any of it.
 * @param context The context given to SDSectorIoStart.
 */
typedef void (*SDSectorIoDoneFn)(
    _In_ struct SDSectorIo* io,
    _In_ oserr_t            status,
    _In_ uint32_t           sectorsConfirmed,
    _In_ void*              context);

/**
 * @brief One running sector operation.
 *
 * The caller provides the memory and zeroes it once before first use. Every
 * field belongs to sectors.c. The memory, and the segment list passed to
 * SDSectorIoStart, must stay valid until the done callback has been called.
 */
typedef struct SDSectorIo {
    SDCard_t*            Card;
    enum SDDataDirection Direction;
    uint64_t             FirstSector;
    uint32_t             SectorCount;
    // Command argument of the data command: the first sector, or its byte
    // offset on a byte addressed card.
    uint32_t             Address;
    // Longest wait for the data phase and the card busy after it.
    uint32_t             DataTimeoutUs;
    // Budget of the CMD13 loop after a write, in microseconds.
    uint32_t             ProgramBudgetUs;
    SDRequestData_t      Data;
    SDSectorIoDoneFn     Done;
    void*                DoneContext;

    // Read attempts sent so far, the first one included.
    uint32_t             ReadAttempts;
    // Sum of the delays between CMD13 attempts after a write, in microseconds.
    uint32_t             ProgramWaitedUs;
    // Error of the data command while the CMD13 check before a new read runs.
    oserr_t              ReadFailure;
    // Sectors confirmed so far. Reported through Done.
    uint32_t             SectorsConfirmed;
    SDSequence_t         Sequence;
} SDSectorIo_t;

/**
 * @brief Start a read or write of whole sectors on a ready card.
 *
 * Every check runs before a command is sent. Must be called on the controller
 * worker, outside a step function of another sequence on the same host.
 *
 * @param io Zeroed or ended operation. Must stay valid until done is called.
 * @param card Card in SDCardStateReady.
 * @param direction SDDataRead or SDDataWrite.
 * @param firstSector First sector of the run.
 * @param sectorCount Number of sectors, 1 to the host's MaximumBlockCount.
 * @param segments Device segments of exactly sectorCount * 512 bytes, each
 *                 address and length a multiple of four. Must stay valid
 *                 until done is called.
 * @param segmentCount Number of entries in segments, at least one.
 * @param done Called exactly once with the outcome, maybe before this
 *             function returns.
 * @param context Passed to done.
 * @return OS_EOK when the operation started. done follows exactly once.
 *         OS_EINVALPARAMS for a NULL argument, a card that is not ready, a
 *         direction other than read or write, a sector count outside 1 to
 *         the host limit, segments that do not add up to the run, or a run
 *         that ends beyond the card's sector count.
 *         OS_EOVERFLOW when the address of the first sector does not fit
 *         the 32-bit command argument.
 *         OS_EPERMISSIONS for a write to a write protected card.
 *         OS_EBUSY while the operation still runs.
 *         Each refusal is logged with its cause. done is not called on
 *         failure, and nothing reached the card.
 */
__EXTERN oserr_t
SDSectorIoStart(
    _In_ SDSectorIo_t*            io,
    _In_ SDCard_t*                card,
    _In_ enum SDDataDirection     direction,
    _In_ uint64_t                 firstSector,
    _In_ uint32_t                 sectorCount,
    _In_ const struct DMASegment* segments,
    _In_ uint32_t                 segmentCount,
    _In_ SDSectorIoDoneFn         done,
    _In_ void*                    context);

/**
 * @brief Cancel a running sector operation. See SDSequenceCancel.
 *
 * done then reports OS_ECANCELLED. SDSectorIoNoStopProof is true in done
 * when the stopped request did not prove that the hardware stopped. A write
 * that was cancelled after it reached the card confirms no sectors.
 *
 * @param io Operation to cancel.
 * @return OS_EOK when the cancellation is done or on its way.
 *         OS_ENOENT when the operation does not run.
 *         OS_EBUSY when called from inside one of its own steps.
 *         The host's error when the host could neither stop nor end the
 *         operation's request (see SDSequenceCancel).
 */
__EXTERN oserr_t
SDSectorIoCancel(
    _In_ SDSectorIo_t* io);

/**
 * @brief Whether the operation that just ended had a request without proof
 * that the controller stopped using its buffer. Read it in the done callback.
 *
 * @param io The operation.
 * @return True when the mapping must be kept and the host needs a reset.
 */
static inline bool
SDSectorIoNoStopProof(
    _In_ const SDSectorIo_t* io)
{
    return io->Sequence.Failure == SDSequenceFailureNoStopProof;
}

#endif //!__SD_SECTORS_H__

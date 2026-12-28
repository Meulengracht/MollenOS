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
 * The register work of the DesignWare I2C driver: the LPSS block around the core, the
 * setup of the core, and the steps of a transfer. The order of the steps follows Linux
 * v6.12 (drivers/mfd/intel-lpss.c, drivers/i2c/busses/i2c-designware-common.c and
 * i2c-designware-master.c).
 *
 * The core is disabled between transfers. A transfer goes like this:
 * 1. DesignwareEngineStart writes the target address and enables the core. Its transmit
 *    FIFO is empty, so the first event comes at once.
 * 2. The fast handler (interrupt.c) turns the events off and wakes the module.
 * 3. DesignwareEngineService takes the bytes that came in, adds commands to the transmit
 *    FIFO and turns the events on again. Steps 2 and 3 repeat until the transfer ends.
 * 4. DesignwareEngineEnd disables the core.
 *
 * An empty transmit FIFO in the middle of a transfer has one of two effects. A core that
 * was built with IC_EMPTYFIFO_HOLD_MASTER_EN holds the clock line until the next command.
 * One without it sends a STOP, which ends the transfer. The registers don't tell which
 * kind a core is, so the driver puts STOP on the last byte itself and looks for a STOP that
 * came early (DESIGNWARE_RESULT_ENDED_EARLY).
 *
 * The engine has no lock. Its caller lets one job at a time use it.
 */

#ifndef __DESIGNWARE_I2C_ENGINE_H__
#define __DESIGNWARE_I2C_ENGINE_H__

#include <ddk/io.h>
#include <os/osdefs.h>
#include <stdbool.h>

#include "timing.h"
#include "transfer.h"

/**
 * @brief What the driver has done with the core so far.
 */
enum DesignwareEngineState {
    // The core was not set up, or its setup failed.
    DESIGNWARE_ENGINE_UNTOUCHED = 0,
    // The core is set up and disabled, or runs a transfer.
    DESIGNWARE_ENGINE_READY,
    // The core does not answer or can't be set up again. Its transfers are refused.
    DESIGNWARE_ENGINE_FAULTED
};

/**
 * @brief One controller. Name and Registers (the mapped BAR0) and Timing are filled in by
 * the caller before DesignwareEngineSetUp, which reads the rest. Logged holds
 * DESIGNWARE_LOGGED_WRITE once a register write was refused.
 */
typedef struct DesignwareEngine {
    const char*                Name;
    DeviceIo_t*                Registers;
    DesignwareTiming_t         Timing;
    enum DesignwareEngineState State;
    uint32_t                   Capabilities;
    uint32_t                   Type;
    uint32_t                   Version;
    uint32_t                   TransmitDepth;
    uint32_t                   ReceiveDepth;
    uint32_t                   Logged;
} DesignwareEngine_t;

// Bit of DesignwareEngine_t.Logged for the line of a refused register write.
#define DESIGNWARE_LOGGED_WRITE 0x1U

/**
 * @brief What the event registers and the core show, for the line of a transfer that timed
 * out.
 */
typedef struct DesignwareSnapshot {
    uint32_t RawEvents;
    uint32_t EventMask;
    uint32_t Status;
} DesignwareSnapshot_t;

/**
 * @brief Check the LPSS block, reset it, check the core and set it up. The core is
 * disabled afterwards and its events are off. Nothing is written to a block that is no I2C
 * controller, and nothing to a core of another type.
 *
 * @return OS_EOK. OS_ENOTSUPPORTED for a block or a core that the driver does not know.
 *         OS_EDEVFAULT when the registers read all ones or the core can't be disabled. The
 *         error of a refused register write. Each is logged.
 */
__EXTERN oserr_t
DesignwareEngineSetUp(
    _InOut_ DesignwareEngine_t* engine);

/**
 * @brief Start a transfer on a core that is set up. A bus that does not become free, or a
 * core that can't be disabled, ends the run with DESIGNWARE_RESULT_TIMEOUT.
 *
 * @param engine   The controller.
 * @param run      Receives the state of the transfer.
 * @param transfer The messages, already checked (DesignwareTransferCheck).
 * @return OS_EOK, or the error of a refused register write or of a wait.
 */
__EXTERN oserr_t
DesignwareEngineStart(
    _InOut_ DesignwareEngine_t* engine,
    _Out_   DesignwareRun_t*    run,
    _In_    I2CTransfer_t*      transfer);

/**
 * @brief Do the work of the events that are pending, and turn the events on again. When
 * the transfer ends here, the events stay off. A call without a running transfer turns them
 * off.
 *
 * @return true when the transfer ended.
 */
__EXTERN bool
DesignwareEngineService(
    _InOut_ DesignwareEngine_t* engine,
    _InOut_ DesignwareRun_t*    run);

/**
 * @brief Disable the core after a transfer that ended by itself. Waits up to 20 ms until
 * the core is quiet, as disabling it earlier can leave the clock line low.
 *
 * @return OS_EOK, OS_ETIMEOUT when the core stays enabled, or another error. After an error
 *         the core needs DesignwareEngineRecover.
 */
__EXTERN oserr_t
DesignwareEngineEnd(
    _InOut_ DesignwareEngine_t* engine);

/**
 * @brief Abort whatever the core does, and set it up again. A core that can't be disabled
 * is reset through the LPSS block first. When that fails too, the engine is
 * DESIGNWARE_ENGINE_FAULTED, with one error line.
 *
 * @return OS_EOK, or OS_EDEVFAULT.
 */
__EXTERN oserr_t
DesignwareEngineRecover(
    _InOut_ DesignwareEngine_t* engine);

/**
 * @brief Turn the events off and disable the core, before its interrupt goes.
 *
 * @return OS_EOK, or the error of the step that failed.
 */
__EXTERN oserr_t
DesignwareEngineQuiet(
    _InOut_ DesignwareEngine_t* engine);

/**
 * @brief Read what the event registers and the core show.
 */
__EXTERN void
DesignwareEngineSnapshot(
    _In_  DesignwareEngine_t*   engine,
    _Out_ DesignwareSnapshot_t* snapshot);

#endif //!__DESIGNWARE_I2C_ENGINE_H__

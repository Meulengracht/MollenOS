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
 * SDHCI engine, the bus: the card clock divider, card power and signaling
 * voltage with the switch of an SD card to 1.8 V, host control 1 and 2, bus
 * settings, the data line levels, the full software reset with the restore
 * that follows it, and the reset of the CMD and DAT lines. All of them read
 * or change the bus state in SDHCIController_t.Bus, so they are kept
 * together in bus.c.
 *
 * Threading: worker only, or the setup and teardown job while no worker loop
 * runs (see Threading at the top of controller.h).
 */

#ifndef __SDHCI_BUS_H__
#define __SDHCI_BUS_H__

#include <os/osdefs.h>
#include <ddk/sd/host.h>
#include "board.h"
#include "types.h"

// Longest wait for a software reset bit to clear, in microseconds. Used for
// the full reset and for the CMD and DAT line reset.
#define SDHCI_RESET_TIMEOUT_US        100000U
// Longest wait for the internal clock to report stable, in microseconds.
#define SDHCI_CLOCK_STABLE_TIMEOUT_US 150000U

/**
 * @brief Bus state the engine has applied.
 *
 * Settings is replaced only when SDHCIBusSet succeeds, and a full reset
 * restores it. CardClockHz follows the clock control register: it is zero
 * from the moment the card clock is stopped until the new rate runs, so a
 * variant write hook that depends on the card clock reads a safe value.
 * Signal is the signaling voltage that host control 2 is set for. It
 * starts at 3.3 V, the value a full reset leaves, and takes what the board
 * hooks report at card power on. A voltage switch sets it to 1.8 V, and the
 * next power off sets it back to 3.3 V. It is kept across a full reset,
 * which writes host control 2 to match it. The voltage the slot's lines
 * power up at is Capabilities.Signal.
 */
typedef struct SDHCIBus {
    SDBusSettings_t  Settings;
    uint32_t         CardClockHz;
    enum SDBusSignal Signal;
} SDHCIBus_t;

/**
 * @brief Result of the card clock divider calculation.
 */
typedef struct SDHCIClockSetting {
    // Effective divisor: the card clock is the base clock divided by this.
    uint32_t Divisor;
    // Divider bits for SDHCI_CLOCK_CONTROL, without the enable bits.
    uint16_t ControlBits;
    // Resulting card clock in Hz, rounded down.
    uint32_t ClockHz;
} SDHCIClockSetting_t;

/**
 * @brief Find the divider for the fastest card clock that does not exceed a
 * requested rate.
 *
 * Version 3 and later use the 10-bit divided clock mode: divisor 1, or any
 * even divisor up to 2046. Earlier hosts use the 8-bit field, which takes the
 * powers of two from 1 to 256. Programmable clock mode is never used.
 *
 * @param specVersion SDHCI_SPEC_* of the host.
 * @param baseClockHz Base clock in Hz. Must be nonzero.
 * @param requestedHz Highest allowed card clock in Hz. Must be nonzero.
 * @param settingOut Receives the divider. Unchanged on failure.
 * @return OS_EOK, OS_EINVALPARAMS for a zero rate or NULL pointer, or
 *         OS_ENOTSUPPORTED when even the largest divisor gives a faster clock.
 */
__EXTERN oserr_t
SDHCIBusSelectClock(
    _In_  uint8_t              specVersion,
    _In_  uint32_t             baseClockHz,
    _In_  uint32_t             requestedHz,
    _Out_ SDHCIClockSetting_t* settingOut);

/**
 * @brief Apply a complete set of bus settings. Implements
 * SDHostOperations_t.SetBus, see host.h for the error contract.
 *
 * Order: switch interrupt signals off (they are normally off already, since
 * no request is accepted), stop the card clock, switch power or the
 * signaling voltage, set bus width and timing in host control 1, write host
 * control 2 when the lines signal at 1.8 V, call the variant's
 * ConfigureBus, then start the card clock at the new rate.
 * - Power on runs: the board's signaling voltage, the 1.8 V bit of host
 *   control 2 when the slot powers up at 1.8 V, the board's card supply,
 *   card supply voltage select (always 3.3 V), then bus power. A bus that
 *   already has power keeps it.
 * - A voltage switch (the card has power in the last settings and in these,
 *   and the voltage changes) runs: the board's SwitchSignalTo180 hook when
 *   it has one, then the 1.8 V bit of host control 2 and its read back, as
 *   Linux's sdhci_start_signal_voltage_switch does. Power stays on.
 * - Power off runs: bus power off, then the board's card supply. After a
 *   voltage switch the 1.8 V bit of host control 2 is cleared then, so the
 *   next power on starts at 3.3 V.
 *
 * Host control 2 holds the 1.8 V signaling enable bit and the bus speed mode
 * of the timing (the SD UHS mode of each SD UHS timing, SDR104 for HS200,
 * the HS400 mode for HS400 with enhanced strobe, zero otherwise). While the
 * lines signal at 1.8 V it is written in every call while the card clock is
 * stopped. That write never carries the two tuning bits, so every call
 * drops the tuning result, also one that fails after the write. At 3.3 V
 * the register is not written here, apart from the power off that clears
 * the 1.8 V bit after a voltage switch.
 *
 * Host control 1 gets the high speed bit at high speed, HS200, HS400 with
 * enhanced strobe, and SD SDR25, SDR50, SDR104 and DDR50, the timings for
 * which Linux's sdhci_set_ios sets it.
 *
 * settings->Signal must be a voltage in SDHostLimits_t.SignalVoltages, also
 * with power off. At power on it must be the voltage the board hook reports,
 * which the hook must report again each time.
 *
 * settings->ClockHz is the highest clock the card layer allows. A value above
 * SDHostLimits_t.MaximumClockHz is lowered to that limit, and the fastest
 * rate within it is selected. Only a nonzero value below
 * SDHostLimits_t.MinimumClockHz is refused. Settings keeps the value as the
 * card layer gave it, and a full reset applies the same limit again.
 *
 * @param controller Configured controller.
 * @param settings Settings to apply.
 * @param clockHzOut Receives the card clock in Hz, zero when stopped.
 * @return OS_EOK, OS_EINVALPARAMS for a NULL argument or an unconfigured
 *         controller, OS_ENOTSUPPORTED (no register is changed) for
 *         settings outside the limits, for HS400 with enhanced strobe on
 *         another width than eight lines or at another voltage than 1.8 V,
 *         for an SD UHS timing on another width than four lines or at
 *         another voltage than 1.8 V, for a voltage switch with a running
 *         clock and for a switch back to 3.3 V while the card has power,
 *         OS_EBUSY while a request is accepted (no register is changed),
 *         OS_EDEVFAULT when the controller is failed, when the board hook
 *         reports another signaling voltage at power on than
 *         settings->Signal (the card supply is not switched on), or when the
 *         lines should signal at 1.8 V and the host does not keep the 1.8 V
 *         bit set in host control 2 (at power on the card supply is not
 *         switched on, at a voltage switch the card keeps its power),
 *         OS_ETIMEOUT when the clock did not become stable, or a register,
 *         platform or board hook error.
 */
__EXTERN oserr_t
SDHCIBusSet(
    _In_  SDHCIController_t*     controller,
    _In_  const SDBusSettings_t* settings,
    _Out_ uint32_t*              clockHzOut);

/**
 * @brief Read the levels of the data lines DAT0 to DAT3. Implements
 * SDHostOperations_t.GetDataLines.
 *
 * Reads the present state register and changes nothing. The card layer uses
 * it to check the voltage switch of an SD card (CMD11).
 *
 * @param controller Configured controller.
 * @param linesOut Receives SD_DATA_LINE_* bits, a set bit for a line that
 *                 reads high. Unchanged on failure.
 * @return OS_EOK, OS_EINVALPARAMS for a NULL argument or an unconfigured
 *         controller, OS_ENOTSUPPORTED on a host that does not list both
 *         signaling voltages, or OS_EBUSY (logged) while a request is
 *         accepted.
 */
__EXTERN oserr_t
SDHCIBusGetDataLines(
    _In_  SDHCIController_t* controller,
    _Out_ uint32_t*          linesOut);

/**
 * @brief Text for a signaling voltage, for the log: "3.3 V" or "1.8 V".
 *
 * @param signal Signaling voltage.
 * @return Constant text. "unknown voltage" for a value outside the enum.
 */
__EXTERN const char*
SDHCIBusSignalText(
    _In_ enum SDBusSignal signal);

/**
 * @brief Full software reset, followed by restoring the configuration.
 * Implements SDHostOperations_t.Reset.
 *
 * Checks the controller state and then runs SDHCIBusResetAndRestore.
 *
 * @param controller Configured controller.
 * @return OS_EOK when the host is ready again.
 *         OS_EINVALPARAMS when the controller is not configured.
 *         OS_EBUSY while a request is accepted. Nothing is changed then.
 *         OS_ETIMEOUT when the reset bit or the clock did not settle in time.
 *         Any failure marks the controller failed. DMA memory is kept.
 */
__EXTERN oserr_t
SDHCIBusReset(
    _In_ SDHCIController_t* controller);

/**
 * @brief Full software reset, followed by restoring the configuration,
 * without the checks of SDHCIBusReset.
 *
 * Writes host control 2 for the version 2/3 programming model (no version 4
 * mode, no CMD23, no preset values), with the 1.8 V signaling enable bit when
 * the lines signal at 1.8 V (Bus.Signal, also after a voltage switch) and
 * the bus speed mode of the last bus settings.
 * The tuning bits stay clear, so the reset drops the tuning result. Then it
 * restores the variant
 * configuration, the interrupt enables (SDHCIInterruptRestore), and the power
 * control register, host control 1, the variant's bus configuration
 * (ConfigureBus) and the card clock from the bus settings last applied. Then
 * it looks for a card change the host could not latch during the reset
 * (SDHCICardDetectRecheck). On success the controller is working again
 * (SDHCIEventMarkWorking). A failure marks it failed (SDHCIEventMarkFailed),
 * which reports SDHostEventFailed once.
 *
 * SDHCIControllerPrepare calls it for the first reset, before the controller
 * counts as configured. Everything else calls SDHCIBusReset.
 *
 * @param controller Controller with mapped registers and decoded
 *                   capabilities, and no accepted request.
 * @return OS_EOK when the host is ready again, OS_ETIMEOUT when the reset bit
 *         or the clock did not settle in time, or the error of the failing
 *         restore step. Every failure is logged and marks the controller
 *         failed. DMA memory is kept.
 */
__EXTERN oserr_t
SDHCIBusResetAndRestore(
    _In_ SDHCIController_t* controller);

/**
 * @brief Full software reset only. Restores nothing.
 *
 * Writes SDHCI_RESET_ALL and waits up to SDHCI_RESET_TIMEOUT_US for the bit
 * to clear. A full reset stops the card clock at once, so Bus.CardClockHz is
 * zero afterwards. Teardown uses it to stop the DMA engine before the DMA
 * memory is released.
 *
 * @param controller Controller with mapped registers.
 * @return OS_EOK, OS_ETIMEOUT when the reset bit did not clear in time, or
 *         the error of the register write. Every failure is logged. The
 *         controller is not marked failed here, the caller decides.
 */
__EXTERN oserr_t
SDHCIBusResetHost(
    _In_ SDHCIController_t* controller);

/**
 * @brief Reset the CMD and DAT lines and check that the DMA engine stopped.
 *
 * Writes both software reset bits in one write, waits for them to clear
 * within SDHCI_RESET_TIMEOUT_US, then reads the present state register. This
 * is the only proof of a stop after an error: masking interrupts, a timeout
 * or dropping card power proves nothing. The recovery decisions around it
 * are in request.c.
 *
 * @param controller Controller to reset.
 * @return OS_EOK when the reset finished and no read or write transfer is
 *         active, OS_ETIMEOUT when a reset bit stayed set, OS_EBUSY when a
 *         transfer is still active after the reset, or a register write
 *         error. Every failure is logged.
 */
__EXTERN oserr_t
SDHCIBusResetLines(
    _In_ SDHCIController_t* controller);

#endif //!__SDHCI_BUS_H__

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
 * HID over I2C transport (stage N6 of docs/acpi-input-design.md): the device
 * record and the functions the module's files call on each other.
 *
 *   device.c     Start, stop, the worker that reads reports, the module lock.
 *   protocol.c   The HID over I2C protocol: the HID descriptor, the commands,
 *                the reset, the report descriptor and the input reports.
 *   bus.c        The calls to the I2C controller's driver (contracts/i2c.gr).
 *   interrupt.c  The fast handler and the setup of the interrupt line.
 *   events.c     The events of the HID core as ctt_input events.
 *   main.c       The module entry points and the driver contract.
 *
 * The protocol is Microsoft's "HID over I2C" version 1.00. The device has a 30-byte
 * HID descriptor at a register that firmware names (the _DSM, which the
 * driver has deviced evaluate). Registers are 16 bits wide and sent low byte first. While the
 * device has an input report it holds its interrupt pin asserted. The host
 * then reads the report without writing a register first. How many reports are
 * read per interrupt depends on the trigger of the line (interrupt.h).
 *
 * Locking: one module lock protects the device list and the state fields of
 * every device (RunState, Worker, Pending, Interrupt.Hold). No transfer is
 * made while it is held, as the answer of a transfer comes through the
 * module's event loop, which takes the lock for interrupt events. A device's
 * transfers are made by one job at a time: the start job, then the worker,
 * then the stop job.
 */

#ifndef __I2C_HID_H__
#define __I2C_HID_H__

#include <ctt_i2c_service.h>
#include <ddk/devices/acpi.h>
#include <ds/list.h>
#include <os/osdefs.h>
#include <os/convert/grants.h>
#include <time.h>

#include <ddk/hid/hid.h>
#include "interrupt.h"

// The HID descriptor: always 30 bytes, version 1.00 (bcdVersion 0x0100).
#define I2C_HID_DESCRIPTOR_LENGTH 30U
#define I2C_HID_VERSION           0x0100U

// The first two bytes of an input report hold its length, these two bytes
// included. A length of 0 means the device had no report to give.
#define I2C_HID_LENGTH_FIELD 2U

// Command opcodes, written to the command register.
#define I2C_HID_OPCODE_RESET     0x01U
#define I2C_HID_OPCODE_SET_POWER 0x08U

// Power states of SET_POWER.
#define I2C_HID_POWER_ON    0x00U
#define I2C_HID_POWER_SLEEP 0x01U

// How long the device may take to answer a RESET with its length-0 report,
// in milliseconds.
// A device whose pin was already asserted when the driver turned its line on
// gives no edge for the answer, and costs the whole second (protocol.c).
#define I2C_HID_RESET_LIMIT_MS 1000U

// The most input reports read in one round on an edge line. The driver reads
// until the device answers "no report" (length 0). A keyboard sends one report
// per change of its keys, and a read of a report takes about a millisecond at
// 400 kHz, so a queue of a few reports is already long. A touchpad that
// sends 200 reports a second would have to go unread for a third of a
// second to queue 64. Only a device that keeps answering with reports (or
// with garbage) reaches the limit.
#define I2C_HID_READS_PER_INTERRUPT 64U

// Failed reads in a row that end a round on an edge line. One failure can be
// noise on the bus. Three in a row mean the device or the controller is not
// answering right now.
#define I2C_HID_FAILED_READS_IN_A_ROW 3U

// A round that ends without "no report" leaves the device's pin asserted,
// and an edge line then gives no new interrupt. So the worker starts another
// round after I2C_HID_RETRY_PAUSE_US, at most I2C_HID_RETRY_ROUNDS times in
// a row. The pause lets a disturbance on the bus or a busy controller settle
// without keeping the bus busy: 10 ms is ten reads of a keyboard report.
// Ten rounds cover a tenth of a second of pauses plus the rounds
// themselves, far longer than a glitch on the bus lasts, and short enough
// that a broken device costs less than a second of bus time. After that the
// device's input has stopped: one error line, and only a new interrupt
// starts a round again. This only runs while the device is known to hold its
// pin asserted or a round failed on the bus, so it is not polling (I14).
// A round on a level line is one read. After a failed one the driver waits
// I2C_HID_RETRY_PAUSE_US before it has the line unmasked, as the line then fires
// again at once and the next read may fail as fast. I2C_HID_RETRY_ROUNDS failed
// reads in a row give the same error line, but the line is still unmasked, so
// the input flows again as soon as the bus works.
#define I2C_HID_RETRY_PAUSE_US 10000U
#define I2C_HID_RETRY_ROUNDS   10U

// The lowest and highest 7-bit address a device may have. The others are
// reserved by the I2C specification, and the contract refuses them.
#define I2C_HID_ADDRESS_FIRST 0x08U
#define I2C_HID_ADDRESS_LAST  0x77U

/**
 * @brief The HID descriptor of a device, decoded from its 30 bytes. Every
 * field is a 16-bit little-endian value on the bus. The names are those of
 * the specification without their "w" or "bcd" prefix. The last 4 bytes are
 * reserved and not kept.
 */
typedef struct I2CHidDescriptor {
    uint16_t Length;
    uint16_t Version;
    uint16_t ReportDescriptorLength;
    uint16_t ReportDescriptorRegister;
    uint16_t InputRegister;
    uint16_t MaxInputLength;
    uint16_t OutputRegister;
    uint16_t MaxOutputLength;
    uint16_t CommandRegister;
    uint16_t DataRegister;
    uint16_t VendorId;
    uint16_t ProductId;
    uint16_t VersionId;
} I2CHidDescriptor_t;

/**
 * @brief The result of a HID descriptor check. Every value other than
 * I2C_HID_DESCRIPTOR_GOOD refuses the device.
 */
enum I2CHidDescriptorCheck {
    I2C_HID_DESCRIPTOR_GOOD,
    // Length is not 30.
    I2C_HID_DESCRIPTOR_BAD_LENGTH,
    // Version is not 1.00.
    I2C_HID_DESCRIPTOR_BAD_VERSION,
    // The report descriptor is empty or longer than one read can take.
    I2C_HID_DESCRIPTOR_BAD_REPORT_DESCRIPTOR,
    // An input report can't hold its length field, or is longer than one
    // read can take.
    I2C_HID_DESCRIPTOR_BAD_INPUT_LENGTH
};

/**
 * @brief Whether the device's read buffer can be used. A transfer whose
 * answer did not come in time may still write into the buffer, so the
 * buffer is then never used again.
 */
enum I2CHidBufferState {
    I2C_HID_BUFFER_NONE,
    I2C_HID_BUFFER_READY,
    I2C_HID_BUFFER_ABANDONED
};

/**
 * @brief The I2C connection of a device and its read buffer.
 * ControllerId and ControllerDriver are the controller's device and the
 * endpoint of its driver, from the bus. Address is the 7-bit address of the
 * device. Controller is the controller's ACPI path, for log lines.
 * Buffer is a shared memory buffer of CTT_I2C_LIMIT_READ_BYTES, Transfer and
 * Wire describe it for the controller's driver, which writes the read bytes
 * straight into it.
 */
typedef struct I2CHidBus {
    uuid_t                  ControllerId;
    uuid_t                  ControllerDriver;
    uint16_t                Address;
    char                    Controller[ACPI_DEVICE_MAX_PATH];
    enum I2CHidBufferState  BufferState;
    OSHandle_t              Buffer;
    SHMTransfer_t           Transfer;
    struct sys_shm_transfer Wire;
} I2CHidBus_t;

/**
 * @brief What happened to the call of one transfer.
 */
enum I2CHidBusCall {
    // The controller's driver answered. Answer and Status tell the rest.
    I2C_HID_CALL_ANSWERED,
    // The read buffer is lost, so no call was made.
    I2C_HID_CALL_BUFFER_LOST,
    // The call could not be sent.
    I2C_HID_CALL_NOT_SENT,
    // The controller's driver did not answer within the driver's limit. The
    // buffer is lost from then on.
    I2C_HID_CALL_NO_ANSWER,
    // The answer could not be read, or said more bytes were read than asked.
    I2C_HID_CALL_BAD_ANSWER
};

/**
 * @brief How one transfer ended. Call tells whether the controller's driver
 * answered. Answer is its result: OS_EOK when the transaction reached the
 * bus, else the error the contract names (OS_ETIMEOUT there means the
 * controller's setup still waits for the bus). Status is the controller's
 * status of a transaction that reached the bus. Read is the number of bytes
 * read, Expected the number asked for.
 */
typedef struct I2CHidBusResult {
    enum I2CHidBusCall  Call;
    oserr_t             Answer;
    enum ctt_i2c_status Status;
    uint32_t            Read;
    uint32_t            Expected;
} I2CHidBusResult_t;

/**
 * @brief Where the start of a device has come. Teardown undoes the steps
 * from the one reached. The interrupt keeps its own state (interrupt.h).
 */
enum I2CHidSetup {
    // Nothing was asked of deviced.
    I2C_HID_SETUP_NONE,
    // DevicePrepare failed. Teardown sends one DeviceStop.
    I2C_HID_SETUP_PREPARE_FAILED,
    // DevicePrepare succeeded.
    I2C_HID_SETUP_PREPARED,
    // The read buffer exists.
    I2C_HID_SETUP_BUFFER,
    // SET_POWER(ON) was accepted. Teardown sends SET_POWER(SLEEP).
    I2C_HID_SETUP_POWERED
};

/**
 * @brief The life of a device as the worker and the event loop see it.
 */
enum I2CHidRunState {
    // The start job runs. Interrupts are counted in Pending.
    I2C_HID_STARTING,
    // The worker reads reports after each interrupt.
    I2C_HID_RUNNING,
    // A stop came while the start ran. The start ends after the step it is
    // in, and the start job tears the device down.
    I2C_HID_STOPPING_START,
    // No new read starts. The job that set the teardown running tears the
    // device down.
    I2C_HID_STOPPING
};

/**
 * @brief Whether a teardown of the device runs. Only the job that sets
 * I2C_HID_TEARDOWN_RUNNING tears the device down, so two stops never free it
 * twice. A teardown that fails leaves I2C_HID_TEARDOWN_FAILED, and a later
 * stop tries again.
 */
enum I2CHidTeardownState {
    I2C_HID_TEARDOWN_NONE,
    I2C_HID_TEARDOWN_RUNNING,
    I2C_HID_TEARDOWN_FAILED
};

/**
 * @brief Whether the device's input still flows. I2C_HID_INPUT_STOPPED: the
 * last I2C_HID_RETRY_ROUNDS rounds in a row ended without "no report" (edge
 * line) or with a failed read (level line), the read buffer is lost, or a level
 * line could not be unmasked. The device's pin may stay asserted, and only a new
 * interrupt starts a round. A round that ends with "no report", or with a report
 * on a level line, makes it flow again.
 */
enum I2CHidInputState {
    I2C_HID_INPUT_FLOWING,
    I2C_HID_INPUT_STOPPED
};

/**
 * @brief Whether the worker job of a device runs.
 */
enum I2CHidWorkerState {
    I2C_HID_WORKER_NONE,
    I2C_HID_WORKER_RUNNING,
    I2C_HID_WORKER_DONE
};

/**
 * @brief Whether a kind of fault has been logged for a device. Each kind is
 * logged once, later ones are only counted, so a device that keeps failing
 * does not fill the screen.
 */
enum I2CHidFaultLog {
    I2C_HID_FAULT_NOT_LOGGED,
    I2C_HID_FAULT_LOGGED
};

/**
 * @brief The faults of a running device, counted by the worker.
 * BadReports: reports whose length field does not fit the read.
 * FailedReads: reads that did not finish on the bus.
 * LimitHits: rounds that ended at I2C_HID_READS_PER_INTERRUPT reads.
 * FailedRounds: rounds that ended with failed reads (I2C_HID_READ_FAILED).
 * InputStops: times the input stopped after I2C_HID_RETRY_ROUNDS rounds.
 * TeardownLog: whether a failed teardown was logged.
 */
typedef struct I2CHidFaults {
    uint32_t            BadReports;
    uint32_t            FailedReads;
    uint32_t            LimitHits;
    uint32_t            FailedRounds;
    uint32_t            InputStops;
    enum I2CHidFaultLog BadReportLog;
    enum I2CHidFaultLog FailedReadLog;
    enum I2CHidFaultLog InputStopLog;
    enum I2CHidFaultLog TeardownLog;
} I2CHidFaults_t;

/**
 * @brief What a round of reads does with the reports it gets.
 * I2C_HID_REPORTS_DELIVER gives them to the HID core. I2C_HID_REPORTS_DROP
 * drops them and logs nothing: the reads of the reset, before the report
 * descriptor is known.
 */
enum I2CHidReportUse {
    I2C_HID_REPORTS_DELIVER,
    I2C_HID_REPORTS_DROP
};

/**
 * @brief How a round of reads ended.
 */
enum I2CHidReadEnd {
    // The device answered "no report" (length 0).
    I2C_HID_READ_EMPTY,
    // Level line: the one read of the round gave a report, or one with a bad
    // length that was dropped.
    I2C_HID_READ_ONE,
    // Edge line: I2C_HID_READS_PER_INTERRUPT reads without a "no report".
    I2C_HID_READ_LIMIT,
    // Edge line: I2C_HID_FAILED_READS_IN_A_ROW reads failed in a row. Level line:
    // the one read failed.
    I2C_HID_READ_FAILED,
    // The read buffer is lost: no read can be made any more.
    I2C_HID_READ_BUFFER_LOST,
    // The device stops.
    I2C_HID_READ_STOPPED
};

/**
 * @brief How the wait for the reset report ended.
 */
enum I2CHidResetEnd {
    // The device signalled and answered with a length-0 report.
    I2C_HID_RESET_ACKNOWLEDGED,
    // I2C_HID_RESET_LIMIT_MS passed without that. Logged once.
    I2C_HID_RESET_TIMED_OUT,
    // The read buffer was lost while waiting.
    I2C_HID_RESET_BUFFER_LOST,
    // The device stops.
    I2C_HID_RESET_STOPPED
};

/**
 * @brief One HID over I2C device that the driver serves.
 * Header is keyed by DeviceId. Path is the device's ACPI path. Name names the
 * device in log lines: the path, and its vendor and product once the HID
 * descriptor was read. DescriptorRegister is the HID descriptor register
 * that the device's _DSM answered. InterruptIndex is the bus's index of its interrupt line.
 * State is the part of the HID core. Pending counts the interrupts the
 * worker has not read after yet. Input tells whether reports still flow.
 * Teardown and TeardownStatus tell whether a teardown runs or failed, and
 * with which error. The module's condition (device.c) is signaled when
 * RunState, Worker, Teardown or Pending change. There is one condition for
 * all devices, so a job that waits for a device that gets freed does not
 * wait on freed memory.
 */
typedef struct I2CHidDevice {
    element_t              Header;
    uuid_t                 DeviceId;
    char                   Path[ACPI_DEVICE_MAX_PATH];
    char                   Name[ACPI_DEVICE_MAX_PATH + 16];
    uint16_t               DescriptorRegister;
    uint32_t               InterruptIndex;
    I2CHidBus_t            Bus;
    I2CHidInterrupt_t      Interrupt;
    I2CHidDescriptor_t     Descriptor;
    HIDState_t             State;
    enum I2CHidSetup       Setup;
    enum I2CHidRunState    RunState;
    enum I2CHidWorkerState   Worker;
    enum I2CHidTeardownState Teardown;
    oserr_t                  TeardownStatus;
    enum I2CHidInputState    Input;
    uint32_t                 Pending;
    I2CHidFaults_t           Faults;
} I2CHidDevice_t;

/******************************************************************************
 * device.c
 *****************************************************************************/

/**
 * @brief Set up the module lock. Call once, before anything else.
 */
__EXTERN void
I2CHidDevicesInitialize(void);

/**
 * @brief Start a device that deviced gave to the driver. Every step either
 * finishes or logs one error line that names the device, the step and the
 * reason, after which the device is torn down and forgotten. A good start
 * logs one debug line.
 * @param deviceId ACPI device of the HID device.
 * @param path     Its ACPI path. Copied.
 */
__EXTERN void
I2CHidDeviceRegister(
    _In_ uuid_t      deviceId,
    _In_ const char* path);

/**
 * @brief Stop a device: the worker leaves after its current read, the device
 * is put to sleep when its bus still answers, the interrupt and the buffer
 * are released and deviced is told. A device that still starts has its
 * start end early, and the start job tears it down. When another stop
 * already runs, this one waits for it and returns its result.
 * @return OS_EOK, OS_ENOENT for an unknown device, or the error of the
 *         teardown step that failed. The device then stays listed, and a
 *         later stop tries again.
 */
__EXTERN oserr_t
I2CHidDeviceUnregister(
    _In_ uuid_t deviceId);

/**
 * @brief Stop every device, for module unload. Each device gets one stop,
 * also when the stop of another one failed.
 */
__EXTERN void
I2CHidDevicesReleaseAll(void);

/**
 * @brief Handle an I/O set event if it belongs to a device's interrupt. Never
 * waits for a transfer.
 * @return OS_EOK when it was a device's interrupt, OS_ENOENT otherwise.
 */
__EXTERN oserr_t
I2CHidDevicesHandleEvent(
    _In_ int descriptor);

/**
 * @brief Tell whether the driver serves a running device.
 * @return 1 when the device runs, 0 otherwise.
 */
__EXTERN int
I2CHidDeviceServes(
    _In_ uuid_t deviceId);

/**
 * @brief List the input types of a running device (HIDStateInputTypes).
 * @return OS_EOK with the types in types and their number in count,
 *         OS_ENOENT when the device does not run, or OS_EDEVFAULT when its
 *         input has stopped (I2C_HID_INPUT_STOPPED).
 */
__EXTERN oserr_t
I2CHidDeviceInputTypes(
    _In_  uuid_t             deviceId,
    _Out_ enum HIDInputType* types,
    _In_  size_t             capacity,
    _Out_ size_t*            count);

/**
 * @brief Tell whether a device stops, so a round of reads ends early.
 * @return 1 while the device stops, 0 otherwise.
 */
__EXTERN int
I2CHidDeviceIsStopping(
    _In_ I2CHidDevice_t* device);

/**
 * @brief Wait for an interrupt of a starting device and take it.
 * @param device   The device. The caller is its start job.
 * @param deadline Monotonic time at which the wait ends.
 * @return OS_EOK when an interrupt was taken, OS_ETIMEOUT at the deadline,
 *         OS_ECANCELLED when the device stops, or OS_EUNKNOWN when the wait
 *         itself failed, logged once.
 */
__EXTERN oserr_t
I2CHidDeviceWaitInterrupt(
    _In_ I2CHidDevice_t*        device,
    _In_ const struct timespec* deadline);

/**
 * @brief Forget the interrupts counted so far. The start job calls it right
 * before it sends RESET, so only an interrupt after the RESET counts as its
 * answer.
 * @return 1 when there was one, 0 otherwise. A level line is then still masked
 *         (I2CHidDeviceFinishInterrupt).
 */
__EXTERN int
I2CHidDeviceClearInterrupts(
    _In_ I2CHidDevice_t* device);

/**
 * @brief End the interrupt of a level line after its read, so the kernel
 * unmasks the line. Does nothing for an edge line. After a failed read this
 * waits I2C_HID_RETRY_PAUSE_US first. The line stays masked when the read buffer
 * is lost, as the device can't be read any more and the line would fire without
 * end, and when the device stops, as its teardown destroys the interrupt.
 * A failure is logged and stops the input for good.
 * @param device The device. The caller is the job that made the read.
 * @param end    How the read ended.
 */
__EXTERN void
I2CHidDeviceFinishInterrupt(
    _In_ I2CHidDevice_t*    device,
    _In_ enum I2CHidReadEnd end);

/******************************************************************************
 * protocol.c
 *****************************************************************************/

/**
 * @brief Decode the 30 bytes of a HID descriptor.
 */
__EXTERN void
I2CHidDescriptorDecode(
    _In_  const uint8_t*      bytes,
    _Out_ I2CHidDescriptor_t* descriptor);

/**
 * @brief Check a decoded HID descriptor, and check that one read
 * of the contract can take an input report and the report descriptor.
 */
__EXTERN enum I2CHidDescriptorCheck
I2CHidDescriptorCheck(
    _In_ const I2CHidDescriptor_t* descriptor);

/**
 * @brief Log the one error line of a start step that failed in a transfer:
 * "HID <id>: <name>: <step> failed: <reason>".
 * @param device The device.
 * @param step   What the step did, for example "SET_POWER(ON)".
 * @param result How the transfer ended.
 */
__EXTERN void
I2CHidLogStepFailure(
    _In_ I2CHidDevice_t*          device,
    _In_ const char*              step,
    _In_ const I2CHidBusResult_t* result);

/**
 * @brief Read and check the HID descriptor. Logs one error line on failure.
 * On success device->Descriptor holds it and device->Name names the vendor
 * and the product.
 * @return OS_EOK, or the error of the step.
 */
__EXTERN oserr_t
I2CHidReadHidDescriptor(
    _InOut_ I2CHidDevice_t* device);

/**
 * @brief Send SET_POWER. A SET_POWER(ON) that fails is sent once more after
 * 500 us, and a good one is followed by a 60 ms pause, since some devices need both.
 * @param device The device, with its HID descriptor read.
 * @param state  I2C_HID_POWER_ON or I2C_HID_POWER_SLEEP.
 * @param result Receives how the last transfer ended.
 * @return OS_EOK, or the error of the transfer. Nothing is logged.
 */
__EXTERN oserr_t
I2CHidSetPower(
    _InOut_ I2CHidDevice_t*    device,
    _In_    uint8_t            state,
    _Out_   I2CHidBusResult_t* result);

/**
 * @brief Send RESET and wait for its answer: an interrupt and a length-0
 * report, within I2C_HID_RESET_LIMIT_MS. A device that does not answer in
 * time gets one warning, and the start goes on. On an edge line the reports
 * are read until "no report" either way, which also empties a device whose line
 * was asserted before the driver turned the interrupt on. Such a device gave no
 * edge for the answer, so it costs the whole I2C_HID_RESET_LIMIT_MS.
 * On a level line each interrupt gets one read, also one that came before the
 * RESET.
 * @param device The device, with its interrupt turned on.
 * @param end    Receives how the wait ended.
 * @return OS_EOK, the error of the RESET command, or the error of the wait,
 *         each logged once.
 */
__EXTERN oserr_t
I2CHidReset(
    _InOut_ I2CHidDevice_t*      device,
    _Out_   enum I2CHidResetEnd* end);

/**
 * @brief Read the report descriptor into the read buffer. Logs one error
 * line on failure.
 * @param device The device, with its HID descriptor read.
 * @param bytes  Receives the descriptor, inside the read buffer. It is valid
 *               until the next transfer of the device.
 * @return OS_EOK, or the error of the step.
 */
__EXTERN oserr_t
I2CHidReadReportDescriptor(
    _InOut_ I2CHidDevice_t* device,
    _Out_   const uint8_t** bytes);

/**
 * @brief Read input reports. On an edge line until the device answers "no
 * report", at most I2C_HID_READS_PER_INTERRUPT of them. On a level line one, and
 * the caller then calls I2CHidDeviceFinishInterrupt.
 * @param device The device. Only one job reads at a time.
 * @param use    What to do with the reports.
 * @return How the round ended.
 */
__EXTERN enum I2CHidReadEnd
I2CHidReadReports(
    _InOut_ I2CHidDevice_t*      device,
    _In_    enum I2CHidReportUse use);

/******************************************************************************
 * bus.c
 *****************************************************************************/

/**
 * @brief Create the read buffer of a device and its description for the
 * controller's driver.
 * @return OS_EOK, or the error of the shared memory or grant call.
 */
__EXTERN oserr_t
I2CHidBusOpen(
    _InOut_ I2CHidBus_t* bus);

/**
 * @brief Release the read buffer. An abandoned buffer is released too: the
 * controller's driver keeps its own mapping until it is done with it.
 */
__EXTERN void
I2CHidBusClose(
    _InOut_ I2CHidBus_t* bus);

/**
 * @brief The read buffer, where the bytes of the last read are.
 */
__EXTERN uint8_t*
I2CHidBusData(
    _In_ I2CHidBus_t* bus);

/**
 * @brief Run one transaction with the device through the controller's
 * driver: write writeData when writeLength is not 0, then read readLength
 * bytes into the read buffer after a repeated START when readLength is
 * not 0.
 * @param bus         The connection.
 * @param writeData   Bytes to write, at most CTT_I2C_LIMIT_WRITE_BYTES.
 * @param writeLength Number of bytes to write.
 * @param readLength  Number of bytes to read, at most CTT_I2C_LIMIT_READ_BYTES.
 * @param result      Receives how the transfer ended.
 * @return OS_EOK when every byte was written and read. OS_EBUSY when the
 *         buffer is lost, before this call or by it (no answer in time).
 *         OS_EPROTOCOL when the call failed, the answer could not be read, or
 *         the transaction reached the bus and ended early. Otherwise the
 *         controller driver's answer. result tells which.
 */
__EXTERN oserr_t
I2CHidBusTransfer(
    _InOut_ I2CHidBus_t*       bus,
    _In_    const uint8_t*     writeData,
    _In_    uint32_t           writeLength,
    _In_    uint32_t           readLength,
    _Out_   I2CHidBusResult_t* result);

/**
 * @brief Write in words why a transfer failed, for a log line, for example
 * "no answer at address 0x15 on \_SB_.IC20 (NACK on the address: no device
 * answers at that address)".
 * @param bus    The connection.
 * @param result The result of the transfer.
 * @param text   Receives the text. Always ends with a zero byte.
 * @param size   Size of text in bytes.
 */
__EXTERN void
I2CHidBusDescribe(
    _In_  const I2CHidBus_t*       bus,
    _In_  const I2CHidBusResult_t* result,
    _Out_ char*                    text,
    _In_  size_t                   size);

/******************************************************************************
 * events.c
 *****************************************************************************/

/**
 * @brief The event functions of the HID core for a device: key, button and
 * pointer events go to every ctt_input subscriber.
 */
__EXTERN void
I2CHidEventsFor(
    _In_  I2CHidDevice_t* device,
    _Out_ HIDEvents_t*    events);

#endif //!__I2C_HID_H__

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
 * Serial contract (protocols/contracts/serial.gr): the client requests and
 * the events sent to subscribers.
 *
 * Every request handler has the same shape: lock and find the port, run the
 * request if the port serves, unlock, then send the answer. A device that is
 * unknown or does not serve gives OS_ENOENT.
 */

#include <ddk/utils.h>
#include <errno.h>

#include <ctt_serial_service_server.h>

#include "pl011.h"

extern gracht_server_t* __crt_get_module_server(void);

static bool g_protocolRegistered;

// A failed send cannot be answered again. The client runs into its own
// timeout, so the line here only says why.
static void
__LogUnsentAnswer(
    _In_ uuid_t      deviceId,
    _In_ const char* answer,
    _In_ int         result)
{
    if (result != 0) {
        ERROR("PL011 %u: sending the %s answer failed: %i", deviceId, answer, result);
    }
}

// The contract and the hardware layer number their settings differently.
// Values the contract does not define are left out of range, so the
// hardware layer refuses them.
static void
__LineFromContract(
    _In_  const struct ctt_serial_line* contract,
    _Out_ Pl011Line_t*                  line)
{
    line->BaudRate = contract->baud_rate;
    line->DataBits = contract->data_bits;
    line->StopBits = (uint32_t)contract->stop_bits;

    switch (contract->parity) {
        case CTT_SERIAL_PARITY_NONE: line->Parity = PL011_PARITY_NONE; break;
        case CTT_SERIAL_PARITY_ODD: line->Parity = PL011_PARITY_ODD; break;
        case CTT_SERIAL_PARITY_EVEN: line->Parity = PL011_PARITY_EVEN; break;
        default: line->Parity = (enum Pl011Parity)-1; break;
    }

    switch (contract->flow_control) {
        case CTT_SERIAL_FLOW_CONTROL_NONE: line->FlowControl = PL011_FLOW_CONTROL_NONE; break;
        case CTT_SERIAL_FLOW_CONTROL_RTS_CTS: line->FlowControl = PL011_FLOW_CONTROL_RTS_CTS; break;
        default: line->FlowControl = (enum Pl011FlowControl)-1; break;
    }
}

static void
__LineToContract(
    _In_  const Pl011Line_t*      line,
    _Out_ struct ctt_serial_line* contract)
{
    static const enum ctt_serial_parity parities[] = {
        [PL011_PARITY_NONE] = CTT_SERIAL_PARITY_NONE,
        [PL011_PARITY_ODD] = CTT_SERIAL_PARITY_ODD,
        [PL011_PARITY_EVEN] = CTT_SERIAL_PARITY_EVEN
    };

    contract->baud_rate = line->BaudRate;
    contract->data_bits = (uint8_t)line->DataBits;
    contract->parity = parities[line->Parity];
    contract->stop_bits = line->StopBits == 2U ? CTT_SERIAL_STOP_BITS_TWO : CTT_SERIAL_STOP_BITS_ONE;
    contract->flow_control = line->FlowControl == PL011_FLOW_CONTROL_RTS_CTS ?
        CTT_SERIAL_FLOW_CONTROL_RTS_CTS : CTT_SERIAL_FLOW_CONTROL_NONE;
}

// Removes the subscriber at index by moving the last one into its place.
static void
__RemoveSubscriber(
    _InOut_ Pl011Port_t* port,
    _In_    uint32_t     index)
{
    port->SubscriberCount--;
    port->Subscribers[index] = port->Subscribers[port->SubscriberCount];
}

oserr_t
Pl011ServiceRegister(void)
{
    int result;

    if (g_protocolRegistered) {
        return OS_EOK;
    }

    result = gracht_server_register_protocol(__crt_get_module_server(), &ctt_serial_server_protocol);
    if (result) {
        ERROR("PL011: registering the serial protocol failed: %i", result);
        return OS_EUNKNOWN;
    }
    g_protocolRegistered = true;
    return OS_EOK;
}

void
Pl011ServiceNotify(
    _InOut_ Pl011Port_t* port)
{
    uint32_t available = Pl011BufferCount(&port->Receive);
    bool     receiveDue;
    bool     transmitDue;
    uint32_t i = 0;
    int      result;

    // With no subscriber the notices stay due, so a client that subscribes
    // later still hears about bytes that are already waiting.
    if (port->SubscriberCount == 0) {
        return;
    }

    receiveDue = available != 0 && port->ReceiveNotice == PL011_RECEIVE_NOTICE_DUE;
    transmitDue = port->TransmitNotice == PL011_TRANSMIT_NOTICE_WANTED && Pl011BufferCount(&port->Transmit) == 0;
    if (!receiveDue && !transmitDue) {
        return;
    }

    // A send fails when the client has gone away, or when too many messages
    // wait for a client that does not read. It is then removed, and the
    // subscriber moved into its place is sent to in the same pass.
    while (i < port->SubscriberCount) {
        gracht_conn_t client = port->Subscribers[i];
        const char*   event = NULL;

        result = 0;
        if (receiveDue) {
            event = "data_received";
            result = ctt_serial_event_data_received_single(__crt_get_module_server(), client, port->DeviceId, available);
        }
        if (result == 0 && transmitDue) {
            event = "transmit_ready";
            result = ctt_serial_event_transmit_ready_single(__crt_get_module_server(), client, port->DeviceId);
        }

        // errno tells why: for example ENOENT when gracht no longer knows
        // the client, ECANCELED when its program has ended, or ENOBUFS when
        // too many messages wait for it.
        if (result != 0) {
            WARNING("PL011 %u: sending %s to client %i failed (%i, errno %i), removing the subscriber",
                port->DeviceId, event, (int)client, result, errno);
            __RemoveSubscriber(port, i);
            continue;
        }
        i++;
    }

    // A notice counts as sent only when a subscriber is left that got it.
    // If every send failed, it stays due for the next client.
    if (port->SubscriberCount == 0) {
        return;
    }
    if (receiveDue) {
        port->ReceiveNotice = PL011_RECEIVE_NOTICE_SENT;
    }
    if (transmitDue) {
        port->TransmitNotice = PL011_TRANSMIT_NOTICE_NONE;
    }
}

// Tells a client that just subscribed about bytes that earlier subscribers
// were already told about. Without this it would wait for the next arrival
// after an emptying read, which may never come. A client that cannot be
// reached is removed again.
static void
__NotifyNewSubscriber(
    _InOut_ Pl011Port_t* port)
{
    uint32_t      index = port->SubscriberCount - 1U;
    gracht_conn_t client = port->Subscribers[index];
    uint32_t      available = Pl011BufferCount(&port->Receive);
    int           result;

    if (available == 0 || port->ReceiveNotice != PL011_RECEIVE_NOTICE_SENT) {
        return;
    }

    result = ctt_serial_event_data_received_single(__crt_get_module_server(), client, port->DeviceId, available);
    if (result != 0) {
        WARNING("PL011 %u: sending data_received to new client %i failed (%i, errno %i), removing the subscriber",
            port->DeviceId, (int)client, result, errno);
        __RemoveSubscriber(port, index);
    }
}

void
ctt_serial_get_line_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId)
{
    struct ctt_serial_line line = { 0 };
    Pl011Port_t*           port;
    oserr_t                oserr = OS_ENOENT;
    int                    result;

    port = Pl011PortLock(deviceId);
    if (port != NULL) {
        __LineToContract(&port->Hardware.Line, &line);
        oserr = OS_EOK;
    }
    Pl011PortUnlock();

    result = ctt_serial_get_line_response(message, oserr, &line);
    __LogUnsentAnswer(deviceId, "line settings", result);
}

void
ctt_serial_set_line_invocation(
    _In_ struct gracht_message*        message,
    _In_ const uuid_t                  deviceId,
    _In_ const struct ctt_serial_line* line)
{
    Pl011Port_t* port;
    Pl011Line_t  wanted;
    oserr_t      oserr = OS_ENOENT;
    int          result;

    port = Pl011PortLock(deviceId);
    if (port != NULL) {
        __LineFromContract(line, &wanted);
        oserr = Pl011HardwareSetLine(&port->Hardware, &wanted, &port->Receive);
        if (oserr == OS_EOK) {
            NOTICE("PL011 %u: line set to %u baud, %u data bits, parity %u, %u stop bits", deviceId,
                wanted.BaudRate, wanted.DataBits, wanted.Parity, wanted.StopBits);
        } else {
            WARNING("PL011 %u: changing the line settings failed: %u", deviceId, oserr);
        }

        // The change may have taken bytes from the receive FIFO, and the
        // transmit FIFO is empty now, so both sides get a pass.
        Pl011PortService(port);
    }
    Pl011PortUnlock();

    result = ctt_serial_set_line_response(message, oserr);
    __LogUnsentAnswer(deviceId, "line change", result);
}

void
ctt_serial_write_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint8_t*         data,
    _In_ const uint32_t         data_count)
{
    Pl011Port_t* port;
    uint32_t     written = 0;
    oserr_t      oserr = OS_ENOENT;
    int          result;

    port = Pl011PortLock(deviceId);
    if (port != NULL) {
        if (data_count > CTT_SERIAL_LIMIT_TRANSFER_BYTES) {
            oserr = OS_EINVALPARAMS;
        } else {
            written = Pl011BufferWrite(&port->Transmit, data, data_count);
            if (written < data_count) {
                port->TransmitNotice = PL011_TRANSMIT_NOTICE_WANTED;
            }

            // Start sending now. The transmit cause takes over once the
            // FIFO is full.
            Pl011PortService(port);
            oserr = OS_EOK;
        }
    }
    Pl011PortUnlock();

    result = ctt_serial_write_response(message, oserr, written);
    __LogUnsentAnswer(deviceId, "write", result);
}

void
ctt_serial_read_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         maxLength)
{
    uint8_t      data[CTT_SERIAL_LIMIT_TRANSFER_BYTES];
    Pl011Port_t* port;
    uint32_t     taken = 0;
    oserr_t      oserr = OS_ENOENT;
    int          result;

    port = Pl011PortLock(deviceId);
    if (port != NULL) {
        taken = Pl011BufferRead(
            &port->Receive,
            data,
            maxLength < CTT_SERIAL_LIMIT_TRANSFER_BYTES ? maxLength : CTT_SERIAL_LIMIT_TRANSFER_BYTES
        );

        // Once the client has taken everything, the next arrival is news.
        if (Pl011BufferCount(&port->Receive) == 0) {
            port->ReceiveNotice = PL011_RECEIVE_NOTICE_DUE;
        }
        oserr = OS_EOK;
    }
    Pl011PortUnlock();

    result = ctt_serial_read_response(message, oserr, data, taken);
    __LogUnsentAnswer(deviceId, "read", result);
}

void
ctt_serial_get_counters_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId)
{
    struct ctt_serial_counters counters = { 0 };
    Pl011Port_t*               port;
    oserr_t                    oserr = OS_ENOENT;
    int                        result;

    port = Pl011PortLock(deviceId);
    if (port != NULL) {
        counters.received_bytes = port->Hardware.Counters.Received;
        counters.sent_bytes = port->Hardware.Counters.Sent;
        counters.framing_errors = port->Hardware.Counters.FramingErrors;
        counters.parity_errors = port->Hardware.Counters.ParityErrors;
        counters.breaks = port->Hardware.Counters.Breaks;
        counters.overruns = port->Hardware.Counters.Overruns;
        counters.dropped = port->Hardware.Counters.Dropped;
        oserr = OS_EOK;
    }
    Pl011PortUnlock();

    result = ctt_serial_get_counters_response(message, oserr, &counters);
    __LogUnsentAnswer(deviceId, "counters", result);
}

void
ctt_serial_subscribe_port_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId)
{
    Pl011Port_t* port;
    oserr_t      oserr = OS_ENOENT;
    int          result;

    port = Pl011PortLock(deviceId);
    if (port != NULL) {
        oserr = OS_EOK;
        for (uint32_t i = 0; i < port->SubscriberCount; i++) {
            if (port->Subscribers[i] == message->client) {
                oserr = OS_EEXISTS;
                break;
            }
        }

        if (oserr == OS_EOK && port->SubscriberCount == CTT_SERIAL_LIMIT_SUBSCRIBERS) {
            oserr = OS_EBUSY;
        }

        // Events are sent to the client with the _single calls, which only
        // reach a client the gracht server knows. On the Vali IPC link a
        // client is known after its first gracht subscribe or after this
        // registration. Without it every event failed with ENOENT, and the
        // subscriber was removed.
        if (oserr == OS_EOK && gracht_server_register_client(message)) {
            ERROR("PL011 %u: registering client %i for events failed (errno %i)",
                port->DeviceId, (int)message->client, errno);
            oserr = OS_EOOM;
        }

        if (oserr == OS_EOK) {
            port->Subscribers[port->SubscriberCount++] = message->client;

            // Bytes that are already waiting are announced now: to this
            // client alone when others were told before, or to everyone
            // when nobody has been told yet.
            __NotifyNewSubscriber(port);
            Pl011ServiceNotify(port);
        }
    }
    Pl011PortUnlock();

    result = ctt_serial_subscribe_port_response(message, oserr);
    __LogUnsentAnswer(deviceId, "subscribe_port", result);
}

void
ctt_serial_unsubscribe_port_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId)
{
    Pl011Port_t* port;
    oserr_t      oserr = OS_ENOENT;
    int          result;

    port = Pl011PortLock(deviceId);
    if (port != NULL) {
        for (uint32_t i = 0; i < port->SubscriberCount; i++) {
            if (port->Subscribers[i] == message->client) {
                __RemoveSubscriber(port, i);
                oserr = OS_EOK;
                break;
            }
        }
    }
    Pl011PortUnlock();

    result = ctt_serial_unsubscribe_port_response(message, oserr);
    __LogUnsentAnswer(deviceId, "unsubscribe_port", result);
}

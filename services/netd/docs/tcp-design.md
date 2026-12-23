# TCP design

[Documentation index](README.md)

Status: approved on 2026-12-21. The owner chose the recommended answer for
every question under "Decisions for the owner", which covers the list under
"New mechanisms". Stages T1 and T2 are built and tested (2026-12-21), and
stage T3 on 2026-12-22. Stage T4, the layer, is built and passes its host tests
and the QEMU boots of a whole rebuild (2026-12-23). The module is in the stack and answers segments that reach no
connection with a reset. The layer has stream sockets on it. No client can open
one yet, which is stage T5.

TCP over IPv4 for `AF_INET` `SOCK_STREAM` sockets. The protocol lives in a new
module, `stack/protocols/tcp/`, with the prefix `NetTcp`. The Internet socket
layer (`stack/api/inet/`) connects it to the two shared pipes of a socket, and
`sockets/domains/internet.c` connects the socket RPC to the layer, the same
three steps UDP took.

The main choice: a connection has no buffers of its own. Its send buffer is
the send pipe and its receive buffer is the receive pipe. Sent bytes stay in
the send pipe until the peer acknowledges them. Received bytes are written
into the receive pipe at the place they belong, also when they arrive out of
order.

## What was checked in the sources

- The client side of a stream socket exists. `__SendStream` in
  [net.c](../../../librt/libos/services/net.c) writes bytes with
  `streambuffer_stream_out` and posts `IOSETOUT`. `__RecvStream` reads with
  `streambuffer_stream_in`. Neither frames the bytes.
- A stream pipe has two indices on each side, one for bytes that were taken
  and one for bytes that were finished (`consumer_index`,
  `consumer_comitted_index`, and the same pair for the producer, in
  [streambuffer.h](../../../librt/libds/include/ds/streambuffer.h)). A writer
  counts its room from `consumer_comitted_index`. So a single reader can read
  bytes and leave them in the pipe, and the room is only given back when it
  moves that index. The format needs no change for that.
- No code sets `STREAMBUFFER_DISABLED` today. The read and write loops in
  [streambuffer.c](../../../librt/libds/streambuffer.c) test it once, before
  the loop, and a sleeper waits on the finished index of the other side. A
  reader that sleeps on an empty pipe can therefore not be woken without new
  bytes. A local socket whose peer closes has this problem today.
- `OSSocketRecv` returns `OS_ELINKINVAL` for a disabled pipe before it reads,
  so bytes left in the pipe would be lost.
- The port table ([ports.h](../stack/protocols/transport/ports.h)) already has
  what TCP needs: `BOUND` for a listener, `CONNECTED` for an active open,
  `ACCEPTED` for a connection of a listener, and the lookup order for them.
- The operation engine has the state `PENDING` and the types `NET_OP_CONNECT`
  and `NET_OP_ACCEPT` (`stack/api/operations/operation.h`).
  The handlers of the layer end at once today. A pending connect needs no
  engine change. (2026-12-23: the engine was replaced by the request slot of the
  socket record. "Connect" in section 5 describes it.)
- IP output ([output.h](../stack/routing/output/output.h)) writes the payload
  straight from the memory of the sender, has `Target.HasSource` to keep a source
  address, and `NetOutputQueryChoice`, which gives the MTU and was written for
  a transport. The bridge has 8 data places per interface
  ([config.c](../runtime/config.c)) and keeps one of them for each protocol that
  has no frame there, so TCP alone gets 6. (When this was written, output kept
  64 requests and TCP was to use their `Stash` mode. Both went on 2026-12-23.)
- `NetIpv4Register` has four handler slots and two are used. The protocol
  number 6 is defined in [ipv4.h](../stack/protocols/ipv4/ipv4.h).
- ICMP only sends errors. A received ICMP error is not handed to a transport.
- The timer queue has 256 entries and moves an entry in place
  (`NetTimerUpdate`).
- The Internet socket layer has 64 sockets, one bit each in its 64-bit masks.
- libds has SipHash ([hash_sip.h](../../../librt/libds/include/ds/hash_sip.h)).
- The random source is the placeholder of
  [random.h](../runtime/random.h), seeded from the clock. The kernel has no
  entropy source. Only the CPUID bit of RDRAND is defined.
- `SocketShutdownImpl` refuses a close of one direction with
  `OS_ENOTSUPPORTED`. libc has `shutdown`, which calls `OSSocketShutdown`.
- libos has `OS_ECONNREFUSED`, `OS_ECONNABORTED`, `OS_ETIMEOUT`,
  `OS_EHOSTUNREACHABLE`, `OS_ENOTCONNECTED` and `OS_EISCONNECTED`. It has no
  code for ECONNRESET or EPIPE.
- The QEMU runners of `testing/net/` talk to the guest in whole Ethernet
  frames over a UDP socket netdev, and serve DHCP themselves.

The Linux behavior quoted below was read from the Linux master sources on
2026-12-21. A line that ends with "from memory" was not.

## Scope

In the first version: RFC 9293 (states, sequence checks, both ways of opening
and closing, resets), RFC 6298 (retransmission timer), RFC 5681 and RFC 6582
(Reno and NewReno), RFC 6928 (first window of 10 segments), delayed
acknowledgments, the Nagle algorithm, zero window probes, the MSS option,
segments out of order, RFC 5961 (challenge acknowledgments), RFC 6528 (first
sequence numbers).

After the first version, each as its own step: window scaling and timestamps
(RFC 7323), SACK (RFC 2018), `TCP_NODELAY`, `SO_KEEPALIVE`, non-blocking
connect and a writable event for I/O sets.

Left out: IPv6 (the records hold `NetAddress_t`, so the family is open), path
MTU discovery, ICMP errors for a connection, SYN cookies, urgent data (the
urgent pointer is ignored, as RFC 6093 advises), `SO_REUSEADDR`, CUBIC.

The pipes are 64 KiB by default, which the 16-bit window field covers.
Window scaling only matters once a socket can ask for larger pipes.

## 1. The pipes are the buffers

### Send

1. The client writes bytes into the send pipe and posts `IOSETOUT`, as today.
   The monitor calls `NetInetSocketSendReady`, and the ready mask wakes the
   worker once per burst.
2. The worker tells TCP that the socket has new bytes. TCP asks the layer how
   many bytes the pipe holds and decides what to send (section 4).
3. For each segment TCP asks for the place of its bytes in the pipe, counted
   from the first byte the peer has not acknowledged. The bytes are copied
   from the pipe straight into the adapter slot. They stay in the pipe.
4. An acknowledgment moves the reader index of the pipe forward by the
   acknowledged bytes. That gives the room back to the client and wakes a
   writer that sleeps on a full pipe.
5. A retransmission reads the same bytes from the pipe again.

The room in the send pipe is the send buffer limit. A blocking `send` waits
in `streambuffer_stream_out` on the client side, so the worker never waits.

### Receive

1. A segment in order is copied from the adapter buffer into the receive
   pipe, right after the bytes that are there, and then made readable. A
   reader that sleeps is woken once per sleep, as for UDP.
2. A segment that is ahead of the next expected byte is copied into the free
   part of the pipe at the place it will have. It is not readable yet. TCP
   keeps a short list of the byte ranges it holds this way (8 ranges). When
   the missing bytes arrive, every range that now joins is made readable at
   once.
3. The window TCP advertises is the free room of the pipe. Every byte inside
   the window has a place in the pipe, so nothing is stored elsewhere.

The adapter buffer is released in the same pass in both cases.

### What libds needs

Four functions for a stream pipe, next to `streambuffer_packet_spans`. They
fit the current layout of the header.

| Function | Use |
| --- | --- |
| `streambuffer_stream_peek_spans(stream, offset, length, spans)` | The place of `length` readable bytes, `offset` bytes after the oldest byte. One span, or two at the end of the ring. Nothing is taken. |
| `streambuffer_stream_consume(stream, length)` | Removes the oldest `length` bytes and wakes a sleeping writer. |
| `streambuffer_stream_reserve_spans(stream, offset, length, spans)` | The place of `length` bytes of free room, `offset` bytes after the newest readable byte. Nothing becomes readable. |
| `streambuffer_stream_commit(stream, length)` | Makes the next `length` bytes of free room readable and wakes a sleeping reader. |

The first pair needs a pipe with one reader, the second a pipe with one
writer. netd is the only reader of a send pipe and the only writer of a
receive pipe (decision 3 of stage 4 in
[inet-sockets-design.md](inet-sockets-design.md)).

### Copies

| | Send | Receive |
| --- | --- | --- |
| Copies of a byte | 2: client to pipe, pipe to adapter slot. 1 in netd. | 2: adapter buffer to pipe, pipe to client. 1 in netd. |
| Retransmission | 1 more, pipe to adapter slot. | |
| Out of order | | The same 2. No second copy when the gap closes. |
| Storage in netd | None per byte. | None per byte. |

Linux keeps sent data in the socket write queue until it is acknowledged, and
copies once from the user into it (from memory). It keeps segments out of order in a tree
(`tcp_data_queue_ofo`, `out_of_order_queue`) and moves them to the receive
queue when the gap closes (`tcp_ofo_queue`). Data is copied to the user in
`recvmsg`. So the pipe here plays the part of both Linux queues. Linux can
keep the received buffer itself. netd has to give the adapter buffer back, so
it copies once, to the final place.

### Trust

The client can write both pipes. Three consequences:

- A client can change bytes after they were sent once, and a retransmission
  then carries other bytes. Only its own connection is harmed.
- TCP keeps its own count of the bytes it has sent and the bytes it holds.
  When the shared indices say something that cannot be (fewer bytes than were
  sent, more readable bytes than netd made readable), the pipes are marked
  broken as today and the connection is reset.
- The libds functions still trust the shared header, the exposure that was
  accepted for UDP.

## 2. The module

`stack/protocols/tcp/`, a protocol module like UDP, only used on the worker.

| File | Contents |
| --- | --- |
| `tcp.h` | The interface for the layer. |
| `tcp-private.h` | Records and constants shared by the files below. |
| `tcp.c` | The module, the socket records, the port table, open, bind, listen, connect, close. |
| `input.c` | A received segment: checksum, lookup, the steps of RFC 9293 section 3.10.7. |
| `output.c` | What to send next, building a segment, acknowledgments, resets. |
| `timer.c` | The retransmission timer and its estimate, delayed acknowledgment, zero window probe, the life times of a connection. |
| `congestion.c` | Reno and NewReno behind three functions (acknowledged, duplicate, timed out), so another algorithm can replace them. |
| `assembly.c` | The list of byte ranges held ahead of the next expected byte. |
| `options.c` | Reading and writing header options. |
| `sequence.h` | Comparing 32-bit sequence numbers that wrap. |

One record per connection and per listener. The state is one enum with the
eleven states of RFC 9293. Reference, slot and generation work as for UDP. The
module gets 96 records: 64 with a socket of the layer, and 32 for connections
that no longer have one (TIME-WAIT, or still closing).

TCP does not know the pipes. Each socket gives it a table of functions, as a
UDP socket gives `NetUdpHandlers_t`:

| Function | Use |
| --- | --- |
| `SendLength` | The bytes in the send buffer, sent or not. |
| `SendSpans` | The place of bytes in the send buffer, by offset. |
| `SendConsume` | Bytes were acknowledged. |
| `ReceiveSpace` | The free room of the receive buffer. |
| `ReceiveSpans` | The place of free room in the receive buffer, by offset. |
| `ReceiveCommit` | Bytes are now in order and readable. |
| `Event` | Connected, failed, peer closed its side, reset, closed for good, a listener has a new connection. |

The host tests give TCP plain arrays behind this table. The layer gives it
the pipes.

## 3. A received segment

IPv4 hands over every packet of protocol 6. A segment that was sent to a
broadcast address is dropped. The checksum uses the result of the adapter
when there is one (`NetChecksumInitFromReceive`).

The port table finds the connection by all four values, then a listener. A
segment for no socket is answered with a reset, unless it is a reset itself.
Resets and challenge acknowledgments share a token bucket, like the ICMP
errors, so a flood cannot make netd send without limit.

The checks follow RFC 9293 section 3.10.7 in its order. From RFC 5961: a
reset is only obeyed when its sequence number is exactly the next expected
one, a reset elsewhere in the window and a SYN on a live connection get a
challenge acknowledgment, and an acknowledgment for bytes far outside what
was sent is dropped.

Acknowledgments are sent once per pass. A segment only marks its connection.
At the end of the pass (`OnPassEnd`) each marked connection decides once: it
acknowledges at once after a segment out of order, a closed gap, a FIN or two
full segments, and otherwise within 40 ms. All segments of a connection in
one pass then cost at most one acknowledgment. RFC 5681 asks for one per two
full segments, and a pass can hold more than two, so this is a known
difference. Linux does the same in effect when its receive path joins
segments before TCP sees them (GRO, from memory).

## 4. Sending

`NetTcpOutput` runs after new bytes from the client, after an
acknowledgment, after one of its own frames finished, and after a timer. It
sends while all of these hold:

- The peer window and the congestion window have room.
- The send buffer has bytes that were not sent, or a FIN is due.
- The Nagle rule allows it: a segment smaller than the MSS waits while
  earlier bytes are not acknowledged.
- The connection has fewer than 4 data segments under way.
- No segment of the connection waits for the link address of its next hop.

Each segment is one call of `NetOutputSend`. TCP keeps no record of a segment.
The source address is kept (`Target.HasSource`). `WriteSegment` writes the TCP
header with the newest acknowledgment and window, copies the text from the pipe
and asks for the checksum with `NetFrameSetChecksum`. The MSS comes from
`NetOutputQueryChoice` when the connection is made: the MTU less 40 bytes.

What the call answers decides how the connection goes on:

- Sent. The bytes went from the pipe into the adapter slot.
- Queued. The link address of the next hop is being asked for. The finished
  segment waits on the neighbor entry, and its bytes were copied into a packet
  block. The connection then sends no second SYN and no more data until all of
  its segments have ended (`NeighborWait`). An acknowledgment goes on the deadline
  of 40 ms.
- No room. Data waits for the end of any TCP segment or for the deadline of the
  connection. The bridge keeps a place for each protocol, so TCP usually has a
  segment of its own under way whose end wakes it. An acknowledgment waits 40 ms,
  and a SYN waits for its deadline.

A segment that was dropped is left to the retransmission deadline. Only the end
of a segment that left lets its connection go on at once. A segment that waited
leaves with the acknowledgment and window it was built with. A SYN to a host whose
link address is not known yet waits for ARP in the same way. Linux queues such a
packet on the neighbor entry as well (`__neigh_event_send`, `arp_queue`).

This describes the code since 2026-12-23. Before that a segment was a request of
the output engine, which parked it and held one of 16 segment records meanwhile.
Sixteen resets to a silent host stopped every connection for up to 3 seconds.

The limit of 4 segments per connection keeps one connection below the 6
places that TCP can have in the bridge. Throughput then follows how fast the
driver reports finished frames. The numbers are
starting points and are tuned with measurements later.

### Timers

A connection has three deadlines in its record: retransmission (shared with
the zero window probe, since only one of the two can run), delayed
acknowledgment, and life time (giving up a handshake, FIN-WAIT-2, TIME-WAIT).
It has one entry in the timer queue, at the earliest of the three. A deadline
that moves later, which happens with every acknowledgment, does not touch the
queue. The entry fires at the old time, finds nothing due and is set to the
new time. A deadline that moves earlier updates the entry at once.

Linux has one timer that the retransmission, the zero window probe, the loss
probe and the reordering timeout share, a delayed acknowledgment timer and a
keepalive timer (`tcp_init_xmit_timers`, `tcp_write_timer_handler`).

| Value | Proposed | Linux |
| --- | --- | --- |
| First retransmission time | 1 s | 1 s (`TCP_TIMEOUT_INIT`) |
| Shortest and longest retransmission time | 200 ms, 120 s | 200 ms, 120 s |
| Delayed acknowledgment | 40 ms | 40 ms to 200 ms |
| SYN and SYN-ACK retries | 6 and 5 | 6 and 5 |
| Data retries before the connection fails | 15 | 15 (`TCP_RETR2`) |
| TIME-WAIT, FIN-WAIT-2 without a client | 60 s | 60 s |
| First congestion window | 10 segments | 10 (`TCP_INIT_CWND`) |

RFC 6298 asks for a shortest time of 1 s. 200 ms follows Linux. All values
are settings of the module.

### First sequence number

RFC 6528: a clock that advances every 4 microseconds, plus SipHash over the
two addresses and the two ports with a secret key. The key is drawn once
from the random source of the stack. Linux does the same with a 64 ns clock
(`secure_tcp_seq_and_ts_off`).

The scheme is only as good as the key. See question 4.

## 5. Opening

### Connect

`NetInetSocketConnect` puts a connect into the request slot of the socket record
and marks the socket, as for a datagram socket
([inet-sockets-design.md](inet-sockets-design.md), section 3). For a stream
socket the worker calls TCP, which adds a `CONNECTED` entry with an ephemeral
port, picks the source address and sends the SYN. The request stays in the slot
as `PENDING`. When the handshake ends, TCP calls `Event`, and the layer stores
the status and `READY` in the slot (`NetInetDeliverResult`). The existing path
does the rest: `IOSETCTL`, `NetInetSocketTakeResult` and the deferred reply of the
manager. Until 2026-12-23 the operation engine held the pending connect.

| End of a connect | Status |
| --- | --- |
| Handshake done | `OS_EOK` |
| Reset from the peer | `OS_ECONNREFUSED` |
| No answer after the retries | `OS_ETIMEOUT`, or `OS_EHOSTUNREACHABLE` if the last SYN failed for a neighbor |
| No route | `OS_ENETUNREACH`, at once |
| Socket closed meanwhile | `OS_ECONNABORTED` from the manager. The worker closes the TCP socket with a reset. |

A blocking `connect` waits for the RPC reply, so the client code is
unchanged.

### Listen and accept

`listen` has to run on the worker, because it changes the port table entry
and the record. It gets its own request type, `NET_INET_REQUEST_LISTEN`, and
its reply is deferred like the reply of a bind.

The pipes and the handle of a socket can only be made by the socket manager.
So an incoming connection needs the manager before it can hold data:

1. A SYN reaches a listener. TCP takes a record, adds an `ACCEPTED` entry and
   answers nothing yet. The connections of a listener that are not accepted
   yet are limited by the backlog, at most 16. A SYN beyond that is dropped.
2. The layer reports `NET_INET_EVENT_INCOMING` for the listener. The hook
   posts `IOSETCTL` on its handle.
3. The monitor asks the layer for each waiting connection, makes a socket
   with pipes (`SocketCreateImpl`) and hands it over with
   `NetInetSocketOpenIncoming`.
4. The worker gives the connection its pipes and sends the SYN-ACK.
5. The final acknowledgment makes the connection established. Data may follow
   at once and goes into the pipe. The layer reports
   `NET_INET_EVENT_ACCEPTABLE`. The hook posts `IOSETCTL` for the monitor and
   `IOSETIN` for clients that wait on the listener in an I/O set.
6. The monitor puts the socket on `ConnectionRequests` of the listener. An
   `accept` takes one, exports the handle and replies with the address of the
   peer. An `accept` on an empty queue is deferred on `AcceptRequests`, as
   local.c does.

A connection whose handshake fails gives its socket back to the manager,
which destroys it.

Linux answers a SYN from a small request record and makes the full socket
when the final acknowledgment arrives (`tcp_conn_request`,
`tcp_v4_syn_recv_sock`). Data that arrives before `accept` is queued on that
socket. A SYN is dropped while the accept queue is full. Kernel memory backs
the socket there. Here the step through the manager is needed, and question 3
is where to put it.

## 6. Closing

| Call | What happens |
| --- | --- |
| `shutdown(SHUT_WR)` | The domain gets a `Shutdown` operation and calls `NetInetSocketShutdown`. The worker notes how many bytes the send pipe holds at that time and ends the pipe for writers. The FIN follows the last of those bytes. |
| `shutdown(SHUT_RD)` | The receive pipe is ended for readers. Bytes that arrive later are acknowledged and dropped. |
| Peer sends a FIN | The receive pipe is ended after its last byte. A read returns the bytes that are left, then 0. |
| Reset, or too many retransmissions | Both pipes are ended, the bytes of the send pipe are dropped, and the error is kept for `SO_ERROR`. |
| Last reference closed, with unread bytes | The connection is reset, as Linux does (`__tcp_close`, `data_was_unread`). |
| Last reference closed, nothing unread | The bytes of the send pipe are sent, then the FIN. The pipes stay mapped until the peer acknowledged the FIN or the connection gave up. Then `Released` runs. |

`Released` therefore comes later than for UDP. The layer record gets the
state `CLOSING` for the time between the close and the last acknowledgment.
After `Released` the TCP record lives on alone through TIME-WAIT. It needs no
pipes then.

libos learns why a pipe ended with the `SO_ERROR` request it already has: an
ended receive pipe without an error is the end of the stream, and with one
the read fails with that error. Two codes are new, `OS_ECONNRESET` and
`OS_EPIPE`.

### Ending a pipe

A reader that sleeps on an empty receive pipe must wake when the peer closes
or the connection is reset. The same holds for a writer on a full send pipe.
libds cannot do this today (see the checked sources). Setting a flag and
waking is not enough: a reader that tested the flag just before it was set
goes to sleep just after the wake, and nothing wakes it again, because the
index it waits on did not change.

Proposed: `streambuffer_end(stream)` and the option `STREAMBUFFER_ENDED`. A
reader of an ended pipe takes the bytes that are left and then returns 0
instead of waiting. A writer returns 0 at once. To make the wake safe, a
sleeper waits on the count word of its side instead of the index. The two
words keep their place in the header and get the names `consumer_wait_word`
and `producer_wait_word`. Bit 0 of a word says that a thread of that side may
be asleep. The other bits are a number that changes with every wake, so a
wake that comes between the test and the sleep changes the word, and the
sleep returns at once. A sleeper sets its bit first and looks at the pipe
again after that. A waker changes the pipe first and reads the word after
that. One of the two then always sees the other. The layout of the header
stays as it is. A commit costs one load while nobody sleeps, where it costs
an exchange today.

A bit takes the place of the count of sleepers that the word held before. A
count can run over when sleepers with a deadline give up many times between
two wakes. A wake reaches every sleeper of the word, as it did before.

This changes how every stream pipe sleeps, so it needs the pipe tests and the
three boots on its own. It also gives local sockets a way to wake a reader
when the peer closes. The other choice is in question 2.

## 7. Window updates

While data arrives, every acknowledgment carries the free room of the receive
pipe. The gap is a closed window: the peer stops, the client reads, and no
segment arrives that netd could answer. Without a signal the peer only learns
of the room from its zero window probes, which start after a retransmission
time.

Proposed: after a read from a stream Internet socket, libos posts
`IOSETCREDIT` when that read took the free room of the pipe from below half
its capacity to half or more. The monitor subscribes `IOSETCREDIT` on these
sockets and calls `NetInetSocketReceiveCredit`, which sets a bit in a credit
mask, like the ready mask. The worker then sends a window update.

The client pays one system call per half pipe (32 KiB) while the pipe runs
full, and none while it stays below half. TCP holds the advertised window
back in the same steps: it raises it by at least a full segment or half the
pipe, never by less (RFC 9293 section 3.8.6.2.2).

Linux sends the update from `recvmsg` itself, when the window can at least
double and is at most half of its limit (`__tcp_cleanup_rbuf`).

## 8. The layer and the socket manager

`stack/api/inet/stream.c` holds the stream side of the layer: the function
table for TCP on the pipes, the pending connect, listeners, the credit mask
and the close states. `inet.h` grows by:

| Addition | Use |
| --- | --- |
| `NET_INET_SOCKET_STREAM` | Socket kind for `NetInetSocketOpen`. |
| `NetInetSocketListen` | Requests a listen (`NET_INET_REQUEST_LISTEN`). The result comes through the request slot. |
| `NetInetSocketNextIncoming`, `NetInetSocketOpenIncoming` | Steps 3 and 4 of "Listen and accept". |
| `NetInetSocketShutdown` | Ends one direction. |
| `NetInetSocketReceiveCredit` | The client made room in the receive pipe. |
| `NET_INET_EVENT_INCOMING`, `NET_INET_EVENT_ACCEPTABLE`, `NET_INET_EVENT_ENDED` | New events for the `Notify` hook. `ENDED` posts `IOSETIN`, so a client in an I/O set reads the end of the stream. |

The layer keeps its limit of 64 sockets in the first stages. A listener and
each of its connections take one. The masks have to become wider before TCP
is used for more than tests, and that is a change of its own.

In `sockets/`: `internet.c` accepts `SOCK_STREAM` with protocol 0 or 6, and
gets `Accept`, listen and shutdown. `SocketShutdownImpl` hands the close of
one direction to the domain. The local domain is unchanged.

In libos: the receive path reads an ended pipe to its end and then asks for
the reason, the send path reports an ended pipe, and the credit post of
section 7. `accept`, `listen` and `connect` need no change.

## New mechanisms

| # | Mechanism | Why nothing existing does the job |
| --- | --- | --- |
| M1 | Four libds functions for a stream pipe (section 1) | The stream functions always take or give bytes at the ends. TCP reads at an offset without taking, and writes at an offset without giving. |
| M2 | `streambuffer_end`, `STREAMBUFFER_ENDED`, sleepers wait on the wait word of their side (section 6) | No pipe can be ended with a safe wake today. |
| M3 | The TCP module with its function table per socket (section 2) | New protocol. The table follows `NetUdpHandlers_t`. |
| M4 | `NET_OP_LISTEN` (since 2026-12-23 the request type `NET_INET_REQUEST_LISTEN`) | Listen changes worker state. Bind has its own type for the same reason. |
| M5 | Incoming connections: the events `INCOMING` and `ACCEPTABLE`, `NetInetSocketNextIncoming`, `NetInetSocketOpenIncoming`, the SYN-ACK after the pipes exist (section 5) | Only the manager can make pipes, and only the worker sees the SYN. |
| M6 | Credit: the `IOSETCREDIT` rule in libos for stream Internet sockets, the subscription, the credit mask (section 7) | `IOSETCREDIT` exists for local sockets. Internet sockets stopped posting it in stage 4 of UDP. |
| M7 | Layer record state `CLOSING`, `Released` after the last acknowledgment (section 6) | UDP has nothing to send after a close. |
| M8 | Domain operation `Shutdown`, `NetInetSocketShutdown`, the event `ENDED` | One direction cannot be closed today. |
| M9 | Acknowledgments from `OnPassEnd` (section 3) | `OnPassEnd` was approved for notifications. An acknowledgment is a frame. |
| M10 | A token bucket for resets and challenge acknowledgments | ICMP has its own for its errors. |
| M11 | `OS_ECONNRESET` and `OS_EPIPE` in libos, with their errno rows | No code has that meaning. |

Used as they are, so not listed: the pending state of the operation engine,
the `Stash` mode of the output engine, `NetOutputQueryChoice`, the port table
kinds, the timer queue, the ready mask, the result slot with `IOSETCTL`, the
deferred replies, SipHash of libds. The limits of the output engine and the
timer queue grow, which is a change of numbers in `config.c`. (2026-12-23: the
request slot replaced the operation engine and the result slot. Its state
`PENDING` holds a connect that waits. `NetOutputSend` replaced the requests of
the output engine and their `Stash` mode, and output has no limits any more.)

## Decisions for the owner

1. Buffers. Recommended: the pipes are the buffers (section 1), with M1. The
   other way is what [ip-stack.md](ip-stack.md) wrote first: copy accepted
   bytes into storage of the stack and build frames from there. That costs
   one more copy per sent byte, storage per connection, and a second copy for
   every segment out of order. Linux copies once into the socket queue, which
   is what the pipe is here.
2. Ending a pipe. Recommended: M2. The other way needs no libds change: a
   blocking read or write on a stream Internet socket sleeps for at most
   250 ms at a time and looks at the socket state in between. A reader then
   learns of a closed peer up to 250 ms late, and every blocked thread wakes
   four times a second. Linux wakes the sleepers of the socket and they test
   the state again under the socket lock (from memory).
3. Incoming connections. Recommended: the SYN-ACK waits for the pipes
   (section 5). A connection is then set up a little later, by the time the
   monitor needs to make two pipes, and nothing unusual is seen on the wire.
   A flood of SYNs makes pipes for each one, up to the backlog. Second way:
   answer the SYN at once with a window of zero and open the window when the
   pipes exist. A flood then costs only small records, but a SYN-ACK with a
   zero window is rare and some hosts may treat it badly. Third way, later
   and on top of the first: the manager keeps a few sockets ready per
   listener, so no SYN waits. Linux needs none of this (see section 5).
4. Random numbers. The first sequence numbers and the ephemeral ports can be
   guessed while the key comes from the clock. A host on the path can already
   see them. A host off the path could then reset a connection or put bytes
   into it. Recommended: build TCP on the placeholder, keep the warning in
   `random.h`, and make the kernel entropy source its own task before netd
   faces a network that is not trusted. TCP does not change when the source
   does. Linux fills its key from the kernel random pool
   (`net_get_random_once`).
5. Acknowledgments once per pass (M9), or after every second full segment as
   RFC 5681 has it. Recommended: once per pass. It costs fewer frames under
   load, and the 40 ms limit still holds.
6. The values in the timer table of section 4, which follow Linux.

## Tests

Host, each with `--mutation-check`:

- `testing/streambuffer_rollover_test.c` gets the four functions and the end
  of a pipe, across the wrap and the rollover of the counters. A thread test
  covers the wake between test and sleep.
- `testing/net/tcp_test.c` runs the module on plain arrays with a fake clock
  and a fake adapter: both ways of opening and closing, simultaneous close,
  every reset rule, lost and repeated segments, segments out of order in
  every order of 3, the retransmission time and its backoff, zero window and
  probe, Nagle, delayed acknowledgment, slow start, fast retransmit, sequence
  numbers across the wrap, the backlog, records used up.
- `testing/net/inet_test.c` gets stream sockets on real pipes: bytes across
  the pipe wrap, room given back on acknowledgment, a retransmission after
  the client changed nothing, credit, the end of a pipe, the close states,
  incoming connections with and without pipes in time, broken pipes.
- `testing/socket_manager_test.py` and `testing/net/inet_domain_test.c` get
  listen, accept (deferred and not), shutdown, the destroyed socket of a
  failed handshake and an unchanged local domain.
- `core_test.py --tsan` gets socket threads that connect, send, receive and
  close against a worker thread.

Target:

- `testing/net/tcp_guest.c`, a service `tcptest` in images with
  `VALI_NET_TESTS`: an echo server on port 7, and a client that connects to
  the runner, sends and checks what comes back.
- `testing/net/tcp_boot.py` plays the peer in frames, like `udp_boot.py`. It
  can drop, repeat and reorder segments on purpose: handshake both ways,
  data larger than both pipes, a dropped segment and the time of its
  retransmission, a gap that closes, a closed window and its update, FIN
  from each side, reset, a refused connect, a full backlog.
- A second run with QEMU user networking and a forwarded port. The peer is
  then the TCP of libslirp with a Linux socket behind it, and the test sends
  several MiB each way and compares hashes. The guest gets its address from
  the DHCP server of QEMU.
- AMD64 and generic AArch64 for both runs. RPi4b gets the normal boot check.

## Stages

| Stage | Contents | Done when |
| --- | --- | --- |
| T1 | libds: M1 and M2, with tests. | Pipe tests pass with mutations. Three boots, since every pipe user is touched. |
| T2 | The module without data: records, port table, first sequence numbers, both handshakes, resets, close, timers. Added to the stack. | `tcp_test.c` for these parts. `ping_boot.py` also sends a SYN to a closed port and gets a reset. |
| T3 | Data in the module: windows, retransmission, delayed acknowledgment, Nagle, zero window probe, Reno and NewReno, segments out of order. | The rest of `tcp_test.c`. |
| T4 | The layer: stream sockets on the pipes, pending connect, listen, incoming connections, credit, close states. | `inet_test.c`, TSAN. |
| T5 | `sockets/` and libos: `SOCK_STREAM`, listen, accept, shutdown, the end of a stream, the two codes, the credit post. | Manager and domain tests. Three boots. |
| T6 | `tcp_guest.c`, `tcp_boot.py`, the libslirp run. BUILDING.md gets the commands. | Both runs pass on AMD64 and generic AArch64. |
| T7 | One step each: window scaling with larger pipes, timestamps, SACK, `TCP_NODELAY`, `SO_KEEPALIVE`, non-blocking connect with a writable event, more than 64 sockets. | Each with its own tests. |

Per stage: no mechanism beyond the list above without a new yes, the host
suites with mutation checks, and the three QEMU boots when the stage changes
what runs in an image.

## Settled while building T2

These points were left open above and were decided when the headers of the
module were written. The Linux lines were read in its sources on 2026-12-21
(`tcp_minisocks.c`, `tcp_timer.c`, `inet_timewait_sock.c`).

- (Replaced on 2026-12-23 by `NetOutputSend`, see section 4.)
  Every segment uses the `Stash` mode of the output engine, also one without
  data. Section 4 says such a segment is an ordinary request with an empty
  payload. The engine wants a sealed packet for an ordinary request, which
  costs a packet descriptor for every acknowledgment. With `Stash` the header
  is written from the record, and a packet is only taken when the engine has
  to park the segment.
- One pool of 96 records. When a record is needed and none is free, the
  record in TIME-WAIT that ends first is freed and its slot is used. Records
  in FIN-WAIT-2 or still closing are never taken. Linux has a limit on the
  number of TIME-WAIT sockets instead. Over it, a closing socket skips
  TIME-WAIT (`inet_twsk_alloc` returns NULL, `tcp_time_wait` then calls
  `tcp_done`). No old one is removed there.
- The backlog of a listener counts its connections from the SYN until the
  handshake ends. The layer limits the connections that are established and
  not accepted yet, by refusing new ones at step 3 of section 5.
- An incoming connection that the layer neither opens nor refuses is dropped
  10 s after its SYN.
- A SYN for a connection the layer opened and whose handshake is not done: a
  SYN with the first sequence number again gets the SYN-ACK again, as in
  Linux (`tcp_check_req`, `tcp_rtx_synack`, rate limited there). Any other
  SYN gets a challenge acknowledgment and the connection stays. RFC 9293
  returns such a connection to LISTEN, and Linux sends a reset and drops the
  request when the SYN is inside the window. Keeping it costs a restarted
  peer one more round: its reset for the challenge ends the connection.
- A reset at the next expected byte ends a record in TIME-WAIT, as RFC 9293
  says and as Linux does with `tcp_rfc1337` at 0, its default.
- A SYN for a record in TIME-WAIT gets a challenge acknowledgment. Linux
  starts a new connection when the sequence number of the SYN is above the
  last one it received (`TCP_TW_SYN`). That comes with T7.
- A connection without a socket that stays in FIN-WAIT-2 for 60 s is freed
  without a segment. A later segment of the peer then gets a reset. Linux
  sends the reset when its timer fires, or keeps a TIME-WAIT socket for the
  rest of the time (`tcp_keepalive_timer`).
- The codes `OS_ECONNRESET` and `OS_EPIPE` (M11) are added with T2, since the
  module reports a reset of the peer with the first one.
- A record keeps its one timer queue entry for as long as it exists. The
  entry waits far ahead while no deadline is set. A full timer queue then
  refuses a new socket or a SYN, and a connection that runs can never fail to
  set a deadline. The timer queue of the stack must have room for 96 such
  entries on top of its other users. Linux keeps its timers inside the socket,
  so they cannot run out there either (from memory).
- The window of a segment is the last value the module read from
  `ReceiveSpace`. It reads it at connect, when the layer opens an incoming
  connection, and before each acknowledgment at the end of a pass or from a
  timer. The output engine never calls a function of the socket.
- The MSS in a SYN is the effective MTU of the path less 40 bytes, also on a
  path below 576 bytes. netd does not put fragments together, so it must not
  ask for segments that the path would split. Linux announces from the MTU as
  well, with a lowest value of 256 (from memory).
- A socket that is bound but neither listens nor connects is CLOSED. A
  segment for its port is answered like one for no connection (RFC 9293
  section 3.10.7.1).

## Settled while building T3

The owner approved the first two points on 2026-12-21. They are mechanisms
that the list above did not have. The others were decided when the headers
for data were written.

- All sending happens at the end of a pass. A call of the layer, an
  acknowledgment, a timer and a finished frame only mark the connection, and
  `NetTcpOutput` runs once for each marked connection from `OnPassEnd`. So
  the send buffer is read once per pass, and no function of the socket and no
  event runs inside a call of the layer. This extends M9. Linux sends from
  `tcp_sendmsg` and from its acknowledgment processing (from memory).
- A connection that finds no segment record or no room in the output engine
  is marked, and the module counts such connections. When a segment finishes
  and the count is not zero, the module looks through its records and marks
  them to send. Linux limits each socket instead and resumes it when its
  frames are freed (`tcp_wfree`, read in the 6.8 source). (2026-12-23: there are
  no segment records any more, so only a missing place in the bridge blocks a
  connection. The search starts behind the connection that was served last.)
- Up to 8 ranges out of order are held in the free room of the receive pipe.
  When the list is full, a range past all of them is not kept, and a range in
  between replaces the farthest one. A FIN out of order is kept.
- The smallest send MSS is 48. A peer that announces less gets 48, as in
  Linux (`TCP_MIN_SND_MSS`).
- A FIN needs one sequence number of window, like a byte. With a window of
  zero it waits for the probe.
- Text that arrives after the layer closed the socket gets a reset (RFC 1122
  section 4.2.2.13), as in Linux.
- Nagle and the restart after idle follow RFC 9293 and RFC 5681. Linux has
  its own variants of both (the Minshall rule, and halving the window for
  each idle retransmission time).
- A zero window probe carries one byte of data, as RFC 9293 section 3.8.6.1
  describes. Linux sends an empty segment one below `SND.UNA`.
- The persist timer runs only while the window of the peer is zero, or while
  nothing is in flight and silly window avoidance holds the bytes back. A
  connection that waits for room in the bridge, or for the end of its
  segments, does not start it. A segment that leaves into an
  open window turns a persist deadline into one for segments. A deadline for
  segments that fires against a window of zero becomes a persist deadline,
  and counts no loss.
- A probe into a window that is open but too small for silly window
  avoidance sends what the windows take, at most one segment (RFC 9293
  section 3.8.6.2.1).
- A connection against a closed window ends when a probe is due and the peer
  was silent for longer than the longest retransmission time. Probes are at
  most that far apart, so the connection ends after 120 s to 240 s of
  silence. Every acceptable acknowledgment counts as a sign of life. Linux
  counts probes, and for segments in flight against a window of zero it
  looks at how long the peer was silent (`tcp_probe_timer`,
  `tcp_rtx_probe0_timed_out`, read in the 6.8.12 source).
- When an acknowledgment opens a window of zero, everything in flight is
  sent again at once from `SND.UNA`, inside both windows. A peer without room
  dropped the byte of the probe and the segments that the window closed on.
  This is no loss, so the congestion window and the threshold stay and no
  retry is counted. Without it the byte of the probe would wait for the
  retransmission deadline, which also cuts the congestion window to one
  segment. Linux has nothing of a probe in flight, since its probe carries
  no new byte, and leaves segments in flight to its retransmission timer
  (from memory).
- An acknowledgment that repeats a window of zero is never a duplicate. It
  answers a probe and tells of no loss.
- "recover" of RFC 6582 starts one below the first sequence number. The RFC
  names the first sequence number itself, and with that value three
  duplicates for the first data segment start no fast retransmit. No earlier
  recovery exists at that point, so the lower start loses nothing.
- The restart after idle compares with the time of the last data segment
  that was sent, and sets the congestion window back to the first window
  when it is larger (RFC 5681 section 4.1).
- A sequence number that was sent twice gives no round trip sample. This
  holds for a fast retransmit and a probe as for a timeout.

## Settled while building T4

The owner approved the first five points on 2026-12-22. The list under "New
mechanisms" named the calls but not the way they reach the worker. The others
were decided while the layer was built. The Linux lines were read in the 6.8.12
source unless marked.

- `NetInetSocketShutdown` sets direction bits in the socket record and then marks
  the socket in the ready mask. The caller gets its answer at once. Linux
  answers at once too, under the socket lock (`inet_shutdown`).
- An incoming connection crosses to the monitor in a socket record, with the
  states `INCOMING` and `OFFERED`. The monitor finds it by a scan of the
  records. A connection without a free record is refused before the manager
  makes pipes for it. Linux keeps finished connections in a list of the
  listener, under a spinlock (`reqsk_queue_remove`).
- `NetInetSocketRefuseIncoming` gives a connection back that gets no pipes. The
  manager uses it when too many connections wait for `accept`. The peer hears
  nothing and tries again, as in Linux with a full accept queue
  (`sk_acceptq_is_full` in `tcp_conn_request`).
- The end of an incoming handshake is the result of the new socket, with
  request ID 0. `ACCEPTABLE` names the new socket and not its listener, so the
  manager posts `IOSETIN` on the listener itself (section 5 had the hook do it).
- A limit for closed sockets that cannot finish is a step of its own between T5
  and T6 (see "Open points").
- The TCP socket is closed in a work item and not in the Released hook of the
  engine, because the hook has no time to give to TCP. (2026-12-23: the engine
  and its hook are gone. The close still runs in a work item, when the worker
  serves a record in `CLOSING`.)
- The layer has a `Quiesce` function. TCP reports nothing after its own, so a
  closing socket would otherwise keep the stack from being destroyed. TCP must
  be added to the stack before the layer.
- A failed handshake ends the socket. A second connect gives `OS_EINVALPARAMS`.
  Linux allows one (`__inet_stream_connect`). A connect that TCP refuses at
  once, for example without a route, leaves the socket as it was.
- The status of a failed connect is only its result and not kept for
  `SO_ERROR`, as in Linux (`sock_error`).
- After an error `getpeername` and shutdown give `OS_ENOTCONNECTED`, as in Linux
  (`inet_getname`, `inet_shutdown`). After an orderly end of both sides the peer
  stays, since TCP reports no event there. Linux drops it there as well.
- A shutdown of a listener or of a connect that has not ended gives
  `OS_ENOTCONNECTED`. Linux ends the listener for `SHUT_RD` and cancels the
  connect. A shutdown while an incoming handshake runs is taken, and the FIN
  follows the handshake.
- Bytes that arrive after a receive shutdown are copied into free room of the
  pipe and never made readable, so TCP needs no second path for them.
- "The worker notes how many bytes the send pipe holds" in section 6 is not what
  happens. TCP reads the pipe until the FIN leaves. A client thread that is
  inside a write while another one shuts down can still add bytes after that.
  They are lost although its `send` returned them. Linux takes the socket lock
  for both.
- Broken pipes give `OS_EPROTOCOL`. A connection that TCP lost before its pipes
  came gives `OS_ENOENT` as the result of the new socket.

## Open points

For T5:

- `NET_INET_EVENT_ENDED` can come twice for a socket, for example when the peer
  closed and the client then shut its receive side down.
- A receive pipe that is full at a receive shutdown keeps the window at zero
  until the client reads or closes.
- The manager must open or refuse every connection it took from a listener, also
  after it closed the listener. It also closes the sockets that wait for
  `accept` when their listener closes.
- A failed handshake of an incoming connection is not stored for `SO_ERROR`. The
  manager learns of it from the result.
- A blocking `send` can hang in libos. `__SendStream` posts `IOSETOUT` only after
  all bytes are written, and without `MSG_DONTWAIT` it waits until all of them
  fit. A send larger than the pipe never writes a byte. This was found by
  reading.
- Closed on 2026-12-23: a stack shutdown between the open of an engine endpoint
  and the store of `OPEN` could leave a socket record behind. The layer now has a
  state of its own, and `NetInetSocketOpen` looks at it after it took the record
  and again after it stored `OPEN` ([threading.md](threading.md#internet-sockets)).

Between T5 and T6:

- A closed socket keeps its record and both pipes until the peer acknowledged
  everything. A silent peer holds them for about 15 minutes, and one that
  answers every probe with a window of zero holds them for ever. TCP gets a
  limit for both. Linux uses 8 retries for such sockets (`tcp_orphan_retries`)
  and ends one whose probes back off to 120 s (`tcp_probe_timer`).

Later:

- A writable event for I/O sets. `IOSETOUT` on a socket handle means "the
  send pipe has data" for the monitor today. T7 needs a short note of its own
  on which event tells a client that the send pipe has room again.
- Received ICMP errors. Until ICMP hands them to a transport, a connect to a
  closed host behind a router ends only when its retries are used up.
- One limit for all resets and challenge acknowledgments (M10). A peer that
  sends many segments to closed ports uses the limit up, and challenge
  acknowledgments of real connections are then held back for a moment. A
  shared limit of this kind let a host that is not on the path find and reset
  connections in Linux (CVE-2016-5696). Linux now limits per connection and
  varies the shared limit (from memory). T7 should give a connection its own
  small limit, or vary the shared one.
- Closed on 2026-12-23: a segment sent at the end of a pass could wait up to
  100 ms when the adapter binding was replaced while its frame was committed. The
  output engine marked the request to choose again, and the worker slept without
  a deadline for it. Output keeps no request now. The segment counts as lost, and
  the retransmission deadline sends it again.
- `ip-stack.md` still describes copied retransmission storage. It gets
  updated with whatever question 1 decides.

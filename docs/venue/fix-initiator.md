# Connecting to another venue over FIX

The venue module answers FIX sessions. This page is the other half: opening
one. `lrvx::fix::FixInitiator` is the client end of a FIX 4.4 order-entry
session, written against the acceptor described in
[Perimeter](perimeter.md) so that the two ends agree about recovery and not
only about the happy path.

There are two callers. A strategy connects to a counterparty and sends orders.
A venue connects to another venue and becomes its client. They get the same
session.

## Where it lives, and why not next to the codec

The initiator is in the core, at `include/lrvx/connector/fix/`. The venue's
`FixCodec` stays in the venue module.

The deciding factor was what the arrangement costs a strategy author who will
never run a matching engine. `LRVX_BUILD_VENUE=ON` pulls in the matching
engine, clearing, venue risk and simdjson, forces `LRVX_ENABLE_BACKTEST=ON`,
and is off entirely on MSVC and clang-cl because the module needs native
128-bit integers. Putting the initiator there would charge that whole bill for
a FIX client, and would leave Windows with no FIX client at all.

What the two ends share is smaller than a module: field parsing, the
`BodyLength`/`CheckSum` framing, the header field order, the SendingTime
format, and the decimal printing. Those moved to
`lrvx/connector/fix/fix_wire.h` and `lrvx/util/decimal_wire.h`, where both
sides read them. `FixCodec` calls into them now instead of keeping its own
copies, so a change to the checksum or the header order lands on both ends at
once.

| Header | What it holds |
|---|---|
| `lrvx/connector/fix/fix_wire.h` | framing, field parsing, checksum, header, SendingTime |
| `lrvx/connector/fix/fix_client_codec.h` | `35=D`/`F`/`G` out, `35=8`/`9`/`3`/`j` in |
| `lrvx/connector/fix/fix_initiator.h` | the session: Logon, liveness, sequencing, recovery |
| `lrvx/connector/fix/fix_tcp_client.h` | the framed TCP client and a session driver |
| `lrvx/connector/fix/fix_executor.h` | `IRoutableExecutor` over a session |

## A session

```cpp
#include "lrvx/connector/fix/fix_initiator.h"
#include "lrvx/connector/fix/fix_tcp_client.h"

lrvx::fix::FixInitiatorConfig cfg;
cfg.senderCompId = "CLIENT";
cfg.targetCompId = "VENUE";
cfg.heartBtIntSec = 30;

lrvx::fix::FixInitiator initiator{cfg};
initiator.setReportHandler([](const lrvx::fix::InboundReport& r) {
  if (const auto* e = std::get_if<lrvx::fix::ExecutionReport>(&r)) {
    // e->execType, e->lastQty, e->lastPx, e->leavesQty
  }
});

lrvx::fix::FixTcpClient tcp;
lrvx::fix::FixTcpSession session{initiator, tcp};
session.connect("10.0.0.7", 9876, nowNs());

while (session.poll(nowNs())) {
  // poll() reads what has arrived and runs the session timers
}
```

`poll()` returns false when the session ends, for any of the three reasons a
FIX session ends: a Logout was exchanged, liveness was lost, or the transport
went away. `loggedOn()` goes false at the same moment, however the session
ended -- a caller that judges reachability by the flag rather than by `poll()`'s
return value sees the same answer either way, instead of one that stays true
through a transport loss it never got a Logout for.

Sending is typed:

```cpp
lrvx::fix::NewOrderRequest o;
o.clOrdId = 1001;
o.symbol = 3;
o.side = lrvx::Side::BUY;
o.type = lrvx::OrderType::LIMIT;
o.price = lrvx::Price::fromRaw(priceRaw);
o.quantity = lrvx::Quantity::fromRaw(qtyRaw);
initiator.submit(o, nowNs());
```

`Price` and `Quantity` are fixed-point on the way in and on the way out. A
price of `100.25` is printed as `100.25`, not as `100.250000` and not as
`100.24999999`; the printing runs through `lrvx::decwire`, the same code the
venue uses on its side.

`FixRoutableExecutor::replace()` sends a cancel/replace (`35=G`). The quantity
it takes goes out as `OrderQty` (38), which in FIX is the size of the whole
order: count what has already been executed in it. To leave 50 working on an
order that has filled 30, pass 80.

## Instruments with their own scale

FIX carries decimals, `Price` and `Quantity` carry raws. For an instrument whose
`SymbolInfo` has its own `priceScale` or `qtyScale`, the session has to know the
two:

```cpp
cfg.scales[memeCoin] = {.price = 1'000'000'000'000, .qty = 10'000};
```

Its orders are then printed from raws at that scale and its reports are read
into them. An instrument that is not in `scales` is at 1e8. A scale that is not
a power of ten throws `std::invalid_argument` in the constructor.

The entry is needed also when the strategy counts the instrument at 1e8 and the
venue does not: the decimals of a venue with a finer scale do not fit 1e8. Such
a number is not rounded. Its field in the `ExecutionReport` is zero and its tag
is in `unread`, and so is the tag of every number in a report without
`Symbol` (55), or with one that is not an instrument number, once `scales` has
an entry: the client cannot say whose number it is.
Check that list before a fill is booked:

```cpp
if (!e->unread.empty()) {
  // 31 in it: lastPx is not a price of zero, it could not be read
}
```

## Logon and the sequence space

The outgoing Logon (`35=A`) carries `HeartBtInt` (108) and, by default,
`ResetSeqNumFlag` (141=Y), which restarts both directions at 1 and clears the
retained resend log. Set `cancelOnDisconnect` and the Logon also carries the
custom tag 20003 the venue reads to negotiate cancel-on-disconnect per session.

The `HeartBtInt` in the reply governs, not the one the Logon proposed. The
acceptor is the end that will act on the interval. A reply of 0 means a session
without heartbeats: nothing is sent on a timer, and silence does not end it.

Turn 141 off, and the Logon continues the sequence space the counterparty
already believes in. That is what a reconnect wants, and what the sidecar below
makes possible across a restart.

## Sending

`submit()`, `cancel()` and `replace()` return false when the message was not
sent, and then it never will be: a write that failed is not kept for a replay.
Its `34` stays used, and a counterparty that asks for that number gets a
GapFill. So a false from `submit()` means there is no such order, also after a
reconnect that continues the sequence space, and it is safe to send it again.

There are three ways to get a false:

- the session is not logged on;
- the write failed;
- the order type has no `OrdType (40)` value in FIX 4.4. Market, limit, iceberg,
  stop and stop-limit orders have one. Take-profit and trailing orders do not,
  and a stop is not a substitute: a take-profit to sell at 110 sent as a stop
  sells at once when the market is at 100.

`logout()` ends the sending side at once. Keep polling until the session is
over: reports the counterparty sent before it read the Logout still reach the
handler. The answer is waited for no longer than `logonTimeoutNs`.

A transport of your own calls `disconnected()` when its connection closes, the
way `FixTcpSession` does. Its write callback returns false only when it is sure
that the counterparty will not get the message. When in doubt it returns true. A
message that did not arrive after all is asked for and sent again as long as the
sequence numbers continue. An order reported as not sent that did arrive becomes
two once you send it again.

## Liveness

A Heartbeat goes out after `HeartBtInt` of outbound silence. No inbound traffic
for 1.2 intervals sends a TestRequest (`35=1`); silence for another 1.2
intervals ends the session. An inbound TestRequest comes back as a Heartbeat
echoing `112`, which is what identifies the probe being answered.

These are the acceptor's numbers, read from the other side. A client that
waited longer than the acceptor does would be disconnected while it was still
deciding whether to worry.

## Recovery

### Their ResendRequest (`35=2`)

Application messages replay from the retained log, re-encoded with
`PossDupFlag (43=Y)` and `OrigSendingTime (122)` and their original `34`.
Sequence numbers the log does not hold -- admin traffic, which is sequenced and
not logged, and history trimmed past `resendLogCapacity` -- collapse into
`SequenceReset-GapFill (35=4, 123=Y)`.

Re-encoding rather than replaying bytes is forced: 43 and 122 change
`BodyLength` and `CheckSum`, so a byte replay was never available here.

The request is served even when it arrives above a hole of ours. When each side
has lost a message, each asks the other first, and a request dropped for being
out of sequence would leave both waiting.

### Our own gap

There is no reorder buffer. A message whose `34` sits above what is expected
triggers a `ResendRequest` and is dropped, along with everything else above the
hole, until the counterparty's PossDup replay closes it. The request repeats at
most once per `HeartBtInt` while the hole stays open, and a TestRequest is
still answered so liveness survives it.

The acceptor does the same thing for the same reason. An execution report
applied out of order tells a strategy about a fill that has not happened yet,
and the counterparty has to resend regardless, so a buffer would buy nothing
and cost a wrong answer. A PossDup whose `34` was already consumed is dropped
silently.

### Sequence violations

A `34` below what is expected, with no PossDupFlag, is a corrupted session:
Logout with the reason in `58`, then disconnect. A message with no `34` at all
is not a FIX 4.4 message and gets the same treatment. A message whose checksum
is present and wrong is dropped without an answer, since its `34` cannot be
trusted either.

## Message types a client session does not speak

An in-sequence message outside the set a client handles (admin `0/1/2/3/4/5/A/j`,
application `8/9`) is answered, never swallowed. Which answer depends on what
is wrong:

- `35=j` (BusinessMessageReject) for a real FIX 4.4 application type that this
  client does not implement. The session is healthy; the message is declined.
- `35=3` (session Reject) for anything else, carrying `45=RefSeqNum`,
  `372=RefMsgType`, `373=11` and a `58` text.

The line is drawn by the same list the acceptor uses, in `fix_wire.h`. Sending
`35=3` for a message the counterparty is entitled to send reads as a fault on
this side rather than as a declined capability.

## Restart

`FixInitiatorSidecar` persists the two counters that have to survive: the next
outbound `34` and the next inbound `34` expected. It writes through a temporary
file, an `fsync` and an atomic rename, with a trailing CRC32. A torn or
corrupt file loads as absent, which costs a `141=Y` on the next Logon and never
a wrong sequence space.

```cpp
lrvx::fix::FixSeqState saved;
if (lrvx::fix::FixInitiatorSidecar::load(path, saved)) {
  initiator.restore(saved);   // also turns 141=Y off: continue, do not restart
}
// ... later, at a checkpoint boundary
lrvx::fix::FixInitiatorSidecar::write(path, initiator.seqState());
```

The resend log is deliberately not persisted. A ResendRequest reaching into the
pre-restart range is answered with GapFill, the same honest signal the venue
gives for history it no longer holds.

A lrvx venue that has crashed no longer has its half of the numbers. It answers
a Logon that continues them with a `Logout` whose `58` names `141=Y`; the next
Logon has to set it ([what the venue keeps](perimeter.md#fix-sessions-across-a-restart)).

## Reading a lrvx venue's reports

The decoder reads the fields a lrvx venue actually writes, including the ones
FIX 4.4 has no spelling for. A last-look venue reports a fill held pending the
maker's decision as `ExecType=U` with custom tags 20001 (`heldId`) and 20002
(`makerId`), and reports a held fill that will not stand as `ExecType=H`. Those
arrive as `ExecType::FillHeld` and `ExecType::TradeCancel` with the ids intact.

A client that dropped them would read a hold as a plain working order and would
never learn how it resolved. See [Matching](matching.md) for what the venue
means by the two.

`ExecutionReport` carries both names of the report: `clOrdId` (11) and
`origClOrdId` (41). When 41 is there, it is the order, and 11 is the request the
report answers: a replace, or a cancel sent under a `clOrdId` of its own. When
41 is zero, 11 is the order.

An identifier that is not a number in full, such as `78-DESK`, reads as zero:
this client names its orders by number, so the order is not its own. `hasName`
tells such a report from one that carries neither 11 nor 41.

`OrderCancelReject (35=9)` decodes as its own type rather than as an execution
report, because that is what it is: an execution report describes the state of
an order, and a refused cancel changed no order state.

## Routing between counterparties

`FixRoutableExecutor` implements `IRoutableExecutor`, so `OrderRouter`
registers several FIX counterparties and switches between them on its own
routing strategy:

```cpp
lrvx::fix::FixRoutableExecutor primary{initiatorA};
lrvx::fix::FixRoutableExecutor backup{initiatorB};

lrvx::OrderRouter<4> router;
router.registerExecutor(0, &primary);
router.registerExecutor(1, &backup);
router.setFailoverPolicy(lrvx::FailoverPolicy::FailoverToBest);
```

The router's `cancel()` carries only an `OrderId`, while FIX wants the symbol
and side of the order being cancelled, so the executor remembers the few bytes
of each working order and drops the entry on the terminal report. Feed inbound
reports to `onReport()` for that to stay accurate.

### Which order a report is about

Every cancel and replace goes out under a `ClOrdID` (11) of its own, as FIX 4.4
requires, and an order that was replaced goes by the one of the replace. So 11
on a report is not always the number the order was submitted under. Take the
order from `onReport()`, which answers with its `OrderId`:

```cpp
initiator.setReportHandler([&](const lrvx::fix::InboundReport& r) {
  const std::optional<lrvx::OrderId> id = primary.onReport(r);
  if (!id) {
    return;  // not an order of this executor
  }
  // ... `id` is what submit() was given, after any number of replaces
});
```

It answers for execution reports, for `35=9`, and for a `35=j` that names the
message it declines. A `35=j` for the order itself ends it. The names of the
last orders that ended are kept as well, so a cancel that came too late still
finds its order.

The names are UTC nanoseconds, 19 digits, and always grow within a session, so
a restart does not repeat them. `35=D` goes out under the `OrderId` it was given.
Most venues take a number once, so keep those unique across restarts as well: a
counter that starts from 1 again repeats the orders of the run before.

An order replaced through the initiator, under a `clOrdId` you chose, stays the
same order to the executor too. `FixInitiator::newClOrdId()` gives a name that no
request of the session has. If your `OrderId`s are UTC nanoseconds as well, take
them from it too: two readings of the clock can be the same number.

### Requests behind a replace on its way

A request sent before a replace is answered names the order by that replace, and
a cancel carries its quantity. This is how FIX 4.4 chains requests: by the time
the venue reads the second, it has taken the first.

If it refused the first, it does not know that name and refuses the second as
well: `35=9` with `102=1` (unknown order). The order then works on as it was
before both.

A cancel refused that way goes out again by itself, from the call of `onReport()`
that gets the second of the two refusals, or from the send that is under way at
that moment. One refused replace makes it go out once more, never twice. Both
refusals reach your handler as usual, and the answer to the new cancel comes
after them. So call `onReport()` with no lock held that your `setSend()` function
or `setSeqObserver()` observer takes.

Nothing is sent again when

- the venue took the replace, or has not answered it,
- a later cancel of the order is on its way,
- you replaced the order after the cancel was refused,
- the order has ended,
- the session is down, or the write fails. The executor does not report this:
  ask `loggedOn()`, or look at what your `setSend()` function answered, and send
  the cancel yourself.

A cancel refused for anything else is for you to act on, and so is a refused
replace: it is never sent again.

The answer to a replace can also get lost. When a request that names the order by
such a replace is refused, for any reason but `102=3` (an earlier request is
pending), the next one goes by the name before it. When that is refused as well,
the next one goes by the replace again. The executor does not repeat a cancel
here, as it does not know what the venue did with the replace. Send it again after
each refusal, and it reaches the order under whichever name the venue has for it.

A refused replace (`35=9`) leaves the order with the quantity it had, and a
cancel after it carries that quantity.

### When nothing was sent

`submit()`, `cancel()` and `replace()` return what the initiator returned. With
the primary session down, `route()` above sends the order through the backup, and
answers `RoutingError::NotSent` when no session could take it. See
[OrderRouter](../reference/api/cex/order_router.md).

## Transport and TLS

`FixTcpClient` speaks the framed TCP wire the venue's `TcpGateway` serves: one
FIX message per length-prefixed frame. Reads go through
`lrvx::net::FrameReader`, so a receive timeout in the middle of a frame is
resumable and the session timers run without the reader losing its place.

`FixTlsChannel` is the same thing encrypted: the same `connect`/`send`/`read`/
`close`, the same framing, the same resumable read. The initiator hands
finished messages to a `SendFn` and is fed complete messages through
`onFrame()`, so the channel drops in where `FixTcpClient` sits and the session
layer does not know which one it is on.

### Why it is behind a flag

`-DLRVX_FIX_TLS=ON` finds OpenSSL and builds the channel; the flag is off by
default and the core links no OpenSSL without it. Nobody who does not ask for
TLS acquires the dependency, which is why the initiator is in the core in the
first place: a FIX client should not pay for a matching engine, and it should
not pay for a TLS stack it never opens either.

The alternative placement considered for THIS channel was `connectors/`, which
already links OpenSSL. It also requires ZLIB and CURL and fetches ixwebsocket
and simdjson -- three system libraries and two fetched projects to get an
encrypted FIX session. One optional dependency behind one flag is the cheaper
of the two, and that is the whole reason for the placement.

(The venue module does not come into this. `lrvx-venue` links neither
`connectors` nor OpenSSL: its TLS gateway finds OpenSSL on its own and links
it to that gateway's test alone.)

### Verification is on

The venue's own `tls::clientCtx()` sets `SSL_VERIFY_NONE`, which is correct
where it is used: a test talking to a self-signed certificate it just
generated. It would not be correct here. A counterparty's certificate is the
only thing between a FIX session and whoever happens to answer that port, so
the channel:

- verifies the chain against the system trust store, or a `caFile`/`caPath`
  the caller names;
- checks the hostname (`SSL_set1_host`) -- without it any certificate the
  trust store accepts would pass, not just this counterparty's;
- requires TLS 1.2 or better;
- **refuses to connect if the trust store could not be loaded.** A verify that
  cannot load its roots verifies nothing, and failing is the honest outcome.

`Options::verifyPeer = false` turns it off. It is a named, explicit act, which
is what a test harness against a self-signed venue needs and what production
should never contain.

A failed handshake leaves nothing readable: the `SSL*` and the socket are
dropped together, so no later read can pick bytes off a half-established
channel. A frame length the channel will not honour closes the session rather
than resynchronising -- past that point the stream is no longer one this side
can follow.

## What the numbers look like

Measured over loopback against a live venue acceptor, from the `submit()` call
to the bytes reaching the socket:

| | p50 | p99 |
|---|---|---|
| `submit()` to bytes handed to the socket | 7.6 us | 19.0 us |
| `submit()` to encoded and sequenced, no write | 1.25 us | 1.5 us |

The write dominates. The 1.25 us the initiator owns is string building: the
codec composes `tag=value` through `std::string`, the way `FixCodec` does on
the venue side. That is where to look first if the number matters to you.

## Testing

`venue/tests/test_venue_fix_initiator.cpp` runs the initiator against the
venue's own `FixSessionHost` in one process: logon, an order, the report
decoded back into typed fields, a dropped outbound message recovered through
the counterparty's ResendRequest, a dropped inbound message recovered through
ours, and a reconnect that continues the sequence space across a sidecar
restore. Both ends are real, which is the whole point of that file: a client
and a server that each pass their own tests can still disagree about recovery,
and the disagreement shows up as orders applied in the wrong order rather than
as a failure.

`tests/test_fix_initiator.cpp` pins the session rules against a scripted
counterparty in memory, and `tests/test_fix_client_parser_fuzz.cpp` drives
hostile input through the decoder and the session layer under AddressSanitizer
and UndefinedBehaviorSanitizer. An initiator dials out, so the bytes it parses
come from a machine it does not run.

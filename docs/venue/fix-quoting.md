# Quoting over FIX: MassQuote / QuoteCancel / QuoteStatusReport

`FixCodec` (`venue/include/lrvx-venue/fix_codec.h`) and `FixConnection`
(`venue/include/lrvx-venue/fix_session.h`) decode a maker's whole ladder on
one symbol from a single FIX message, the same `QuoteLadder` command a
non-FIX caller builds directly (`venue/include/lrvx-venue/messages.h`,
`venue/include/lrvx-venue/engine/quote_mmp.inl`). Before MassQuote/QuoteCancel support was added, the FIX
perimeter accepted `D`/`F`/`G` (order entry) only -- a market maker speaking
FIX could not quote at all.

## What the inbound codec accepts and refuses

`FixCodec::decode` is the same function for `D`/`F`/`G` and for
`i`/`Z`, so the strictness below is the same on all of them. Every refusal
fills in the reason of
`decode(const SymbolScales&, const std::string&, std::string*)`, formatted as
`<FixFieldName>(<tag>): <what was wrong>` -- `ClOrdID(11)`, `Account(1)`,
`Symbol(55)`. `FixConnection` puts that string in the `Text` (58) of the
`QuoteStatusReport` it answers a refused MassQuote/QuoteCancel with, which is
the only place the sender ever sees it. The reason is optional. The first
argument says how many digits each instrument carries
([Per-symbol scale](clearing.md#per-symbol-scale)).

### The id fields

FIX types `ClOrdID` (11), `OrigClOrdID` (41), `Account` (1) and `Symbol` (55)
as String; this venue carries them as integers. A value it cannot carry is
**refused naming the field**, never coerced -- see
`venue/include/lrvx-venue/fix_field_parse.h`. Accepted: decimal digits only,
and nothing else.

| Wire value | Answer |
|---|---|
| `42`, `0`, `18446744073709551615` | accepted (the last is the largest id this venue can carry) |
| `ORD-A1`, `BTC-USD`, `123ABC`, `4.2`, `0x10`, `4e2` | refused -- `strtoull` stopped at the first junk character and handed the engine what it had read so far, so two clients with alphanumeric names both became order id 0 |
| `` (empty) | refused |
| ` 42`, `42 ` | refused -- a leading space is not part of a decimal integer |
| `+42`, `-1` | refused -- no sign; `-1` used to wrap to `UINT64_MAX`, the id a client that legitimately named `UINT64_MAX` gets |
| `0042` | refused -- `0042` and `42` are two different ClOrdIDs, and accepting both would hand them one order id |
| `99999999999999999999` | refused -- above `UINT64_MAX`; `strtoull` saturated it onto `UINT64_MAX` and set `ERANGE`, which nobody read |
| `4294967296` in 55 | refused -- above `UINT32_MAX`; the cast to `SymbolId` truncated it to 0, another instrument's book |

`ClOrdID` (11) is required on `D` and `OrigClOrdID` (41) on `F`/`G`, as FIX
4.4 requires them. `Account` (1) and `Symbol` (55) stay optional on `D`/`F`/`G`
-- the session stamps the account and a shard already knows its symbol -- but a
value that *is* present has to parse. On `i` and `Z` both are required, for
the reason the id block section below gives.

`ClOrdID` (11) on `F` is the one exception: it names only the request. A cancel
that leaves it out, or sends one that does not parse, is still carried out, and
the answer names the order in 11. Refusing it would leave the order working.

### OrderQty (38) on a replace

On `G`, `OrderQty` (38) is the size of the whole order, what it has already
executed included, as FIX 4.4 defines it. An order for 100 that has filled 30
and is replaced with `38=80` keeps 50 working and can buy 80 in all. Replaced
with `38=30` or less it has nothing left to work, and the venue answers with a
cancel.

The other protocols state what should be left instead: `newQty` in the binary
protocol and in JSON is the new remaining quantity.

### The name of an order after a replace

A replace names the order in `OrigClOrdID` (41) and brings a name of its own in
`ClOrdID` (11). Once it is accepted the order goes by the new one, as FIX 4.4
has it: execution reports carry it in 11, and the next `F` or `G` names the
order by it in 41.

| Message | 11 | 41 |
|---|---|---|
| `8` for the replace | the new name | the previous one |
| `8` after that | the new name | -- |
| `9` refusing the replace | the name the replace brought | the name it gave for the order |
| `8` for a cancel the client asked for | the name of the request | the name of the order |
| `9` refusing the cancel | the name of the request | the name it gave for the order |
| `8` for an order the venue took off | the name of the order | -- |

A cancel asked for with `F` is reported this way, and so is an order ended by a
`G` whose `OrderQty` is no more than it has filled. An operator, a lost
connection, a mass cancel, an OCO sibling and an expired `TimeInForce` all take
an order off without a request for it, so their reports have no 41. Neither has
the report of a cancel whose `F` had the same number in 11 and 41, or no usable
11. The name of a request never becomes a name of the order.

A client that read 11 on the report of its cancel as the order has to read 41
there: 11 is now the request.

`OrderID` (37) stays what it was. The name the order was entered under keeps
working in 41 as well.

A name can be used once. A replace whose `ClOrdID` the account has already used
is refused (`9`), and the order stays as it was. A replace changes the order and
leaves its name alone when it brings no name, repeats the one the order has now,
or has the same number in 11 and 41.
Names belong to the account, so two accounts may use the same number.

A session bound to no account sees the orders of all of them. It finds an order
by the name any account gave it, its own orders first. When that is more than
one order, the request is refused with `DuplicateClientOrderId` and nothing is
touched: put the owner in `Account` (1), or name the order by its `OrderID`,
where no other order goes by that number. Such a session cannot give an order a
name that already finds a working order of any account. The report of a cancel
goes to the owner of the order, so it carries the name of the request only when
the request came from the owner's account.

A `9` that refuses a request over a name, taken or shared, has 6 (Duplicate
ClOrdID) in `CxlRejReason` (102). An order the venue does not know has 1, and
any other refusal 99. `Text` (58) names the reason.

The names survive a restart: they are part of the engine's state, not of the
FIX session.

### TimeInForce (59) and GTD

`TimeInForce` used to map 3 and 4 and send everything else to GTC, including
values that name a deadline this venue cannot keep. It now accepts exactly the
four the engine runs, and refuses the rest naming `TimeInForce(59)`.

| 59 | FIX 4.4 | Answer |
|---|---|---|
| *absent* | -- | GTC, the default |
| 1 | GoodTillCancel | `TimeInForce::GTC` |
| 3 | ImmediateOrCancel | `TimeInForce::IOC` |
| 4 | FillOrKill | `TimeInForce::FOK` |
| 6 | GoodTillDate | `TimeInForce::GTD`, with `ExpireTime` (126) below |
| 0, 2, 5, 7, 8 | Day, AtTheOpening, GoodTillCrossing, AtTheClose, AtCrossing | refused -- each ends at a session boundary or an auction this venue does not run, and resting one as GTC turns an order the sender gave a deadline into one that never expires |
| anything else | -- | refused |

There is no `TimeInForce` for post-only: that arrives as `ExecInst` (18) `6`
ParticipateDoNotInitiate, which is how FIX spells it, and `TimeInForce::POST_ONLY`
is reachable only through the non-FIX transports.

`ExpireTime` (126) is **required** by `59=6` and refused unless it is a FIX
`UTCTimestamp` -- `YYYYMMDD-HH:MM:SS` with optional `.sss` milliseconds,
`20260925-12:00:00.250`. It is read as UTC by civil-date arithmetic
(`fix_field_parse.h`), never through `mktime`/`strptime`: those read the host's
`TZ` and locale, and an expiry that moves with the venue host's
`/etc/localtime` is not an expiry. The milliseconds are kept
(`.250` -> `...250000000` in `NewOrder::expiryNs`), and the parse is the exact
inverse of the `SendingTime` (52) printer both ends of a session already share.
A month outside 1-12, a day the month does not have, an hour above 23, a year
before 1970, after 2261 (nanoseconds since the epoch no longer fit an int64) or any other shape is refused naming `ExpireTime(126)`. On a
`TimeInForce` other than GTD, tag 126 carries no FIX meaning and is ignored.

## MassQuote (35=i) in

| Tag | Field | Maps to |
|---|---|---|
| 1 | Account | `QuoteLadder::accountId` -- **required**, see below |
| 117 | QuoteID | `QuoteLadder::clientOrderId` -- the ladder's own name; deduplicated once for the whole ladder, the same rule a `Quote` already applies to its two legs |
| 299 | QuoteEntryID | starts one level; levels are read in the order the entries arrive, up to `kQuoteLadderLevels` |
| 55 | Symbol | `QuoteLadder::symbol`, once per entry; every entry of one MassQuote must name the same symbol |
| 132 | BidPx | `QuoteLadderLevel::bidPrice` |
| 133 | OfferPx | `QuoteLadderLevel::askPrice` |
| 134 | BidSize | `QuoteLadderLevel::bidQty` |
| 135 | OfferSize | `QuoteLadderLevel::askQty` |

`NoQuoteSets` (296), `QuoteSetID` (302) and `NoQuoteEntries` (295) are the FIX
4.4 group counts; the decoder does not need them -- entries are read as they
arrive, delimited by `QuoteEntryID`, the way `FixMdCodec` reads repeating
market-data entries.

The decode is refused (no command is built, no engine call happens) when:

- **Account (1) or QuoteID (117) is missing.**
- **More than `kQuoteLadderLevels` entries are named.** `QuoteLadder::levels`
  above that is *clamped* by the engine (a live ladder never shrinks the
  wire format), so this is the codec's own check -- a client that named nine
  levels asked for something the ladder cannot represent and is told so,
  rather than having its ninth level silently dropped.
- **The levels are not ordered as received: bid strictly descending, ask
  strictly ascending.** The shape a ladder walking away from the mid always
  has. A MassQuote that does not honour it is refused rather than silently
  sorted -- sorting would submit a ladder the sender never asked for under
  its own QuoteID.
- **A level is missing one of BidPx/OfferPx/BidSize/OfferSize**, or a price
  or size does not parse as a clean fixed-point decimal (the same strict
  `decwire` parse every other FIX numeric field gets: no doubles, no
  exponents, no silent coercion).
- **An entry names a different symbol than the first one.** One MassQuote is
  one `QuoteLadder`, and a `QuoteLadder` is one symbol.

### The order-id block

FIX `MassQuote` carries no per-leg order id -- 117 QuoteID is the *ladder's*
own name, not an id base for its `kQuoteLadderLevels` legs a side. The venue
therefore derives `bidIdBase`/`askIdBase` deterministically from
`(accountId, symbol)` (`quoteLadderIdBase` in
`venue/include/lrvx-venue/quote_ids.h`): every MassQuote or
QuoteCancel from one account on one symbol addresses the same
`2*kQuoteLadderLevels`-id block, bid block then ask block. That is what lets
a QuoteCancel -- which names no ids of its own -- take down exactly the legs
the last MassQuote on that account/symbol put up, and what lets a later
MassQuote *replace* them rather than add a second set beside them, which is
the "replaced atomically, same ids" contract `QuoteLadder` already
documents.

This is also why Account (1) is required rather than left to the session to
stamp after decode, unlike `NewOrderSingle`: the id block is derived from
`accountId` *inside* `decode()`, before any session-level stamping could run,
so a decode that tolerated a missing Account would leave the ladder's own
`accountId` field disagreeing with the id block it was built from. `1=0` on a
bound session means "my account": the session stamps its own number over the 0
and moves the ladder to that account's block.

"Exactly the legs the last MassQuote on *that* account/symbol put up" is a
claim in two directions: one pair always reaches its own block, and no other
pair ever reaches it. The original fold, `account * 4099 + symbol`, only
delivered the first -- `(1, 4099)` and `(2, 0)` both fold to 8198 and were
handed the same sixteen ids, so either maker's QuoteCancel took the other's
ladder down. A bigger multiplier moves which pairs collide; it does not
remove the collision.

**The range.** The fold is positional, so each field has a width:

| Field | Width | Range |
|---|---|---|
| `Symbol` (55) | 32 bits | `0 .. 4294967295` -- the whole `SymbolId` type |
| `Account` (1) | 24 bits | `0 .. 16777215` (`FixCodec::kQuoteAccountLimit - 1`) |

`bidIdBase = kMarker + ((account << 32) | symbol) * 2 * kQuoteLadderLevels`,
`askIdBase = bidIdBase + kQuoteLadderLevels`. Injective over that whole range
by construction, and the blocks tile it: adjacent pairs are exactly one block
width apart, so no leg of one pair can land in another pair's block.

An `Account` above the range is **refused** naming `Account(1)`, on MassQuote
and QuoteCancel alike (`FixCodec::quoteIdBlockInRange`). A venue cannot fold
2^64 accounts x 2^32 symbols into 2^64 ids sixteen at a time -- the pigeonhole
is not negotiable -- so the choice is between refusing the pairs that do not
fit and wrapping two makers onto one ladder. A maker told "your account id is
outside the quoting range" can be given an account id inside it; a maker whose
quotes are cancelled by a stranger cannot tell that is what happened.

**The block is kept for its account.** The ids are easy to compute, so the
engine does not let anyone else take them. A `NewOrder`, `Quote` or
`QuoteLadder` of one account whose id lies in the block of another account on
this engine's symbol is refused with `DuplicateOrderId`, whatever transport it
came over and whether or not that account is quoting. A refused quote leaves
the quotes it would have replaced standing. Ids in the block of another symbol,
below the marker and above the last block are free for everybody. Restoring a
snapshot refuses nothing. A journal written before this rule is replayed under
it: an order resting on such an id is refused on the way.

## QuoteCancel (35=Z) in

| Tag | Field | Maps to |
|---|---|---|
| 1 | Account | `QuoteLadder::accountId` -- required |
| 55 | Symbol | `QuoteLadder::symbol` -- required |
| 298 | QuoteCancelType | not read: every engine shard already handles exactly one symbol, so "cancel every symbol" (4) and "cancel this symbol" are the same operation from here |

Decodes to a `QuoteLadder` with `levels = 0` targeting the same id block a
MassQuote from this account on this symbol would -- the engine's existing
"a shorter ladder takes its surplus levels down" rule does the rest; a
zero-level ladder takes ALL of them down.

## QuoteStatusReport (35=AI) out

Two different things answer with this message, both intentionally:

1. **The immediate acknowledgment of the MassQuote/QuoteCancel frame itself**,
   sent by `FixConnection::onFrame` before the frame falls through to the
   ordinary decode/admission/submit pipeline -- the same session layer that
   answers Logon, Heartbeat and an unknown MsgType directly, not an engine
   event. `297` QuoteStatus is `0` (Accepted) for anything this venue could
   turn into a `QuoteLadder`, `5` (Rejected) with `58` Text for anything it
   could not (see the refusal list above). `117` echoes the request's
   QuoteID when it had one.
2. **An engine-side refusal of a ladder that passed that check** --
   `RejectReason::QuoteNotPermitted` (the admission profile denies quoting,
   `AdmissionDeny::DenyQuote`) -- answers through the *same* report shape,
   from `FixCodec::encode`'s own `QuoteNotPermitted` case, over the ordinary
   `OutboundEvent` -> exec-report path. FIX has no honest `ExecType` for "your
   ladder never reached the book", and switching to an `ExecutionReport`
   partway through one MassQuote's story would be a second message format
   for the same conversation.

Every other engine-side event a ladder's legs produce (`OrderAccepted`,
`OrderCanceled`, `OrderExecuted`, ...) is unaffected and still travels as an
ordinary `ExecutionReport` per leg, exactly as it does for a `QuoteLadder`
submitted through any other transport -- `QuoteStatusReport` answers the
MassQuote/QuoteCancel *request*, not the legs it produces.

The immediate acknowledgment is sent the same way Logon/Heartbeat/session
Reject are (sequenced, not logged for resend): a `ResendRequest` whose range
covers it answers with `SequenceReset-GapFill` over that seq, same as every
other session-layer reply.

## Quotes-only admission

A market maker that only ever sends `MassQuote`/`QuoteCancel` should not be
able to place or cancel a plain order through the same session --
`AdmissionProfile::deny` carries `DenyNewOrder` (refuses `NewOrder`,
`RejectReason::NewOrderNotPermitted`) alongside the existing `DenyCancel`
(refuses `CancelOrder`) for exactly this profile, with `DenyQuote` left
unset. See `docs/venue/matching.md` for the full `AdmissionDeny` table.

## What does not change

A `QuoteLadder` decoded from a MassQuote runs through the exact same path
(`MatchingEngine::onQuoteLadder`, `engine::QuoteLadderLegs`), id for id and
event for event, as one submitted through any other transport. SBE's own
inbound `QuoteLadder` (schema version 8, template 7, see
`docs/venue/perimeter.md`) is unaffected. The golden replay corpus does not
change.

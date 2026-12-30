# Architecture

## The problem

A plant has PLCs, a DCS, a couple of OPC servers, a historian and some MQTT
devices. The business has SAP, an MES and a reporting stack. Connecting them
pairwise produces N×M integrations, each separately configured, separately
broken, and separately redone whenever a PLC is replaced.

A gateway collapses that to N+M: every source connects once to the gateway,
every consumer connects once to the gateway, and the gateway presents one
coherent namespace. The consumer-side interface is **OPC UA**, because it is the
one industrial interface that MES/ERP vendors already speak and that carries
browse, subscriptions, history and alarms in a single protocol.

## Component split

Mirrors AspenTech Inmation: **Core, Connector, Relay, Server**. Each is a
separate process and a separate container.

### Connector — the driver host

Loads driver plugins and talks to endpoints. Designed to be deployed *next to
the endpoint*, not next to the Core, for three reasons:

1. **Latency and polling.** Modbus and S7 are request/response. A 10 ms LAN hop
   per register read is survivable; a 60 ms WAN hop is not.
2. **One TCP port.** A Connector reaches the Core over a single port, so a
   plant-to-datacentre firewall rule stays small. Pushing drivers to the Core
   would instead require opening every protocol's port across that boundary.
3. **Buffering.** The Connector holds a store-and-forward buffer. When the link
   to the Core drops, it keeps collecting and spills to disk, then backfills.
   A gateway that silently loses data across a reconnect is worse than no
   gateway, because the archive is then quietly wrong rather than obviously
   absent.

The Connector is **zero-configuration**: it receives its entire configuration
from the Core. Nothing is configured on the plant-floor box.

### Core — the authority

Owns the object model, distributes configuration to Connectors, ingests values,
runs the processing engine (calculations, aggregation, alarms) and the Lua
scripting host, and writes history. The Core initiates connections *to*
Connectors, as Inmation's does.

### Relay — the boundary crossing

Bridges Core↔Connector across network segments. **Active** mode dials out;
**passive** mode listens. Both exist because plant network policy varies: some
sites will not permit inbound connections to the plant network, others will not
permit outbound from it. Without both, one of those sites cannot be served at
all.

### Server — the northbound face

The OPC UA server. Projects the entire object model into the UA address space,
so a consumer browses one endpoint and sees everything. Also hosts the
MQTT/Sparkplug publisher for cloud consumers.

## Object model

One hierarchical namespace, addressed by path:

```
/System/Core/Connector1/PlantA/Line3/Temperature
```

Every dynamic value is a **VQT** — Value, Quality, Timestamp.

### Quality is an OPC UA StatusCode

Not a private enum. This is load-bearing. A value travels device → driver →
Connector → Core → historian → northbound UA client, and every hop must carry
quality. Any private representation has to be translated at the northbound edge,
and a translation table between a small private enum and UA's 274 codes loses
information — typically by collapsing a specific diagnosis like
`BadDeviceFailure` into a generic "bad".

Using UA's codes end-to-end makes the northbound projection a cast rather than a
mapping. Southbound drivers map their protocol's native error to the closest UA
code; that step *is* lossy (Modbus has 8 exception codes, UA has 274), but it
happens once, at the edge, in the driver that knows what the error meant.

The code table is generated from the OPC Foundation's authoritative CSV by
`tools/gen_statuscodes.py`. CI fails if the generated file drifts from the
source, because a wrong value there mislabels data quality everywhere and would
never show up as a crash.

Severity lives in the top two bits: `0b00` Good, `0b01` Uncertain, `0b10` Bad,
`0b11` reserved. Two consequences the code depends on:

- `GoodCascade` is `0x04090000` — non-zero, but Good. A `raw != 0 means bad`
  check is wrong, and cascade handshaking codes are exactly what a DCS reports.
- Reserved `0b11` is treated as **Bad**. Anything uninterpretable must never
  read as usable data.

`Uncertain` counts as *usable*. That is what it means in UA, and discarding it
would throw away a sensor's last known good reading during a comms outage.
Correspondingly, `Status::operator bool` is true only for Good — a caller
writing a setpoint to a PLC has to decide explicitly whether Uncertain is
acceptable rather than having it pass a bare `if (status)`.

### Object types

Reproduces Inmation's I/O model.

| Type | Role | Nesting |
|---|---|---|
| `Core` | root of a Core's namespace | root |
| `Connector` | a Connector service instance | under `Core` |
| `Relay` | a Relay service instance | standalone |
| `Datasource` | managed client for one external system; carries driver id + connection config | under `Connector` |
| `SourceItem` | one source tag — the leaf mapping to a real device address | under `Datasource` |
| `HolderItem` | dynamic value with limits and location; archivable | anywhere |
| `Variable` | lightweight holder, no limits/location; archivable | anywhere |
| `TableHolder` | tabular data as JSON, schema-less or schema-defined | anywhere |
| `GenericItem` | periodic value generator, periodic Lua script, or performance counters | anywhere |
| `ActionItem` | Lua script triggered by a reference or manually; may create/delete/enable objects | anywhere |
| `ReportItem` | Lua returning JSON, consumed by reporting | anywhere |
| `RedundantItem` | merges several producing items into one logical tag with failover and merged history | under `Core`/`Connector` |
| `SchedulerItem` | time-based trigger | anywhere |
| `HistoryTransporter` | bulk history backfill from an external historian | anywhere |
| `FeedbackItem` | writes a target and verifies a feedback reference matches, with tolerance and timeout | anywhere |

**`FeedbackItem` is the one that makes write-back trustworthy.** SAP writes a
setpoint; the gateway writes it to the PLC, reads back the feedback tag, and
reports success only once the device confirms. Without it, "write succeeded"
means "the packet was accepted", which is not the same thing and is exactly the
gap that makes people distrust writing from ERP in the first place.

## Driver SPI

One interface, `libs/driver-sdk/include/otgate/driver/driver.hpp`. Capabilities
are declared, not assumed, so the Connector knows whether to subscribe or poll
and whether history and writes are available.

The Connector normalises everything a driver returns into VQT, which keeps the
Core and everything above it protocol-agnostic. **Adding a protocol never
touches the Core.**

Freezing this interface is the schedule-critical milestone: before it, driver
work is blocked; after it, every driver is independent, parallel work.

### The boundary is plain C

What a driver author *writes* is modern C++: subclass `DriverBase`, implement
`IDriver`, and invoke `OTGATE_DRIVER_EXPORT(MyDriver)` once at global scope. The
whole of `drivers/mock/src/module.cpp` is three lines.

What *crosses* the `dlopen` boundary is C99:

```c
const otgate_driver_descriptor* otgate_driver_entry(void);
```

a versioned table of function pointers over opaque handles and POD structs,
declared in `abi.h` — the only header a third party has to match.

This is not ceremony. A C++ abstract class with `std::string` and `std::vector`
in its signatures is **not** ABI-stable across a module boundary: libstdc++ and
libc++ lay them out differently, and so do two libstdc++ builds that disagree
about `_GLIBCXX_USE_CXX11_ABI`. A module built with the wrong one loads
successfully and then corrupts memory — the worst possible failure mode, because
it appears as data corruption in an unrelated subsystem weeks later. The C
boundary costs a thin translation layer forever and buys an interface that does
not have to break for any toolchain, the Windows Connector cross-build included.

Three rules make it work:

- **`vtable_size` comes first in the table.** An entry added after the last
  mandatory one is checked against that size at its call site before being read,
  so growing the table is backwards compatible and does *not* bump
  `OTGATE_DRIVER_ABI_VERSION`. A host that demanded `sizeof(vtable)` would turn
  every later addition into a breaking change for every driver already shipped;
  `test_driver_sdk.cpp` asserts that an older, shorter table still loads.
- **Lifetimes are stated, not inferred.** Arguments the host passes in are
  borrowed for that call only; data a driver hands back stays valid until the
  next call on the same instance. A driver that needs to keep an address copies
  it.
- **Exceptions never reach C.** The shim `OTGATE_DRIVER_EXPORT` emits catches
  everything and converts it to a `Status` — `std::bad_alloc` to
  `BadOutOfMemory`, anything else to `BadInternalError` carrying `what()`.
  A protocol stack that throws cannot unwind through a C frame.

### Threading

**One thread per `Datasource`.** Every `IDriver` call and every `DataCallback`
runs on it, so a driver needs no internal locking. `state()` is the single
exception and must read an atomic, because the host polls it from elsewhere.

A driver whose protocol library has its own event loop — open62541 needs
`UA_Client_run_iterate`, paho delivers on a thread it owns — gets that thread
through `service(budget)`, which the Connector calls once per worker iteration
while connected. A driver may deliver values from inside it. Without that entry
point the threading contract would be unimplementable for every asynchronous
protocol, which is exactly the kind of gap building the Connector against the
interface is meant to find before it freezes.

### The contract suite

`tests/contract/driver_contract.cpp` is the suite every driver must satisfy —
23 checks covering connect/disconnect idempotence, browse paging and
cycle-safety, one value per node in request order, per-item write status,
subscribe delivery and replacement, and **declared capabilities matching actual
behaviour**. A driver that claims `subscribe` and delivers nothing fails.

It runs twice against `drivers/mock`: once linked directly, once `dlopen`'d
through `DriverRegistry`. The second run is what makes the C boundary more than
an assertion — `nm -D` on the built module shows exactly one defined `otgate`
symbol (`otgate_driver_entry`) and zero undefined ones, so it genuinely resolves
nothing from the host.

### In-process and out-of-process hosting


A Connector can host a driver as a `dlopen`'d module or as a separate child
process speaking the same wire protocol. Three independent reasons:

1. **Licence isolation.** `libiec61850` and `lib60870` are GPL-3.0-or-commercial
   and BACnet Stack is GPL-2.0-with-linking-exception. Out-of-process hosting
   keeps them from being linked into an Apache-2.0 product. For those three it
   is the licence boundary itself, not a tuning knob — see
   [`licensing.md`](licensing.md).
2. **OPC Classic.** DA/HDA/A&E are Windows COM/DCOM and cannot run on Linux at
   all. The Windows Connector is this same driver-host contract cross-compiled,
   not a parallel codebase.
3. **Fault isolation.** A segfault in one vendor's protocol stack must not take
   down a Connector serving forty other devices.

## Wire protocol

`libs/wire` carries Core ↔ Connector ↔ Relay traffic over **one TCP port**.

### Who dials whom, and why

**The Connector listens; the Core dials in.** This looks backwards — the
Connector is the data producer — and it is the shape inmation uses, for a reason
that has nothing to do with data flow and everything to do with firewalls. A
plant network with forty Connectors needs *one* inbound rule per Connector and
none outbound, rather than forty outbound rules reviewed by a security team that
reasonably dislikes plant equipment initiating connections.

It also means a Connector keeps producing and spooling with no Core at all,
which is what makes the Core restartable without a maintenance window.

### Framing

24-byte header, little-endian, written field by field — a protocol's bytes are
not a struct's bytes:

| Field | Bytes | Notes |
|---|---|---|
| magic | 4 | `OTGW`. Checked first, so an HTTP request or a TLS hello on the port costs one comparison |
| version | 2 | |
| type | 2 | `MessageType` |
| codec | 1 | `None` / `Deflate` / `Zstd` |
| flags | 1 | continued, ack-requested |
| body length | 4 | on-the-wire bytes |
| plain length | 4 | decompressed bytes |
| crc32c | 4 | Castagnoli, over the body as sent |
| reserved | 2 | |

Every bound is checked **before anything is allocated from it**: an oversized
body length, a decompression bomb in the plain length, two lengths that
disagree on an uncompressed frame, an unknown codec. A reader that trusted a
length field would let a 24-byte header make it allocate 4 GiB — the cheapest
denial of service there is against a service listening on a plant network. The
CRC is verified *before* decompressing, for the same reason. `test_wire.cpp`
feeds it every truncation and each of those corruptions.

### Two encodings, on purpose

**Control messages** (`Hello`/`Welcome`, `ApplyConfig`/`ConfigAck`,
`WriteRequest`/`WriteResponse`, `BrowseRequest`/`BrowseResponse`, `Ping`/`Pong`,
`Bye`) use **MessagePack**. They are rare and benefit from being
self-describing: a decoder ignores keys it does not know and defaults keys that
are absent, so an older peer and a newer one interoperate without a flag. This
is the thing Ignition got wrong — its WebSocket transport carries **Java
serialization**, which couples the wire format to the runtime and is precisely
why 8.3 needs `gateway.network.allowJavaSerialization=true` to talk to 8.1. No
language-native encoding appears anywhere in this protocol.

**Value batches** use a packed **columnar** layout, because they are the hot
path and a record per sample wastes most of its bytes on repetition:

```
u8  layout version
varint sequence, varint datasource id, varint sample count
[ object id column    ]  zigzag varint deltas
[ source time column  ]  zigzag varint deltas
[ server time column  ]  u8 mode: absent | same-as-source | explicit
[ quality column      ]  run-length pairs
[ value column        ]  one tagged value each
```

Repeated tag ids and monotonic timestamps collapse to one or two bytes each, and
a batch of healthy samples is one quality run. `test_wire.cpp` asserts the
claim rather than assuming it: 5000 samples compress to **under three bytes a
sample**, all in. The integer tags carry the declared width (`SByte`, `Int16`,
… `UInt64`) rather than a single signed/unsigned pair, because a value that goes
out as an `SByte` and comes back as an `Int64` has lost the type the northbound
UA address space declares for that node.

A corrupt batch is refused whole. A quality run that does not cover exactly
every sample is an error, not something to paper over: the failure mode of
guessing is archiving bad readings as good ones.

### Store and forward

`Spool` is the buffer that makes an outage a delay instead of a gap: a bounded
memory ring, spilling to disk segments, with a length and a CRC-32C per record
so a torn tail from a power cut is truncated on reopen and everything before it
survives. An industrial PC next to a line loses power as a matter of routine, so
that is the expected case, not an exceptional one.

Two decisions differ from inmation deliberately:

- **A full spool refuses, all-or-nothing, and counts it.** inmation's
  store-and-forward buffer defaults to 20 GB and *purges the oldest records*
  when full; its own documentation says purged data is lost. Backpressure an
  operator can alarm on beats data loss discovered months later in a report
  nobody can reconcile. The refusal counter is logged on shutdown.
- **The acknowledgement watermark is written *after* the records it covers are
  deleted.** The other order risks a crash in between leaving a watermark that
  hides records still on disk — a permanent gap. This way the worst case is a
  replay, which the archive's unique composite `_id` absorbs. Duplicates are
  recoverable; gaps are not.

A batch is released only when the Core reports it **durable**, not when it is
received. A Core that acked on receipt would let the spool drop its copy before
MongoDB had it.

### Session

Handshake with a timeout, heartbeats that close the link after two missed
replies, and reconnect with exponential backoff plus ±20% jitter so a Core
restart does not bring every Connector back on the same millisecond.

One asymmetry worth stating, because getting it wrong costs an outage: **backoff
applies only to the side that dials.** The Connector is a listener whose
acceptor never stopped listening, so delaying its next `accept()` only holds a
returning Core in the TCP backlog — its connect succeeds and then nothing
answers it. For the same reason, a `Bye` carrying `reconnecting = false` retires
a *dialler*; a listener that honoured it would be unreachable until someone
restarted it, while still spooling with nowhere to send.

## Repository

MongoDB, for both the model and history.

- **Model** — `model.objects`, versioned. The Core watches a **change stream**
  to push configuration deltas to Connectors. This is why the development stack
  runs a single-node replica set: change streams and transactions both require
  one, and a standalone `mongod` fails only at `watch()` time.
- **History** — `history.samples`, a **regular collection**, not a MongoDB
  time-series collection. Time-series buys roughly an order of magnitude in
  storage density and forbids unique indexes, and idempotent writes are not
  negotiable here: a Connector replaying its store-and-forward buffer after a
  reconnect cannot know how much of its last batch landed, so a duplicate-
  tolerant archive would quietly double-count every value in the overlap and
  every aggregate over that window would be wrong. The `_id` is therefore the
  composite `{o: objectId, t: sourceMillis, ns: subMillisNanos}`, and
  uniqueness comes free from the mandatory `_id` index. A large archive is
  recoverable; a wrong one is not.

  A secondary index on `{"_id.o": 1, "_id.t": 1}` carries range reads: MongoDB
  compares a document `_id` as a whole and cannot serve a range on `_id.t` from
  the `_id` index alone.
- **Sub-millisecond precision** — BSON `Date` is millisecond-resolution, which
  would silently collide two samples of a fast signal inside the same
  millisecond. The remainder is stored alongside it as `_id.ns`, range filters
  run at millisecond granularity so they use the index, and the bounds are
  narrowed exactly in C++. A page cursor is set from what the *database*
  returned rather than from what survived that narrowing — otherwise a page
  whose samples were all trimmed at a boundary would look like the end of the
  series and a paged export would stop early.
- **`erase()` rounds inward.** Where a requested range falls mid-millisecond it
  deletes slightly less than asked rather than slightly more: deleting too
  little is recoverable, deleting a sample the operator did not ask about is
  not.
- **Write path** — lock-free ring per Connector session → batching writer
  (bounded by both batch size *and* linger time) → bulk unordered insert, with
  duplicate keys from a replay resolved by upserting just the conflicting
  samples. Backpressure propagates to the Connector's store-and-forward buffer,
  which spills to disk rather than dropping values. A full queue is refused
  **all-or-nothing**, so the Connector's buffer still knows it owns every sample
  in the rejected batch.
- **Deadband / exception reporting** per tag, absolute or percent, plus a
  max-time-without-sample heartbeat. This is what keeps "archive everything in
  real time" affordable at scale.
- **Read path** — raw plus `Interpolative / Average / TimeAverage / Min / Max /
  Count / Delta / PercentGood`, computed by one free function
  (`repository::computeAggregate`) rather than by a `$group` pipeline. A
  pipeline would be faster and would also be a *second* implementation of the
  aggregate semantics; a divergence between it and the reference store would be
  invisible on a trend. Industrial data is exception-reported, so the
  aggregates are time-weighted over how long each value *held*, and the sample
  immediately before the window is fetched as the leading edge — without it
  every windowed average starts from a hole.
- **Subtree queries** are anchored regexes on the indexed `path` field. A
  string-prefix range would match a sibling (`/Plant` capturing `/PlantB`); a
  segment-array match would need one index per depth.

Two backends implement these interfaces: `MemoryModelStore`/`MemoryHistoryStore`
(the reference implementation, used by the Core's tests and by anything that
needs a repository without a database) and the mongocxx backend behind a pimpl,
so nothing above this layer includes a driver header. Both are held to the
*same* executable assertions in `tests/contract/store_contract.cpp` — the unit
suite runs them against the reference stores, the integration suite against a
real MongoDB container. Writing the assertions twice would guarantee the two
eventually drift, and a drift here does not announce itself: it produces an
archive that is quietly different depending on which backend is deployed.

Scaling is MongoDB's: replica sets for redundancy, sharding for growth.

## Write-through

The point of the whole system:

```
UA client write
  → Core resolves the target SourceItem
  → routes to the owning Connector
  → driver writes to the device
  → device acknowledges
  → FeedbackItem verification (when configured)
  → status returned to the UA client
```

Synchronous status, not fire-and-forget. A consumer that cannot tell whether its
write landed will not be used for anything that matters.

## Conventions

- C++20. `Status`/`Result<T>` for errors; exceptions only across third-party
  boundaries that throw, caught and converted at that boundary.
- Public headers in `<lib>/include/otgate/<lib>/`, implementation in `<lib>/src/`.
- Generated files are committed and regenerated in CI to detect drift.
- Every driver passes the shared contract suite before it is considered done.

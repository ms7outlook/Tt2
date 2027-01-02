# otgate — OT Data Gateway

One gateway between plant equipment and business systems.

It finds industrial endpoints on the network, connects to them, reads and writes
their tags, archives every value in real time, and re-exposes the whole lot as a
**single OPC UA server**. MES, ERP and SAP connect to one endpoint instead of to
every PLC, DCS and historian separately — and writes from that one endpoint
propagate back to the original source tag, verified.

> **Status: early development.** The build system, object-model foundations and
> service skeletons are in place. Protocol drivers, the historian and the
> northbound server are being implemented — see [Roadmap](#roadmap).

## Why this exists

Vertical integration normally means one point-to-point integration per system:
SAP to the historian, MES to a handful of PLCs, a bespoke OPC bridge for the
line that uses a different vendor. Every one of them is separately configured,
separately broken, and separately re-done when a PLC is replaced.

`otgate` follows the architecture AspenTech Inmation uses — **Core, Connector,
Relay, Server over a hierarchical object model with a MongoDB repository** —
because that architecture is the right shape for this problem. What it does not
follow is the deployment weight: no Windows-only services, no DCOM requirement
for the common path, no per-tag licence, no thick engineering client. Linux
containers, a browser UI, Apache-2.0.

## Architecture

```
   FIELD                  SOUTHBOUND            CENTRAL            NORTHBOUND       CONSUMERS
┌────────────┐      ┌──────────────────┐  ┌──────────────────┐ ┌───────────────┐ ┌──────────┐
│ PLC / DCS  │◄────►│    Connector     │  │                  │ │ OPC UA Server │◄│ SAP/ERP  │
│ OPC server │driver│  (driver host,   │─►│      Core        │►│  (open62541)  │ │ MES      │
│ Modbus dev │plugin│   store-and-     │ 1│  model · engine  │ ├───────────────┤ │ SCADA    │
│ MQTT broker│      │   forward)       │TCP  history writer  │ │ REST + WS API │◄│ Browser  │
│ Historian  │      └──────────────────┘port│  Lua · alarms   │ ├───────────────┤ │ Grafana  │
└────────────┘               ▲          └────────┬─────────┘ │ MQTT/Sparkplug│►│ Cloud    │
                      ┌──────┴──────┐            │           └───────────────┘ └──────────┘
                      │    Relay    │ DMZ        ▼
                      │(active/pass)│      ┌──────────────┐
                      └─────────────┘      │   MongoDB    │ model + time-series history
                                           └──────────────┘
```

| Component | Binary | Role |
|---|---|---|
| Core | `otgate-core` | Owns the object model, distributes config, runs the engine, Lua host and history writer |
| Connector | `otgate-connector` | Zero-config driver host next to the endpoint; buffers locally, forwards over one TCP port |
| Relay | `otgate-relay` | Bridges Core↔Connector across network segments, active or passive |
| Server | `otgate-server` | Northbound OPC UA (read, write-through, history, A&C) + Sparkplug publisher |
| Web API | `otgate-webapi` | REST + WebSocket; serves the browser engineering client |
| CLI | `otgate` | `discover`, `browse`, `read`, `write`, `tail`, `model` |

See [`docs/architecture.md`](docs/architecture.md) for the object model and the
reasoning behind the component split.

## Protocol support

Drivers implement one interface (`otgate::driver::IDriver`) and are loaded as
plugins, so adding a protocol never touches the Core.

| Protocol | Status | Tag discovery |
|---|---|---|
| OPC UA (realtime, A+C, history) | in progress | **automatic** — self-describing, recursive browse |
| Modbus TCP + RTU | in progress | partial — device found by probe, registers need a profile¹ |
| Siemens S7-300/400/1200/1500 | planned | partial — identity readable, DB layout needs config |
| Allen-Bradley Logix 5000 | planned | **automatic** — Logix tag-list upload |
| MQTT / Sparkplug B | planned | **automatic** — `NBIRTH`/`DBIRTH` announce metrics |
| Kafka, ODBC/SQL, HTTP/REST | planned | schema/topic introspection |
| BACnet/IP | planned | **automatic** — Who-Is + object enumeration |
| DNP3, IEC 61850 MMS, IEC 60870-5-104 | planned | integrity poll / SCL model |
| Omron FINS/NJ, Mitsubishi MELSEC, Beckhoff ADS | planned | partial |
| OPC Classic DA/HDA/A&E | planned | **Windows Connector only**² |

¹ Modbus has no self-description. Discovery finds the device and probes which
register ranges respond, but cannot know what a register *means*. The answer is
a device profile library plus a one-time mapping UI — not a pretence of full
auto-discovery.

² DA/HDA/A&E are COM/DCOM. They cannot be hosted on Linux at all; they are
reachable only through the Windows Connector.

## Build

Requires a C++20 compiler, CMake ≥ 3.25 and Ninja.

```bash
# Ubuntu 24.04 — most dependencies are packaged
sudo apt-get install -y build-essential cmake ninja-build \
    libspdlog-dev libfmt-dev nlohmann-json3-dev libyaml-cpp-dev \
    catch2 libssl-dev

cmake --preset dev
cmake --build build -j"$(nproc)"
ctest --preset unit
```

### The MongoDB backend

`mongo-cxx-driver` is not packaged on Ubuntu, so it is built once into a prefix:

```bash
sudo apt-get install -y libmongoc-dev libbson-dev
tools/install_mongocxx.sh                 # /usr/local, or pass a prefix
```

The version is pinned at `r3.10.2` and the pairing matters: mongocxx checks the
`libmongoc` it was built against, and r3.11+ wants 1.28, which is newer than
Ubuntu 24.04 ships. Bump both together or not at all.

Without it the build still succeeds — CMake reports the driver as missing,
forces `OTGATE_WITH_MONGODB=OFF`, and the in-memory reference stores cover the
whole repository interface, so `ctest --preset unit` stays green. Only the
integration suite needs a database:

```bash
docker compose -f deploy/compose/docker-compose.yml up -d --wait mongodb
ctest --test-dir build -L integration
```

Dependency resolution prefers platform packages and falls back to `FetchContent`
for the few that are not packaged (`OTGATE_DEPS_MODE=auto`, the default).
Building everything from source costs roughly 40 minutes on four cores, which is
why it is not the default. `vcpkg.json` is the portable route and the one used
for the Windows Connector:

```bash
cmake --preset vcpkg     # needs VCPKG_ROOT
```

Other presets: `release`, `asan` (ASan+UBSan under clang), `tsan`, `tidy`.

## Development stack

```bash
cd deploy/compose
docker compose up -d mongodb          # repository only
docker compose --profile sim up -d    # + Modbus and OPC UA simulators
```

MongoDB runs as a **single-node replica set**, not a standalone `mongod`. Change
streams — which the Core uses to push configuration deltas to Connectors — and
multi-document transactions both require one. A standalone instance accepts
writes and then fails the moment anything calls `watch()`, which shows up as
"config never reaches the Connector" rather than as an obvious error.

### The verification gate

Every step ends in the same gate, and it is run rather than assumed: gcc and
clang x Debug and RelWithDebInfo under `-Werror`, ASan+UBSan, TSan, clang-format,
and **zero clang-tidy findings** across `libs apps drivers tests`.

Running it in full at step 6 exposed three places where the gate itself had gaps,
all recorded here because each had been passing by not actually running:

- **gcc RelWithDebInfo** failed inside Boost.Asio, not our code:
  `-Wnull-dereference` fires on `io_context::basic_executor_type::operator==`,
  a line that compares two pointers and dereferences nothing. Attributed to the
  inlining site, so `-isystem` does not silence it. Carved out for optimised
  builds under GCC < 14 in `cmake/CompilerWarnings.cmake`, next to the
  equivalent fmt carve-out.
- **clang-tidy had never analysed any open62541-dependent translation unit.**
  open62541 generates `nodeids.h` at build time, and the tidy job configures
  without building, so every such file failed with `file not found` - and a
  failed parse makes clang-tidy emit a flood of collateral findings in headers
  that are actually clean. The fix is to build `open62541` before running tidy;
  the index in `build/tidy` is useless for those files without it.
- **Three real findings in step 4 and step 5 code** surfaced once tidy ran for
  real: a `const` return blocking a move in `connector_link.cpp`, an
  unchecked-optional report on the write path (a false positive - the
  `condition_variable` predicate *is* the check - now suppressed with that
  reason), and an empty `catch` in `wire::Session::teardown` that is genuinely
  unavoidable, because `BOOST_ASIO_NO_DEPRECATED` removes
  `basic_waitable_timer::cancel(error_code&)` and leaves only the throwing form.

Suppressions are per-line with the reason stated, never per-file or per-check,
and anything suppressed in third-party code is scoped to that library's targets.
One consequence worth knowing: `NOLINTNEXTLINE` must be the **last** line before
the statement, and clang-format may wrap a statement so the diagnostic lands on
a continuation line - in that case `NOLINTBEGIN`/`NOLINTEND` is the only form
that holds.

## Repository layout

```
libs/       common · core-model · repository · driver-sdk · wire · scripting · discovery
drivers/    one plugin per protocol
apps/       core · connector · relay · server · webapi · cli
ui/         browser engineering client
profiles/   device profiles for non-self-describing protocols (Modbus)
deploy/     Dockerfiles and compose stacks
tests/      unit · contract (assertions shared across suites) · integration
tools/      code generators
docs/       architecture · object model · drivers · licensing
```

## Writing a driver

The plugin interface is frozen. A new protocol is a self-contained piece of
work: implement `IDriver`, pass the contract suite, done — no Core changes, no
coordination with anything else in flight.

```cpp
// drivers/mything/include/otgate/drivers/mything_driver.hpp
class MyThingDriver final : public otgate::driver::DriverBase {
public:
    [[nodiscard]] otgate::driver::DriverInfo info() const override;
    [[nodiscard]] otgate::Status connect(const otgate::driver::ConnectionConfig&) override;
    [[nodiscard]] otgate::Status disconnect() override;
    [[nodiscard]] otgate::Result<std::vector<otgate::VQT>> read(
        std::span<const otgate::driver::NodeRef>) override;
    // ... plus whatever your declared capabilities promise
};
```

```cpp
// drivers/mything/src/module.cpp — the entire boundary
#include "otgate/driver/export.hpp"
#include "otgate/drivers/mything_driver.hpp"

OTGATE_DRIVER_EXPORT(::otgate::drivers::MyThingDriver)
```

```cmake
# drivers/mything/CMakeLists.txt
otgate_add_driver(mything ID mything SOURCES src/mything_driver.cpp src/module.cpp
                  LIBS SomeProtocol::SomeProtocol)
```

Then run the contract suite against it. It is not a formality — it checks that
your *declared capabilities match your actual behaviour*, that browse
terminates, that `read` returns exactly one value per node in request order,
that `write` reports status per item, and that failures come back as a `Status`
rather than as an exception.

`drivers/mock` is the worked example, and deliberately exercises every corner of
the interface: scriptable values, configurable latency, injected failures, and
simulated faults. Copy it.

What to be careful about:

- **Capabilities are a promise.** Declaring `subscribe` and delivering nothing
  fails the suite. Declare only what you implement; a driver that polls is a
  perfectly good driver.
- **One thread.** Every call arrives on the datasource thread, so you need no
  locks — except `state()`, which must read an atomic. If your protocol library
  has its own event loop, pump it in `service()`, which the Connector calls on
  that thread.
- **Borrowed in, stable out.** Arguments are valid for the call only. What you
  return must stay valid until the next call on the same instance.

## Roadmap

The target is full parity with AspenTech inmation — all 205 of its object
classes — plus the places its own documentation and release notes show it to be
weak. That splits into three phases.

### Phase A — the gateway (~60 classes)

| # | Milestone | State |
|---|---|---|
| 1 | Foundation: build, CI, `libs/common` | **done** |
| 2 | Object model (VQT, quality, object types) | **done** |
| 3 | MongoDB repository + historian | **done** |
| 4 | Driver SDK + wire protocol + Connector — **SPI freeze** | **done** |
| 5 | Core service | **done** |
| 6 | Tier-1 drivers: OPC UA client + Modbus | **done** |
| 7 | Access model + audit trail — one enforcement point | next |
| 8 | **Northbound OPC UA server — acceptance milestone** | |
| 9 | `FeedbackItem` + verified write-back | |
| 10 | Alarms & Events (13 classes) | |
| 11 | History chain (20 classes) | |
| 12 | `Broker` + `Cache` | |
| 13 | Discovery: sweep → per-driver `probe()` → rules | |
| 14 | Lua host + the full `syslib` surface | |
| 15 | External integration (11 classes) | |
| 16 | `HealthMonitor` + performance counters + ITLog | |
| 17 | Web API + engineering UI + MassConfig | |
| 18 | Relay + Windows Connector + OPC Classic | |
| 19 | Remaining drivers + vendor bridges | |

### Phase B — the application suite (~145 classes)

ISA-95 hierarchy and equipment model, materials, batch/S88 with batch
production records, OEE/TPM, KPI dashboards, trends and displays, reporting,
operator screens and alarm notification pipelines, gateway-to-gateway data
transfer.

### Phase C — redundancy beyond inmation's

True active/standby Core failover with leader election, which inmation does not
have, on top of parity with its Master/Local redundant data flow and autonomous
site operation.

**Step 4 is the schedule-critical one**: freezing the driver interface is what
turns protocol breadth from sequential work into parallel work. **Step 7 moved
forward** from late to now — permissions and audit must be enforced at a single
choke point, and right now only two writers exist in the whole system. Every
step after this adds one.

## Safety

Writing to live plant equipment is consequential, so the defaults are
conservative:

- Tag writes are **deny-by-default**; a tag must be explicitly marked writable.
- Discovery produces **proposals**. Auto-commit is opt-in per subnet — the
  gateway does not connect to and write to unknown equipment on its own.
- `FeedbackItem` verifies a write actually took effect at the device before
  reporting success upstream.
- Services run unprivileged. Discovery requests `CAP_NET_RAW` explicitly rather
  than running as root.

## Licence

Apache-2.0. Dependency licences — including three copyleft protocol stacks that
are deliberately isolated into out-of-process driver hosts — are catalogued in
[`docs/licensing.md`](docs/licensing.md). Read it before adding a dependency.

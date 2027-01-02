# Licensing

This file is a deliverable, not a formality. Three of the protocol stacks the
gateway needs are copyleft-or-commercial, and getting their boundary wrong is
expensive to unwind after the fact — it means either relicensing the product or
rewriting a protocol stack. The architecture carries a specific mitigation for
it (out-of-process driver hosts), and this file records which library sits on
which side of that line and why.

**This is engineering documentation, not legal advice.** Before distributing
anything built from this repository, have counsel review the conclusions below.

## The gateway's own licence

`otgate` is Apache-2.0.

## How the boundary works

Drivers are plugins. A Connector can host a driver two ways:

- **In-process** — the driver is a `.so`/`.dll` the Connector `dlopen`s. The
  driver shares the Connector's address space, so the Connector and the driver's
  dependencies form a single combined work.
- **Out-of-process** — the driver runs as a separate executable and talks to the
  Connector over the same wire protocol a remote Connector uses. Nothing from
  that process is linked into the Connector.

Permissive and weak-copyleft dependencies are hosted in-process. Strong-copyleft
dependencies are hosted **out-of-process only**, so the GPL'd code is a separate
program communicating at arm's length rather than a linked library.

This is also why the out-of-process host is not an optional tuning knob: for
`libiec61850`, `lib60870` and BACnet Stack it is the licensing boundary itself.
A build that links any of them into `otgate-connector` is a licence violation,
not merely a configuration choice, and CI must not offer that configuration.

## Dependency inventory

### Core (always linked)

| Library | Purpose | Licence | Hosting |
|---|---|---|---|
| fmt | formatting | MIT | in-process |
| spdlog | logging | MIT | in-process |
| nlohmann/json | JSON | MIT | in-process |
| yaml-cpp | configuration | MIT | in-process |
| Catch2 | tests (not shipped) | BSL-1.0 | test-only |
| mongo-c-driver / mongo-cxx-driver | repository + historian | Apache-2.0 | in-process |
| Lua 5.4 | scripting | MIT | in-process |
| sol2 | Lua bindings | MIT | in-process |
| OpenSSL | TLS, UA security policies | Apache-2.0 | in-process |

### Protocol stacks

| Library | Protocol | Licence | Hosting | Note |
|---|---|---|---|---|
| open62541 | OPC UA client **and** server | MPL-2.0 | in-process, **statically** | File-level copyleft, so static linking is fine: the obligation attaches to open62541's own files, not to ours. Modifications to those files must be published, so **do not vendor-patch it** — depend on it and carry changes as build options. `libs/opcua` and our conversion layer are separate files and unaffected. |
| libmodbus | Modbus TCP/RTU | LGPL-2.1+ | in-process | **Dynamic linking only.** Static linking would impose relinking obligations on the whole product. |
| snap7 | Siemens S7 | LGPL-3.0 | in-process | Dynamic linking only, as above. |
| libplctag | Allen-Bradley Logix | MPL-2.0 / LGPL-2.1 dual | in-process | Take the MPL-2.0 option. |
| Eclipse Paho C/C++ | MQTT | EPL-2.0 / EDL-1.0 dual | in-process | Take EDL-1.0 (BSD-style). |
| Eclipse Tahu | Sparkplug B | EPL-2.0 | in-process | Weak, file-level copyleft. |
| librdkafka | Kafka | BSD-2-Clause | in-process | |
| nanodbc | ODBC/SQL | MIT | in-process | |
| libcurl | HTTP/REST | curl (MIT-like) | in-process | |
| OpenDNP3 | DNP3 | Apache-2.0 | in-process | |
| **BACnet Stack** (Karg) | BACnet/IP | **GPL-2.0 + linking exception** | **out-of-process** | The exception arguably permits linking, but the wording is older than the project's current layout. Out-of-process costs us nothing and removes the question. |
| **libiec61850** | IEC 61850 MMS | **GPL-3.0 or commercial** | **out-of-process** | No exception. Linking makes the combined work GPL-3.0. |
| **lib60870** | IEC 60870-5-104 | **GPL-3.0 or commercial** | **out-of-process** | As above. |

### Vendor SDK bridges

| Bridge | Licence | Status |
|---|---|---|
| AVEVA/OSIsoft PI, PI AF | proprietary SDK | Needs a licence we do not hold. Scaffolded against `IDriver`; cannot be built or tested here. |
| Honeywell PHD | proprietary SDK | As above. |
| AspenTech IP.21 (gRPC/SQLplus) | proprietary | As above. |
| **OPC Classic DA/HDA/A&E** | Windows COM | Needs the OPC Foundation redistributables and Windows. Not a licence problem, a platform one — see below. |

## Verified, step 6

The two Tier-1 stacks are built, linked and checked — not assumed.

| Claim | How it was verified | Result |
|---|---|---|
| libmodbus is **dynamically** linked | `ldd build/drivers/libotgate_driver_modbus.so \| grep modbus` | `libmodbus.so.5 => /lib/x86_64-linux-gnu/libmodbus.so.5` — dynamic, LGPL-2.1 satisfied |
| open62541 is statically linked | `libopen62541.a` built from source by FetchContent and archived into the driver module | static, MPL-2.0 satisfied by file-level copyleft |
| open62541 is not vendor-patched | No patch step in `cmake/Dependencies.cmake`; everything it needs is a CMake option | unmodified |

**libmodbus deliberately has no `FetchContent` fallback.** A source fallback would quietly static-link it on
a machine where the system package is absent, which is precisely the configuration the LGPL's relinking
clause makes expensive. A missing libmodbus is therefore a configure-time error telling the operator to
install the package, not a silent build that violates a licence.

### open62541's build options, and one that is ours

`cmake/Dependencies.cmake` sets `CMAKE_INTERPROCEDURAL_OPTIMIZATION=OFF` for open62541. That is not a
licence matter but it is a trap worth recording: open62541's own `CMakeLists.txt` turns LTO **on** when
neither unit tests nor an explicit IPO setting are present, which makes its archive members LLVM bitcode.
GNU `ld` under clang then fails to link with *"plugin needed to handle lto object"* while gcc's driver
succeeds, so the build breaks for one compiler only — a day lost to a diagnosis that has nothing to do with
the code.


## Non-licence constraint worth recording here

**OPC Classic cannot run on Linux.** DA, HDA and A&E are COM/DCOM technologies.
There is no port, and no amount of effort changes that. They are reachable only
from the Windows Connector. This is recorded alongside licensing because both
are constraints that no amount of development speed removes, and both get
mistaken for "not done yet".

## Data and specifications

| Artefact | Source | Terms |
|---|---|---|
| `third_party/opcua/StatusCode.csv` | OPC Foundation, `UA-Nodeset/Schema` | Redistributable per the OPC Foundation's specification terms. It is reference data consumed by `tools/gen_statuscodes.py`; it is not modified. |

## Rules for contributors

1. Adding a dependency means adding a row to this file in the same commit.
2. Never link a GPL stack into `otgate-connector` or any in-process plugin. If a
   protocol only has a GPL implementation, it gets an out-of-process host.
3. Link LGPL libraries dynamically. Never statically.
4. Do not vendor-patch an MPL-2.0 library in place; carry fixes upstream or in
   separate files.
5. Do not commit vendor SDK headers or binaries.

# Drivers

A driver is a shared module that teaches the gateway one protocol. It is loaded by a **Connector**, never by
the Core, and it reaches the gateway through a frozen plain-C ABI — so a driver built against one release
keeps loading against later ones, and a third party can write one without this repository.

This document covers the two Tier-1 drivers. The SPI itself is in
`libs/driver-sdk/include/otgate/driver/driver.hpp`, and the ABI contract in `abi.h`.

---

## What every driver must satisfy

There is one acceptance suite, `tests/contract/driver_contract.cpp`, and **no driver defines its own**. It
runs twice against each driver: linked, and loaded through `dlopen`. The second run is what makes the ABI
freeze worth anything — a mock passing the shim proves nothing about a driver that uses different types.

A driver also declares its capabilities, and the suite holds it to them. `browse` declared but not
implemented fails; `browse` honestly declared `false` makes the browse checks skip, which is the right
answer for Modbus and wrong for OPC UA.

---

## `opcua-client` — OPC UA

| | |
|---|---|
| Library | open62541 v1.4.x, MPL-2.0, fetched and statically linked |
| Capabilities | `browse` `subscribe` `poll` `write` `structuredTypes` |
| Not yet | `historyRead` (step 11, with `HistoryTransporter`), `discovery` (step 13, with `probe()`) |
| Endpoint | `opc.tcp://host:4840` |

### Addresses

The stored address is the **textual NodeId**, exactly as UaExpert and every vendor's documentation spell it:

```
ns=2;s=Plant.Line1.Temperature     string identifier
ns=3;i=1001                        numeric identifier
ns=4;g=09087e75-8e5e-499b-954f-f2a8624db28a    GUID
ns=5;b=TW9kYnVz                    opaque, base64
i=2258                             namespace 0 may be omitted
```

This string is what the model holds forever, so it is parsed and printed by one round-trip-tested pair in
`libs/opcua` rather than assembled ad hoc.

### Settings (`driver.*` properties on the `Datasource`)

| Setting | Meaning |
|---|---|
| `securityMode` | `none` \| `sign` \| `signandencrypt`. Default `none`. |
| `securityPolicy` | `Basic256Sha256`, `Basic256`, `Basic128Rsa15`, … The **short name is accepted** and expanded to the full `http://opcfoundation.org/UA/SecurityPolicy#…` URI; a full URI is passed through unchanged. |
| `certificate` / `privateKey` | Paths **on the Connector's filesystem**. Both or neither. |
| `trustList` | Path to the trusted server certificate. |
| `trustAnyServer` | `true` accepts any server certificate. For a commissioning visit, never a running plant. |
| `username` | Not a secret, so it lives in the model. |
| `credentialRef` | The **name** of a credential. See *Credentials* below. |
| `credentialsFile` | Overrides the Connector's `--credentials`. |

**If no certificate is configured for an encrypted mode, the driver generates an ephemeral self-signed one
and warns.** UA will not open an encrypted channel without a client certificate at all, and refusing here
meant encryption was impossible until somebody ran `openssl` by hand — which, faced with a deadline, is how a
plant ends up running unencrypted. The generated certificate gets the channel encrypted and the server
authenticated today. It is *not* a substitute for a configured pair: a server that authenticates its
**clients** by certificate will not recognise a new one after a restart.

Either way, `trustList` or `trustAnyServer` is still required. An encrypted channel to an unauthenticated
server is exactly what a man in the middle provides, so an empty trust list is refused rather than defaulted.

### Structured types

A UA `ServerStatus`, an alarm condition record, a vendor's custom struct — none decomposes into a scalar.
They travel as their **binary encoding**, carried as a `ByteString`. Nothing is lost: the value is
recoverable, archivable, and decodable by a later step without the archive having to be re-collected. What
the driver deliberately does not do is flatten a struct to a string or guess at a number, either of which
would put something meaningless on a trend.

### Threading

`service()` drives `UA_Client_run_iterate`, which is where open62541 delivers its callbacks. That is how the
SPI's one-thread-per-datasource contract is satisfied *by construction* rather than by marshalling. **The
driver must stay on `run_iterate`**; any use of open62541's async API would introduce a second thread and
break the contract silently.

---

## `modbus` — Modbus TCP and RTU

| | |
|---|---|
| Library | libmodbus 3.1.10, LGPL-2.1+, **dynamically** linked (see `licensing.md`) |
| Capabilities | `subscribe` `poll` `write` |
| Not, honestly | `browse`, `discovery` — Modbus cannot describe itself |
| Endpoint | `tcp://host:502` or `rtu:///dev/ttyUSB0` |

### Addresses

The canonical form carries the **width and the word order**, because a 32-bit value spans two registers and
without both the number read is silently wrong:

```
unit:<id>/<block>:<offset>[:<type>[:<order>]]

unit:1/holding:0:int16
unit:1/holding:20:float32:abcd
unit:1/holding:40:string:16
unit:1/coil:3
unit:2/input:100:uint32:cdab
```

- **block** — `coil` `discrete` `holding` `input` (aliases `do` `di` `hr` `ir`)
- **type** — `bit` `int16` `uint16` `int32` `uint32` `int64` `uint64` `float32` `float64` `string:<len>`
- **order** — `abcd` `badc` `cdab` `dcba`. Every one of these exists in the field.
- **offset is zero-based**, which is what the protocol actually sends.

Classic `4xxxx` addressing is **accepted on input and rewritten** to the canonical form, so what the model
holds is never ambiguous:

| Classic | Canonical |
|---|---|
| `1`–`9999` | `coil` |
| `10001`–`19999` | `discrete` |
| `30001`–`39999` | `input` |
| `40001`–`49999` | `holding` |

`40001` is holding register **zero**. That off-by-one lives in exactly one function
(`parseClassicAddress`), because a second copy of it is how a gateway reads the wrong register.

### Word order is the silent-corruption risk

A float read with the wrong word order returns **a plausible number, not an error**. `tests/unit/test_modbus.cpp`
asserts exact byte patterns for all four orders rather than round-tripping through our own encoder, which
would agree with itself while being wrong, and one test case exists purely to demonstrate that the wrong
order produces a finite, undetectable, incorrect value.

| Order | `0x01020304` on the wire |
|---|---|
| `abcd` | `R0=0x0102  R1=0x0304` |
| `badc` | `R0=0x0201  R1=0x0403` |
| `cdab` | `R0=0x0304  R1=0x0102` |
| `dcba` | `R0=0x0403  R1=0x0201` |

### The scan planner

Subscribing puts the scan loop **inside the driver**, which is the only place that can coalesce adjacent
registers into block reads. 100 consecutive registers become **one** request, not 100 — at a 5 ms round trip
that is 5 ms against half a second per scan, and on a 9600-baud RTU line it is one second against eight.

The planner sorts by `(unit, block, offset)` and merges in one forward pass, bounded by:

| Bound | Value | Why |
|---|---|---|
| Registers per read | 125 | Protocol limit |
| Bits per read | 2000 | Protocol limit |
| Registers per write | 123 | Protocol limit |
| Bits per write | 1968 | Protocol limit |
| `maxGap` | 8 registers, configurable | Reading across a small hole is cheaper than two requests; across a large one it wastes the link |

The claim is measured on the wire, not asserted about the data structure:
`tests/contract/modbus_contract.cpp` counts the frames a real slave answered.

### Settings

| Setting | Meaning |
|---|---|
| `baud` `parity` `dataBits` `stopBits` | RTU only. Defaults 19200 8E1. |
| `maxGap` | Planner gap threshold, in registers. |

### What discovery can and cannot do

Modbus has **no self-description**. Discovery (step 13) can find *that* a device exists at `10.0.4.17:502`
and probe which register ranges respond. It cannot know what a register *means*. The answer is a device
profile library plus a one-time mapping UI, which is step 13's work — and this limitation is documented
rather than papered over, because implying full auto-discovery everywhere would be a lie an engineer
discovers on site.

---

## Credentials never travel in the model

Driver settings live in MongoDB and cross the Core↔Connector link, and **that link is plaintext until step
18**. A plant password put in a setting would be written to the database in clear and sent over the wire in
clear.

So the model carries a *reference*, never a secret:

```
driver.username      = operator            # not a secret, fine in the model
driver.credentialRef = plant-ua            # a NAME
```

and the Connector resolves it locally:

```sh
otgate-connector --id conn-1 --credentials /etc/otgate/credentials.conf
```

```
# /etc/otgate/credentials.conf   — mode 0600
plant-ua=correct-horse-battery-staple
```

Or, where a file is inconvenient, from the environment: `OTGATE_CREDENTIAL_plant-ua`.

The secret never enters MongoDB, never crosses the link, and never appears in a log line — the error for a
missing credentials file names the *reference*, and a test asserts the message does not contain the secret.
`.gitignore` excludes `*.pem`, `*.key`, `*.p12`, `/pki/` so a test certificate cannot be committed by
accident.

Step 7 replaces the file with inmation's `StoredCredential` object. **The reference spelling does not
change**, so nothing configured now has to be re-authored.

---

## Writing a driver

1. Subclass `DriverBase` (`libs/driver-sdk`), which handles state transitions and the capability table.
2. `OTGATE_DRIVER_EXPORT(MyDriver)` emits the C shim. No driver author writes the ABI by hand.
3. Build it with `otgate_add_driver(ID my-protocol …)`.
4. Add a `<protocol>_contract.cpp` providing a `DriverHarness`: a config, a way to make values change, a
   writable node, a read-only node, and a browse root. Run `allChecks()` against your driver both linked and
   `dlopen`'d.
5. Declare only what you implement.

The contract suite is the bar. If it passes, the Core, the Connector, the archive and the northbound server
all work with your protocol without any of them knowing its name.

---

## Testing against real servers, in-process

Neither Tier-1 driver is tested against a mock:

- **Modbus** — libmodbus's own server API (`modbus_mapping_new` / `modbus_tcp_listen` / `modbus_receive` /
  `modbus_reply`) running a slave on an ephemeral loopback port, in the test process.
- **OPC UA** — an `UA_Server` from the open62541 already depended on. Being the OPC Foundation's reference
  implementation, this is a *stronger* claim than a third-party simulator: if the driver and the reference
  server disagree, the driver is wrong.

No Docker, no compose file, no downloaded binary — the suites run anywhere the unit tests do.
`tests/integration/test_tier1_drivers.cpp` then carries a value from a real holding register and a real UA
node all the way to the archive, and a northbound write back to both.

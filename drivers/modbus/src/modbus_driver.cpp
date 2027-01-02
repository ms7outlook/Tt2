#include "otgate/drivers/modbus_driver.hpp"

#include <modbus/modbus.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "otgate/drivers/modbus_codec.hpp"

namespace otgate::drivers::modbus {
namespace {

using driver::ConnectionState;
using driver::NodeRef;

constexpr std::string_view kDriverId = "modbus";

/// Map a libmodbus failure onto a UA status code.
///
/// The distinction matters operationally and is thrown away by a generic
/// "read failed": EMBXILADD means the address does not exist on this device
/// (a configuration error, permanent, worth alarming), ETIMEDOUT means the
/// device did not answer (transient, worth retrying), and ECONNRESET means the
/// link died (reconnect). A driver that collapsed these would make an operator
/// chase a network fault that was really a typo in an address.
[[nodiscard]] StatusCode codeFromErrno(int error) noexcept {
    switch (error) {
        case EMBXILFUN:  // illegal function
            return StatusCode::BadNotSupported;
        case EMBXILADD:  // illegal data address
            return StatusCode::BadNodeIdUnknown;
        case EMBXILVAL:  // illegal data value
            return StatusCode::BadOutOfRange;
        case EMBXSFAIL:  // slave device failure
        case EMBXSBUSY:
            return StatusCode::BadDeviceFailure;
        case EMBXGPATH:  // gateway path unavailable
        case EMBXGTAR:   // gateway target device failed to respond
            return StatusCode::BadNoCommunication;
        case ETIMEDOUT:
            return StatusCode::BadTimeout;
        case ECONNRESET:
        case EPIPE:
        case ENOTCONN:
            return StatusCode::BadConnectionClosed;
        default:
            return StatusCode::BadCommunicationError;
    }
}

[[nodiscard]] Status statusFromErrno(int error, const std::string& what) {
    return Status{codeFromErrno(error),
                  std::string{kDriverId} + ": " + what + ": " + modbus_strerror(error)};
}

/// A quality for a value that could not be read.
///
/// Never Good, and never silently omitted: the contract requires one VQT per
/// requested node in request order, because a shifted result array puts one
/// tag's value onto another tag, which no downstream check can detect.
[[nodiscard]] VQT badValue(StatusCode code, const Timestamp& at) {
    VQT out;
    out.quality = code;
    out.sourceTime = at;
    out.serverTime = at;
    return out;
}

[[nodiscard]] Timestamp nowTimestamp() {
    return Timestamp{std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch())};
}

}  // namespace

// ---------------------------------------------------------------------------

struct ModbusDriver::Impl {
    modbus_t* ctx{nullptr};

    /// The unit id libmodbus is currently addressed to. Setting it is a
    /// per-request operation on one shared context, so it is tracked to avoid
    /// an ioctl per read when every tag is on the same unit - which is the
    /// common case.
    int currentUnit{-1};

    std::chrono::milliseconds timeout{std::chrono::seconds{3}};
    ScanPlanOptions planOptions;

    /// The subscription. Parallel vectors rather than a vector of structs
    /// because the plan's `members` index into them and the callback wants
    /// contiguous NodeRefs.
    std::vector<NodeRef> nodes;
    std::vector<Address> addresses;
    std::vector<ScanBlock> plan;
    driver::DataCallback callback;
    driver::SubscribeOptions options;

    /// Per-block next-due time, parallel to `plan`.
    std::vector<std::chrono::steady_clock::time_point> dueAt;

    /// Last value per node index, so a deadband can suppress an unchanged
    /// sample. Absent until the first successful read.
    std::vector<std::optional<Variant>> lastValue;

    bool reportedInitial{false};

    mutable std::mutex statsMutex;
    ModbusStats stats;

    void bumpStats(const std::function<void(ModbusStats&)>& apply) {
        const std::lock_guard lock{statsMutex};
        apply(stats);
    }

    /// Point libmodbus at a unit id, if it is not already there.
    [[nodiscard]] Status useUnit(std::uint8_t unit) {
        if (currentUnit == static_cast<int>(unit)) {
            return Status::ok();
        }
        if (modbus_set_slave(ctx, static_cast<int>(unit)) == -1) {
            return statusFromErrno(errno, "selecting unit " + std::to_string(unit));
        }
        currentUnit = static_cast<int>(unit);
        return Status::ok();
    }

    void closeContext() {
        if (ctx != nullptr) {
            modbus_close(ctx);
            modbus_free(ctx);
            ctx = nullptr;
        }
        currentUnit = -1;
    }

    void clearSubscription() {
        nodes.clear();
        addresses.clear();
        plan.clear();
        dueAt.clear();
        lastValue.clear();
        callback = nullptr;
        reportedInitial = false;
    }

    /// Read one block from the device into `registers` or `bits`.
    [[nodiscard]] Status readBlock(const ScanBlock& block,
                                   std::vector<std::uint16_t>& registers,
                                   std::vector<std::uint8_t>& bits) {
        if (const auto selected = useUnit(block.unit); !selected) {
            return selected;
        }

        const std::string where = "reading " + std::to_string(block.count) + " from " +
                                  std::string{blockName(block.block)} + ":" +
                                  std::to_string(block.start) + " on unit " +
                                  std::to_string(block.unit);

        int read = -1;
        if (blockIsBits(block.block)) {
            bits.assign(block.count, 0);
            read = block.block == Block::Coil
                       ? modbus_read_bits(ctx, block.start, block.count, bits.data())
                       : modbus_read_input_bits(ctx, block.start, block.count,
                                                bits.data());
        } else {
            registers.assign(block.count, 0);
            read = block.block == Block::Holding
                       ? modbus_read_registers(ctx, block.start, block.count,
                                               registers.data())
                       : modbus_read_input_registers(ctx, block.start, block.count,
                                                     registers.data());
        }

        if (read == -1) {
            return statusFromErrno(errno, where);
        }
        if (read != static_cast<int>(block.count)) {
            // A short read is not a partial success to be decoded: the
            // registers past `read` hold whatever was in the buffer, and
            // decoding them would publish invented values as Good.
            return Status{StatusCode::BadCommunicationError,
                          std::string{kDriverId} + ": " + where + ": device returned " +
                              std::to_string(read) + " of " +
                              std::to_string(block.count)};
        }

        bumpStats([&](ModbusStats& s) {
            ++s.blockReads;
            s.registersRead += block.count;
        });
        return Status::ok();
    }

    /// Decode one block's reply onto its member tags and hand them to the
    /// callback.
    void publishBlock(const ScanBlock& block, std::span<const std::uint16_t> registers,
                      std::span<const std::uint8_t> bits, const Status& blockStatus) {
        if (!callback) {
            return;
        }

        std::vector<NodeRef> refs;
        std::vector<VQT> values;
        refs.reserve(block.members.size());
        values.reserve(block.members.size());

        const Timestamp at = nowTimestamp();

        for (const std::size_t index : block.members) {
            const Address& address = addresses[index];

            if (!blockStatus) {
                refs.push_back(nodes[index]);
                values.push_back(badValue(blockStatus.code(), at));
                continue;
            }

            Result<Variant> decoded = [&]() -> Result<Variant> {
                const std::uint16_t within = block.offsetWithin(address);
                if (blockIsBits(address.block)) {
                    if (within >= bits.size()) {
                        return Status{StatusCode::BadInternalError,
                                      "modbus: bit outside its own block"};
                    }
                    return decodeBit(address, bits[within] != 0);
                }
                if (static_cast<std::size_t>(within) + address.registerCount() >
                    registers.size()) {
                    return Status{StatusCode::BadInternalError,
                                  "modbus: value outside its own block"};
                }
                return decodeRegisters(
                    address, registers.subspan(within, address.registerCount()));
            }();

            if (!decoded) {
                refs.push_back(nodes[index]);
                values.push_back(badValue(decoded.code(), at));
                continue;
            }

            // Absolute deadband, applied against the last value PUBLISHED.
            //
            // Against the last published value rather than the last read one,
            // for the same reason step 5's archive deadband does: comparing
            // consecutive reads lets a slow drift cross any threshold
            // unreported, one sub-threshold step at a time.
            if (options.deadbandAbsolute > 0.0 && lastValue[index].has_value()) {
                if (!decoded->exceedsDeadband(*lastValue[index],
                                              Variant::DeadbandMode::Absolute,
                                              options.deadbandAbsolute)) {
                    continue;
                }
            }

            lastValue[index] = *decoded;

            VQT sample;
            sample.value = std::move(*decoded);
            sample.quality = StatusCode::Good;
            sample.sourceTime = at;
            sample.serverTime = at;
            refs.push_back(nodes[index]);
            values.push_back(std::move(sample));
        }

        if (refs.empty()) {
            return;
        }
        bumpStats([&](ModbusStats& s) { s.tagsPublished += refs.size(); });
        callback(refs, values);
    }
};

// ---------------------------------------------------------------------------

ModbusDriver::ModbusDriver()
    : DriverBase(driver::DriverInfo{
          std::string{kDriverId}, "Modbus TCP/RTU", "1.0.0",
          driver::DriverCapabilities{
              /*browse=*/false,  // Modbus cannot describe itself. See the header.
              /*subscribe=*/true, /*poll=*/true, /*write=*/true,
              /*historyRead=*/false, /*discovery=*/false,
              /*structuredTypes=*/false}}),
      impl_(std::make_unique<Impl>()) {}

ModbusDriver::~ModbusDriver() {
    // Not through disconnect(): a destructor must not depend on a virtual call
    // or on the state machine being in any particular place.
    impl_->closeContext();
}

// ---------------------------------------------------------------------------

Status ModbusDriver::connect(const driver::ConnectionConfig& config) {
    // Idempotent, as the SPI requires: the Connector re-applies a configuration
    // whose endpoint did not change, and tearing down a working session there
    // would drop every value for one scan period.
    if (state() == ConnectionState::Connected) {
        return Status::ok();
    }

    impl_->closeContext();
    setState(ConnectionState::Connecting);

    const std::string endpoint = config.endpoint;
    impl_->timeout = config.timeout;

    // Scan tuning, read before connecting so a bad value fails fast rather than
    // after a socket is open.
    const auto gap = config.intSetting("maxGap", 8);
    if (!gap) {
        setState(ConnectionState::Faulted, gap.status());
        return gap.status();
    }
    const auto maxRegisters = config.intSetting("maxBlockRegisters",
                                                kMaxRegistersPerRead);
    if (!maxRegisters) {
        setState(ConnectionState::Faulted, maxRegisters.status());
        return maxRegisters.status();
    }
    impl_->planOptions.maxGap = static_cast<std::uint16_t>(
        std::clamp<std::int64_t>(*gap, 0, 2000));
    impl_->planOptions.maxBlockRegisters = static_cast<std::uint16_t>(
        std::clamp<std::int64_t>(*maxRegisters, 1, kMaxRegistersPerRead));

    if (endpoint.starts_with("rtu://")) {
        // RTU: a serial line. The defaults are the most common industrial
        // settings (19200 8E1), which is what almost every PLC ships with -
        // but they are settings rather than assumptions, because a wrong parity
        // produces framing errors that look like a dead device.
        const std::string device = endpoint.substr(std::string_view{"rtu://"}.size());
        if (device.empty()) {
            const Status bad{StatusCode::BadConfigurationError,
                             "modbus: rtu:// needs a device path, e.g. "
                             "rtu:///dev/ttyUSB0"};
            setState(ConnectionState::Faulted, bad);
            return bad;
        }
        const auto baud = config.intSetting("baud", 19200);
        if (!baud) {
            setState(ConnectionState::Faulted, baud.status());
            return baud.status();
        }
        const auto dataBits = config.intSetting("dataBits", 8);
        if (!dataBits) {
            setState(ConnectionState::Faulted, dataBits.status());
            return dataBits.status();
        }
        const auto stopBits = config.intSetting("stopBits", 1);
        if (!stopBits) {
            setState(ConnectionState::Faulted, stopBits.status());
            return stopBits.status();
        }
        const std::string parity = config.settingOr("parity", "E");
        if (parity.size() != 1 || (parity != "N" && parity != "E" && parity != "O")) {
            const Status bad{StatusCode::BadConfigurationError,
                             "modbus: parity must be N, E or O, got '" + parity + "'"};
            setState(ConnectionState::Faulted, bad);
            return bad;
        }
        impl_->ctx = modbus_new_rtu(device.c_str(), static_cast<int>(*baud), parity[0],
                                    static_cast<int>(*dataBits),
                                    static_cast<int>(*stopBits));
    } else {
        // TCP. The scheme is optional so that a bare "host:port" works, which
        // is what an operator types.
        std::string hostPort = endpoint;
        if (hostPort.starts_with("tcp://")) {
            hostPort = hostPort.substr(std::string_view{"tcp://"}.size());
        }
        std::string host = hostPort;
        int port = 502;
        if (const auto colon = hostPort.rfind(':'); colon != std::string::npos) {
            host = hostPort.substr(0, colon);
            const std::string portText = hostPort.substr(colon + 1);
            char* end = nullptr;
            const long parsed = std::strtol(portText.c_str(), &end, 10);
            if (end == nullptr || *end != '\0' || parsed <= 0 || parsed > 65535) {
                const Status bad{StatusCode::BadConfigurationError,
                                 "modbus: '" + portText + "' is not a port number in '" +
                                     endpoint + "'"};
                setState(ConnectionState::Faulted, bad);
                return bad;
            }
            port = static_cast<int>(parsed);
        }
        if (host.empty()) {
            const Status bad{StatusCode::BadConfigurationError,
                             "modbus: no host in endpoint '" + endpoint + "'"};
            setState(ConnectionState::Faulted, bad);
            return bad;
        }
        impl_->ctx = modbus_new_tcp(host.c_str(), port);
    }

    if (impl_->ctx == nullptr) {
        const auto bad = statusFromErrno(errno, "creating the context for '" +
                                                    endpoint + "'");
        setState(ConnectionState::Faulted, bad);
        return bad;
    }

    const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(
        impl_->timeout);
    modbus_set_response_timeout(impl_->ctx,
                                static_cast<std::uint32_t>(micros.count() / 1'000'000),
                                static_cast<std::uint32_t>(micros.count() % 1'000'000));

    if (modbus_connect(impl_->ctx) == -1) {
        const auto bad = statusFromErrno(errno, "connecting to '" + endpoint + "'");
        impl_->closeContext();
        setState(ConnectionState::Faulted, bad);
        return bad;
    }

    setState(ConnectionState::Connected);
    return Status::ok();
}

Status ModbusDriver::disconnect() {
    // Must succeed from any state including Faulted: this is the cleanup path,
    // and refusing to close a broken driver leaks the socket it is broken on.
    impl_->closeContext();
    impl_->clearSubscription();
    setState(ConnectionState::Disconnected);
    return Status::ok();
}

// ---------------------------------------------------------------------------

Result<std::vector<VQT>> ModbusDriver::read(std::span<const driver::NodeRef> nodes) {
    if (const auto ready = requireConnected(); !ready) {
        return ready;
    }
    if (nodes.empty()) {
        // Reading nothing succeeds with nothing: the Connector calls read()
        // with whatever was configured, which can legitimately be an empty set.
        return std::vector<VQT>{};
    }

    // Parse first, so a bad address costs a slot rather than the whole call.
    std::vector<std::optional<Address>> parsed;
    std::vector<Address> valid;
    std::vector<std::size_t> validIndex;
    parsed.reserve(nodes.size());
    for (const auto& node : nodes) {
        auto address = parseAddress(node.address);
        if (address) {
            validIndex.push_back(parsed.size());
            valid.push_back(*address);
            parsed.push_back(*address);
        } else {
            parsed.emplace_back(std::nullopt);
        }
    }

    const Timestamp at = nowTimestamp();
    std::vector<VQT> out(nodes.size(),
                         badValue(StatusCode::BadNodeIdUnknown, at));

    const auto blocks = planScan(valid, impl_->planOptions);
    std::vector<std::uint16_t> registers;
    std::vector<std::uint8_t> bits;

    for (const auto& block : blocks) {
        const auto readStatus = impl_->readBlock(block, registers, bits);
        if (!readStatus) {
            impl_->bumpStats([](ModbusStats& s) { ++s.readErrors; });
            if (readStatus.code() == StatusCode::BadConnectionClosed) {
                setState(ConnectionState::Reconnecting, readStatus);
            }
        }
        for (const std::size_t member : block.members) {
            const std::size_t slot = validIndex[member];
            const Address& address = valid[member];
            if (!readStatus) {
                out[slot] = badValue(readStatus.code(), at);
                continue;
            }
            const std::uint16_t within = block.offsetWithin(address);
            auto decoded =
                blockIsBits(address.block)
                    ? decodeBit(address, bits[within] != 0)
                    : decodeRegisters(address, std::span<const std::uint16_t>{registers}
                                                   .subspan(within,
                                                            address.registerCount()));
            if (!decoded) {
                out[slot] = badValue(decoded.code(), at);
                continue;
            }
            VQT sample;
            sample.value = std::move(*decoded);
            sample.quality = StatusCode::Good;
            sample.sourceTime = at;
            sample.serverTime = at;
            out[slot] = std::move(sample);
        }
    }

    return out;
}

// ---------------------------------------------------------------------------

Result<std::vector<Status>> ModbusDriver::write(
    std::span<const driver::WriteRequest> requests) {
    if (const auto ready = requireConnected(); !ready) {
        return ready;
    }
    if (requests.empty()) {
        return std::vector<Status>{};
    }

    // One status per request, in order. A batch of four setpoints where one
    // register is read-only must say WHICH one, so a partial failure is
    // preserved rather than collapsed.
    std::vector<Status> out(requests.size(),
                            Status{StatusCode::BadInternalError,
                                   "modbus: write not attempted"});

    for (std::size_t i = 0; i < requests.size(); ++i) {
        const auto& request = requests[i];
        const auto address = parseAddress(request.node.address);
        if (!address) {
            out[i] = address.status();
            continue;
        }
        if (!blockIsWritable(address->block)) {
            // There is no function code that writes a discrete input or an
            // input register. Sending one anyway would be ignored or faulted by
            // the device; refusing here names the real reason.
            out[i] = Status{StatusCode::BadNotWritable,
                            std::string{kDriverId} + ": " +
                                std::string{blockName(address->block)} +
                                " is read-only in the protocol (" +
                                address->toString() + ")"};
            continue;
        }
        if (const auto selected = impl_->useUnit(address->unit); !selected) {
            out[i] = selected;
            continue;
        }

        if (blockIsBits(address->block)) {
            const auto bit = encodeBit(*address, request.value);
            if (!bit) {
                out[i] = bit.status();
                continue;
            }
            if (modbus_write_bit(impl_->ctx, address->offset,
                                 *bit ? TRUE : FALSE) == -1) {
                out[i] = statusFromErrno(errno, "writing " + address->toString());
                continue;
            }
        } else {
            const auto registers = encodeRegisters(*address, request.value);
            if (!registers) {
                out[i] = registers.status();
                continue;
            }
            const int written =
                registers->size() == 1
                    ? modbus_write_register(impl_->ctx, address->offset,
                                            registers->front())
                    : modbus_write_registers(impl_->ctx, address->offset,
                                             static_cast<int>(registers->size()),
                                             registers->data());
            if (written == -1) {
                out[i] = statusFromErrno(errno, "writing " + address->toString());
                continue;
            }
        }

        impl_->bumpStats([](ModbusStats& s) { ++s.writes; });
        out[i] = Status::ok();
    }

    return out;
}

// ---------------------------------------------------------------------------

Status ModbusDriver::subscribe(std::span<const driver::NodeRef> nodes,
                               const driver::SubscribeOptions& options,
                               driver::DataCallback callback) {
    if (const auto ready = requireConnected(); !ready) {
        return ready;
    }

    // Replaces the previous node set rather than unioning with it: the
    // Connector re-subscribes wholesale when a configuration changes, and a
    // driver that accumulated would keep scanning tags the operator deleted -
    // and keep the device busy doing it.
    impl_->clearSubscription();

    if (nodes.empty()) {
        impl_->callback = std::move(callback);
        impl_->options = options;
        return Status::ok();
    }

    impl_->nodes.assign(nodes.begin(), nodes.end());
    impl_->addresses.reserve(nodes.size());
    for (const auto& node : nodes) {
        auto address = parseAddress(node.address);
        if (!address) {
            // All-or-nothing: a subscription that silently dropped one bad
            // address would leave a tag permanently and invisibly dead, which
            // is harder to diagnose than a refused subscription naming it.
            impl_->clearSubscription();
            return address.status();
        }
        impl_->addresses.push_back(*address);
    }

    impl_->plan = planScan(impl_->addresses, impl_->planOptions);
    impl_->dueAt.assign(impl_->plan.size(), std::chrono::steady_clock::now());
    impl_->lastValue.assign(nodes.size(), std::nullopt);
    impl_->callback = std::move(callback);
    impl_->options = options;

    // The initial value is delivered HERE, synchronously, not left to the first
    // service() call.
    //
    // The contract requires it and the contract is right: without it a newly
    // started Connector shows every tag as having no value until it next
    // changes, which on a stable process is hours. A temperature that has been
    // 20.5 all week is not missing data.
    //
    // This runs on the datasource thread - subscribe() is called on it - so the
    // blocking read is no different from the ones service() issues.
    impl_->reportedInitial = !options.reportInitialValue;
    if (options.reportInitialValue) {
        std::vector<std::uint16_t> registers;
        std::vector<std::uint8_t> bits;
        for (std::size_t i = 0; i < impl_->plan.size(); ++i) {
            const ScanBlock& block = impl_->plan[i];
            const auto readStatus = impl_->readBlock(block, registers, bits);
            if (!readStatus) {
                impl_->bumpStats([](ModbusStats& s) { ++s.readErrors; });
            }
            // Published even on failure: a tag that cannot be read has a
            // quality, and reporting Bad is how the operator learns that now
            // rather than at the first scan.
            impl_->publishBlock(block, registers, bits, readStatus);
            impl_->dueAt[i] =
                std::chrono::steady_clock::now() + impl_->options.publishingInterval;
        }
        impl_->reportedInitial = true;
    }

    return Status::ok();
}

Status ModbusDriver::unsubscribeAll() {
    // Idempotent and safe with no subscription: a callback firing into a
    // destroyed Connector worker is a use-after-free, so this is not a nicety.
    impl_->clearSubscription();
    return Status::ok();
}

// ---------------------------------------------------------------------------

Status ModbusDriver::service(std::chrono::milliseconds budget) {
    // Safe in every state: the host calls this unconditionally on every worker
    // iteration, including before the first connect and after a disconnect.
    if (state() != ConnectionState::Connected || impl_->plan.empty() ||
        !impl_->callback) {
        return Status::ok();
    }

    const auto started = std::chrono::steady_clock::now();
    const auto deadline = started + budget;

    std::vector<std::uint16_t> registers;
    std::vector<std::uint8_t> bits;
    Status worst = Status::ok();

    for (std::size_t i = 0; i < impl_->plan.size(); ++i) {
        // The budget is a promise to the host, not a suggestion. Blocking past
        // it delays this datasource's writes and its own reconnect; blocking
        // indefinitely wedges the worker, which no timeout above can rescue.
        // A block that does not fit is simply next in line.
        if (std::chrono::steady_clock::now() >= deadline) {
            break;
        }
        if (std::chrono::steady_clock::now() < impl_->dueAt[i]) {
            continue;
        }

        const ScanBlock& block = impl_->plan[i];
        const auto readStatus = impl_->readBlock(block, registers, bits);
        if (!readStatus) {
            impl_->bumpStats([](ModbusStats& s) { ++s.readErrors; });
            worst = readStatus;
            if (readStatus.code() == StatusCode::BadConnectionClosed ||
                readStatus.code() == StatusCode::BadNotConnected) {
                setState(ConnectionState::Reconnecting, readStatus);
            }
        }

        impl_->publishBlock(block, registers, bits, readStatus);
        impl_->dueAt[i] = std::chrono::steady_clock::now() + impl_->options.publishingInterval;
    }

    impl_->reportedInitial = true;
    // A failed scan is reported through the values' quality, which the Connector
    // forwards, so the return here is Good unless nothing could be done at all.
    // Returning Bad would make the Connector log once per iteration for a fault
    // the archive already records per tag.
    static_cast<void>(worst);
    return Status::ok();
}

// ---------------------------------------------------------------------------

ModbusStats ModbusDriver::stats() const {
    const std::lock_guard lock{impl_->statsMutex};
    return impl_->stats;
}

std::vector<ScanBlock> ModbusDriver::currentPlan() const { return impl_->plan; }

}  // namespace otgate::drivers::modbus

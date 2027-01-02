// A real Modbus TCP slave, in the test process.
//
// Not a mock. This is libmodbus's own server API - `modbus_mapping_new`,
// `modbus_tcp_listen`, `modbus_receive`, `modbus_reply` - answering real Modbus
// frames on a real loopback socket. The driver under test goes through its
// actual socket, its actual framing and its actual function codes, so what the
// contract suite proves is what a PLC will see.
//
// That is also what gives the contract's `advance` something real to do: poking
// a register here is exactly the "second client changes a value" case the step-4
// harness documented in advance of either driver existing.
//
// It runs on its own thread because `modbus_receive` blocks. That thread is the
// only one touching the server's libmodbus context; the test thread reaches the
// register file under a mutex, because `advance` is called from the test while
// the server thread may be replying.

#ifndef OTGATE_TESTS_MODBUS_SERVER_HPP
#define OTGATE_TESTS_MODBUS_SERVER_HPP

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

struct _modbus;
using modbus_t = _modbus;
struct _modbus_mapping_t;
using modbus_mapping_t = _modbus_mapping_t;

namespace otgate::test {

/// A Modbus TCP slave on an ephemeral loopback port.
class ModbusTestServer {
public:
    /// How much address space the slave serves. Large enough for the scan
    /// planner's 125-register block tests, small enough to allocate freely.
    static constexpr int kCoils = 256;
    static constexpr int kDiscreteInputs = 256;
    static constexpr int kHoldingRegisters = 512;
    static constexpr int kInputRegisters = 512;

    ModbusTestServer();
    ~ModbusTestServer();

    ModbusTestServer(const ModbusTestServer&) = delete;
    ModbusTestServer& operator=(const ModbusTestServer&) = delete;
    ModbusTestServer(ModbusTestServer&&) = delete;
    ModbusTestServer& operator=(ModbusTestServer&&) = delete;

    /// Start listening and serving. Returns false if the socket could not be
    /// bound, which a test should treat as a failure rather than skip - a bound
    /// loopback port is not an environmental luxury.
    [[nodiscard]] bool start();
    void stop();

    /// `tcp://127.0.0.1:<port>`, ready for ConnectionConfig::endpoint.
    [[nodiscard]] std::string endpoint() const;
    [[nodiscard]] int port() const noexcept { return port_; }

    /// Read and write the register file from the test thread. Under a mutex,
    /// because the server thread may be in modbus_reply touching the same
    /// arrays.
    void setHolding(int offset, std::uint16_t value);
    [[nodiscard]] std::uint16_t holding(int offset) const;
    void setInputRegister(int offset, std::uint16_t value);
    void setCoil(int offset, bool value);
    [[nodiscard]] bool coil(int offset) const;
    void setDiscreteInput(int offset, bool value);

    /// How many requests the slave has answered. Lets a test assert that 100
    /// consecutive registers really did arrive as ONE request rather than
    /// inferring it from timing.
    [[nodiscard]] std::uint64_t requestsServed() const noexcept {
        return requestsServed_.load();
    }

private:
    void serve();

    modbus_t* context_{nullptr};
    modbus_mapping_t* mapping_{nullptr};
    int listenSocket_{-1};
    int port_{0};

    std::thread worker_;
    std::atomic<bool> running_{false};
    std::atomic<std::uint64_t> requestsServed_{0};

    /// Guards `mapping_`'s arrays between the test thread and the server
    /// thread.
    mutable std::mutex mappingMutex_;
};

}  // namespace otgate::test

#endif  // OTGATE_TESTS_MODBUS_SERVER_HPP

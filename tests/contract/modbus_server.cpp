#include "modbus_server.hpp"

#include <modbus/modbus-tcp.h>
#include <modbus/modbus.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstring>
#include <string>

namespace otgate::test {
namespace {

/// Ask the kernel which port it actually bound, since the server is created on
/// port 0. Hard-coding 502 would need root and would collide with a parallel
/// ctest run; asking means any number of these can run at once.
[[nodiscard]] int boundPort(int socketFd) {
    sockaddr_in address{};
    socklen_t length = sizeof(address);
    if (::getsockname(socketFd, reinterpret_cast<sockaddr*>(&address), &length) != 0) {
        return 0;
    }
    return ntohs(address.sin_port);
}

}  // namespace

ModbusTestServer::ModbusTestServer() = default;

ModbusTestServer::~ModbusTestServer() { stop(); }

bool ModbusTestServer::start() {
    // Port 0 lets the kernel choose, so parallel tests never collide.
    context_ = modbus_new_tcp("127.0.0.1", 0);
    if (context_ == nullptr) {
        return false;
    }

    mapping_ = modbus_mapping_new(kCoils, kDiscreteInputs, kHoldingRegisters,
                                  kInputRegisters);
    if (mapping_ == nullptr) {
        modbus_free(context_);
        context_ = nullptr;
        return false;
    }

    listenSocket_ = modbus_tcp_listen(context_, 1);
    if (listenSocket_ == -1) {
        modbus_mapping_free(mapping_);
        mapping_ = nullptr;
        modbus_free(context_);
        context_ = nullptr;
        return false;
    }

    port_ = boundPort(listenSocket_);
    if (port_ == 0) {
        stop();
        return false;
    }

    running_.store(true);
    worker_ = std::thread{[this] { serve(); }};
    return true;
}

void ModbusTestServer::stop() {
    running_.store(false);

    // Closing the listening socket is what unblocks an accept; the serve loop
    // then sees running_ == false and returns. Without this the thread would
    // sit in accept() until the process ended, and a test binary that will not
    // exit is worse than one that fails.
    if (listenSocket_ != -1) {
        ::shutdown(listenSocket_, SHUT_RDWR);
        ::close(listenSocket_);
        listenSocket_ = -1;
    }

    if (worker_.joinable()) {
        worker_.join();
    }

    if (mapping_ != nullptr) {
        modbus_mapping_free(mapping_);
        mapping_ = nullptr;
    }
    if (context_ != nullptr) {
        modbus_close(context_);
        modbus_free(context_);
        context_ = nullptr;
    }
}

std::string ModbusTestServer::endpoint() const {
    return "tcp://127.0.0.1:" + std::to_string(port_);
}

void ModbusTestServer::serve() {
    std::array<std::uint8_t, MODBUS_TCP_MAX_ADU_LENGTH> request{};

    while (running_.load()) {
        int clientSocket = -1;
        if (modbus_tcp_accept(context_, &listenSocket_) == -1) {
            // Either the listener was closed by stop(), or the accept failed.
            // Both mean this loop is finished - retrying on a closed listener
            // would spin.
            break;
        }
        clientSocket = modbus_get_socket(context_);

        // One connection at a time is enough: a Connector opens one socket per
        // datasource, which is exactly what the driver under test does.
        while (running_.load()) {
            const int received = modbus_receive(context_, request.data());
            if (received == -1) {
                break;  // the client went away, or the socket was closed
            }
            if (received == 0) {
                continue;  // a frame for another unit id; nothing to answer
            }

            {
                // modbus_reply reads and writes the mapping arrays, and the
                // test thread reaches them through the setters below.
                const std::lock_guard lock{mappingMutex_};
                if (modbus_reply(context_, request.data(), received, mapping_) == -1) {
                    break;
                }
            }
            requestsServed_.fetch_add(1);
        }

        if (clientSocket != -1) {
            ::close(clientSocket);
        }
    }
}

// ---------------------------------------------------------------------------

void ModbusTestServer::setHolding(int offset, std::uint16_t value) {
    const std::lock_guard lock{mappingMutex_};
    if (mapping_ != nullptr && offset >= 0 && offset < mapping_->nb_registers) {
        mapping_->tab_registers[offset] = value;
    }
}

std::uint16_t ModbusTestServer::holding(int offset) const {
    const std::lock_guard lock{mappingMutex_};
    if (mapping_ != nullptr && offset >= 0 && offset < mapping_->nb_registers) {
        return mapping_->tab_registers[offset];
    }
    return 0;
}

void ModbusTestServer::setInputRegister(int offset, std::uint16_t value) {
    const std::lock_guard lock{mappingMutex_};
    if (mapping_ != nullptr && offset >= 0 && offset < mapping_->nb_input_registers) {
        mapping_->tab_input_registers[offset] = value;
    }
}

void ModbusTestServer::setCoil(int offset, bool value) {
    const std::lock_guard lock{mappingMutex_};
    if (mapping_ != nullptr && offset >= 0 && offset < mapping_->nb_bits) {
        mapping_->tab_bits[offset] = value ? 1 : 0;
    }
}

bool ModbusTestServer::coil(int offset) const {
    const std::lock_guard lock{mappingMutex_};
    if (mapping_ != nullptr && offset >= 0 && offset < mapping_->nb_bits) {
        return mapping_->tab_bits[offset] != 0;
    }
    return false;
}

void ModbusTestServer::setDiscreteInput(int offset, bool value) {
    const std::lock_guard lock{mappingMutex_};
    if (mapping_ != nullptr && offset >= 0 && offset < mapping_->nb_input_bits) {
        mapping_->tab_input_bits[offset] = value ? 1 : 0;
    }
}

}  // namespace otgate::test

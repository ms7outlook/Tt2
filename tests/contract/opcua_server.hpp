// A real OPC UA server, in the test process.
//
// This is open62541's own `UA_Server` - the same library the driver under test
// uses as a client, and the OPC Foundation's reference implementation. Running
// the client against it is a STRONGER claim than a third-party simulator would
// give, and it needs no Docker, no compose and no downloaded binary.
//
// The node set is deliberately shaped to exercise the contract rather than to
// look realistic:
//
//   /Objects/Plant/Line1/Temperature    Double,  writable   - the write target
//   /Objects/Plant/Line1/Pressure       Float,   writable
//   /Objects/Plant/Line1/Running        Boolean, writable
//   /Objects/Plant/Line1/Counter        Int32,   READ-ONLY  - the refusal case
//   /Objects/Plant/Line1/BatchId        String,  writable
//   /Objects/Plant/Line2/...            a second folder, so browse has depth
//   /Objects/Plant/Samples              Double[], so arrays are covered
//
// Counter is read-only because the contract needs a node that EXISTS and must
// refuse a write - and a UA server enforcing its own AccessLevel is a real
// refusal from a real server, not a flag the test invents.
//
// It runs on its own thread driving `UA_Server_run_iterate`. The test thread
// changes values through `setDouble` and friends, which go through
// `UA_Server_writeValue` - the server's own API, which is thread-safe in
// open62541's multithreading-off build for this purpose because the write is
// queued onto the server's own loop.

#ifndef OTGATE_TESTS_OPCUA_SERVER_HPP
#define OTGATE_TESTS_OPCUA_SERVER_HPP

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "otgate/opcua/logger.hpp"

struct UA_Server;
#include <open62541/server.h>

namespace otgate::test {

/// An OPC UA server on an ephemeral loopback port.
class OpcUaTestServer {
public:
    /// The namespace index the plant nodes live in. Not 0: namespace 0 is the
    /// UA standard address space, and a server putting its own data there
    /// would be wrong in a way plant servers are not.
    static constexpr std::uint16_t kNamespaceIndex = 2;

    OpcUaTestServer();
    ~OpcUaTestServer();

    OpcUaTestServer(const OpcUaTestServer&) = delete;
    OpcUaTestServer& operator=(const OpcUaTestServer&) = delete;
    OpcUaTestServer(OpcUaTestServer&&) = delete;
    OpcUaTestServer& operator=(OpcUaTestServer&&) = delete;

    /// How the server authenticates and protects the channel.
    ///
    /// These are the three cases a plant server presents, and the contract
    /// needs all three: an open test rig, a server that wants a login, and a
    /// locked-down one that wants certificates.
    struct Security {
        /// Accept anonymous sessions. A real locked-down server turns this off.
        bool anonymous{true};
        /// When set, the server accepts this username/password pair and
        /// refuses every other - so a wrong password produces a REAL
        /// BadUserAccessDenied from the server rather than a driver guess.
        std::string username;
        std::string password;
        /// Offer Basic256Sha256 with a self-signed certificate generated at
        /// test time. Nothing is read from or written to disk by default.
        bool encryption{false};
    };

    /// Build the node set and start serving. False if the port could not be
    /// bound or the address space could not be built.
    [[nodiscard]] bool start() { return start(Security{}); }
    [[nodiscard]] bool start(const Security& security);

    /// The server's own certificate in DER form, for a client that must decide
    /// whether to trust it. Empty unless `encryption` was set.
    [[nodiscard]] const std::vector<unsigned char>& certificate() const noexcept {
        return certificateDer_;
    }
    void stop();

    /// `opc.tcp://127.0.0.1:<port>`, ready for ConnectionConfig::endpoint.
    [[nodiscard]] std::string endpoint() const;
    [[nodiscard]] int port() const noexcept { return port_; }

    /// Change a value, as a second client or the underlying process would.
    void setDouble(const char* identifier, double value);
    void setFloat(const char* identifier, float value);
    void setInt32(const char* identifier, std::int32_t value);
    void setBool(const char* identifier, bool value);
    void setString(const char* identifier, const char* value);

    /// Read a value back from the SERVER's own address space, so a test can
    /// assert that a write arrived rather than reading it back through the same
    /// driver - which would pass even if the driver had cached it.
    [[nodiscard]] double readDouble(const char* identifier) const;
    [[nodiscard]] std::int32_t readInt32(const char* identifier) const;
    [[nodiscard]] bool readBool(const char* identifier) const;
    [[nodiscard]] std::string readString(const char* identifier) const;

private:
    [[nodiscard]] bool buildAddressSpace();
    [[nodiscard]] bool configure(const Security& security);
    void serve();

    /// The config the server is built FROM, not fetched from it.
    ///
    /// UA_Server_newWithConfig takes ownership of the contents, so this is
    /// retained only so `configure` can fill it in before the server exists -
    /// which is the only point at which the logger can be installed before the
    /// EventLoop captures it.
    UA_ServerConfig config_{};

    UA_Server* server_{nullptr};

    /// open62541's log output, routed into otgate's logger.
    ///
    /// NOT UA_Log_Stdout: it calls localtime(), which is not thread-safe, and
    /// this server logs from its own serve thread while the test thread writes
    /// values. TSan reports the race inside tzset. See libs/opcua/logger.hpp.
    ::otgate::opcua::UaLogger logger_{"opcua.testserver"};
    int port_{0};
    std::vector<unsigned char> certificateDer_;

    std::thread worker_;
    std::atomic<bool> running_{false};

    /// Guards calls into the server from the test thread against the serve
    /// loop. open62541 built without multithreading expects one thread.
    mutable std::mutex serverMutex_;
};

}  // namespace otgate::test

#endif  // OTGATE_TESTS_OPCUA_SERVER_HPP

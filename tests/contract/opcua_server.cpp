#include "opcua_server.hpp"

#include <netinet/in.h>
#include <open62541/plugin/accesscontrol_default.h>
#include <open62541/plugin/create_certificate.h>
#include <open62541/plugin/log_stdout.h>
#include <open62541/plugin/pki_default.h>
#include <open62541/server.h>
#include <open62541/server_config_default.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstring>
#include <string>
#include <thread>

namespace otgate::test {
namespace {

/// A `UA_String` over a string literal, without open62541's C-style cast.
///
/// `UA_STRING_STATIC` expands to `(UA_Byte*)"..."`, which our build rejects
/// under both -Werror=old-style-cast and -Werror=write-strings. The string is
/// never written through, so the const_cast is sound - open62541's own API
/// simply predates const-correctness here.
[[nodiscard]] UA_String literal(const char* text) noexcept {
    UA_String out;
    out.length = std::char_traits<char>::length(text);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
    out.data = reinterpret_cast<UA_Byte*>(const_cast<char*>(text));
    return out;
}

/// Find a free TCP port by binding one and letting it go.
///
/// There is a window between releasing it and the server taking it, which no
/// portable API closes - open62541's server config wants a port number, not a
/// socket. The window is microseconds on a loopback interface and the
/// alternative is a hard-coded port that collides under `ctest -j`.
[[nodiscard]] int findFreePort() {
    const int probe = ::socket(AF_INET, SOCK_STREAM, 0);
    if (probe < 0) {
        return 0;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (::bind(probe, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        ::close(probe);
        return 0;
    }
    socklen_t length = sizeof(address);
    if (::getsockname(probe, reinterpret_cast<sockaddr*>(&address), &length) != 0) {
        ::close(probe);
        return 0;
    }
    const int port = ntohs(address.sin_port);
    ::close(probe);
    return port;
}

/// Drop each endpoint's own user-token list so it follows the access control.
///
/// Each endpoint carries a COPY of the token policies that were configured when
/// it was built, and `ua_services_session.c` prefers that copy over the access
/// control's live list. So reconfiguring access control after
/// `UA_ServerConfig_setDefault*` has no effect at all: the endpoints keep
/// offering the old set, and a client's anonymous token is rejected by a server
/// that now allows anonymous.
///
/// Clearing the per-endpoint lists makes the server fall back to the access
/// control's - which is the behaviour these tests configure and expect.
void clearEndpointTokenPolicies(UA_ServerConfig* config) {
    for (size_t i = 0; i < config->endpointsSize; ++i) {
        UA_EndpointDescription& endpoint = config->endpoints[i];
        UA_Array_delete(endpoint.userIdentityTokens, endpoint.userIdentityTokensSize,
                        &UA_TYPES[UA_TYPES_USERTOKENPOLICY]);
        endpoint.userIdentityTokens = nullptr;
        endpoint.userIdentityTokensSize = 0;
    }
}

/// Add one scalar variable under @p parent.
[[nodiscard]] UA_StatusCode addVariable(UA_Server* server, const char* identifier,
                                        const char* browseName, const UA_NodeId& parent,
                                        const UA_DataType* type, const void* initial,
                                        bool writable) {
    UA_VariableAttributes attributes = UA_VariableAttributes_default;
    UA_Variant_setScalarCopy(&attributes.value, initial, type);
    attributes.dataType = type->typeId;
    attributes.displayName = UA_LOCALIZEDTEXT_ALLOC("en-US", browseName);
    attributes.accessLevel = UA_ACCESSLEVELMASK_READ;
    if (writable) {
        attributes.accessLevel |= UA_ACCESSLEVELMASK_WRITE;
    }

    UA_NodeId nodeId =
        UA_NODEID_STRING_ALLOC(OpcUaTestServer::kNamespaceIndex, identifier);
    UA_QualifiedName name =
        UA_QUALIFIEDNAME_ALLOC(OpcUaTestServer::kNamespaceIndex, browseName);

    const UA_StatusCode status = UA_Server_addVariableNode(
        server, nodeId, parent, UA_NODEID_NUMERIC(0, UA_NS0ID_HASCOMPONENT), name,
        UA_NODEID_NUMERIC(0, UA_NS0ID_BASEDATAVARIABLETYPE), attributes, nullptr,
        nullptr);

    UA_NodeId_clear(&nodeId);
    UA_QualifiedName_clear(&name);
    UA_VariableAttributes_clear(&attributes);
    return status;
}

/// Add one folder under @p parent.
[[nodiscard]] UA_StatusCode addFolder(UA_Server* server, const char* identifier,
                                      const char* browseName, const UA_NodeId& parent) {
    UA_ObjectAttributes attributes = UA_ObjectAttributes_default;
    attributes.displayName = UA_LOCALIZEDTEXT_ALLOC("en-US", browseName);

    UA_NodeId nodeId =
        UA_NODEID_STRING_ALLOC(OpcUaTestServer::kNamespaceIndex, identifier);
    UA_QualifiedName name =
        UA_QUALIFIEDNAME_ALLOC(OpcUaTestServer::kNamespaceIndex, browseName);

    const UA_StatusCode status = UA_Server_addObjectNode(
        server, nodeId, parent, UA_NODEID_NUMERIC(0, UA_NS0ID_ORGANIZES), name,
        UA_NODEID_NUMERIC(0, UA_NS0ID_FOLDERTYPE), attributes, nullptr, nullptr);

    UA_NodeId_clear(&nodeId);
    UA_QualifiedName_clear(&name);
    UA_ObjectAttributes_clear(&attributes);
    return status;
}

}  // namespace

OpcUaTestServer::OpcUaTestServer() = default;

OpcUaTestServer::~OpcUaTestServer() {
    stop();
}

bool OpcUaTestServer::configure(const Security& security) {
    UA_ServerConfig* const config = &config_;

    // The logger is set on a ZEROED config, BEFORE any
    // UA_ServerConfig_setDefault*, and the server is then created from that
    // config with UA_Server_newWithConfig.
    //
    // UA_Server_new() does not allow this: it calls setDefault on its own
    // zeroed config, which allocates the stdout logger AND builds an EventLoop
    // holding a pointer to it. Replacing config->logging afterwards changes
    // nothing for the EventLoop, which is where most of the logging comes from -
    // so the unsafe localtime() path stays live and TSan keeps reporting it.
    config->logging = logger_.get();

    if (!security.encryption) {
        if (UA_ServerConfig_setMinimal(config, static_cast<UA_UInt16>(port_), nullptr) !=
            UA_STATUSCODE_GOOD) {
            return false;
        }
    } else {
        // Generate a self-signed certificate AT TEST TIME rather than commit
        // one. A committed certificate expires, and a test that starts failing
        // on a date is worse than no test; `.gitignore` also excludes `*.pem`
        // and `*.key` precisely so one cannot be added by accident.
        UA_ByteString certificate = UA_BYTESTRING_NULL;
        UA_ByteString privateKey = UA_BYTESTRING_NULL;

        std::array<UA_String, 3> subject{literal("C=DE"), literal("O=otgate-test"),
                                         literal("CN=otgate-test-server@localhost")};
        std::array<UA_String, 2> subjectAltName{literal("DNS:localhost"),
                                                literal("URI:urn:otgate:test:server")};

        UA_KeyValueMap* const params = UA_KeyValueMap_new();
        // 2048 rather than the 4096 default: Basic256Sha256 permits it and a
        // 4096-bit key takes seconds to generate, per server, per test.
        const UA_UInt16 keySize = 2048;
        UA_QualifiedName keySizeKey;
        keySizeKey.namespaceIndex = 0;
        keySizeKey.name = literal("key-size-bits");
        UA_Variant keySizeValue;
        UA_Variant_init(&keySizeValue);
        // UA_Variant_setScalar takes void*; it does not write through it.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
        UA_Variant_setScalar(&keySizeValue, const_cast<UA_UInt16*>(&keySize),
                             &UA_TYPES[UA_TYPES_UINT16]);
        static_cast<void>(UA_KeyValueMap_set(params, keySizeKey, &keySizeValue));

        const UA_StatusCode created = UA_CreateCertificate(
            logger_.get(), subject.data(), subject.size(), subjectAltName.data(),
            subjectAltName.size(), UA_CERTIFICATEFORMAT_DER, params, &privateKey,
            &certificate);
        UA_KeyValueMap_delete(params);

        if (created != UA_STATUSCODE_GOOD) {
            UA_ByteString_clear(&certificate);
            UA_ByteString_clear(&privateKey);
            return false;
        }

        // Keep a copy so a test can hand the driver the exact certificate to
        // trust - and, in the untrusted case, deliberately not hand it over.
        certificateDer_.assign(certificate.data, certificate.data + certificate.length);

        const UA_StatusCode status = UA_ServerConfig_setDefaultWithSecurityPolicies(
            config, static_cast<UA_UInt16>(port_), &certificate, &privateKey, nullptr, 0,
            nullptr, 0, nullptr, 0);
        UA_ByteString_clear(&certificate);
        UA_ByteString_clear(&privateKey);
        if (status != UA_STATUSCODE_GOOD) {
            return false;
        }

        // A client certificate is not demanded: the matrix is about the
        // CHANNEL being encrypted and the SERVER being authenticated, which is
        // what a plant server actually enforces. Requiring mutual trust as well
        // would test open62541's PKI rather than the driver's use of it.
        UA_CertificateVerification_AcceptAll(&config->secureChannelPKI);
    }

    if (!security.username.empty()) {
        // One login, enforced by the server's own access control - so a wrong
        // password is refused where a real server refuses it, and the driver is
        // asserted to report what came back rather than to guess.
        // open62541 takes ownership of this and frees it with UA_free in its own
        // access-control cleanup, so it cannot be a unique_ptr or a vector.
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
        auto* const logins = static_cast<UA_UsernamePasswordLogin*>(
            UA_malloc(sizeof(UA_UsernamePasswordLogin)));
        if (logins == nullptr) {
            return false;
        }
        logins->username = UA_STRING_ALLOC(security.username.c_str());
        logins->password = UA_STRING_ALLOC(security.password.c_str());

        if (config->accessControl.clear != nullptr) {
            config->accessControl.clear(&config->accessControl);
        }
        const UA_StatusCode status =
            UA_AccessControl_default(config, security.anonymous, nullptr, 1, logins);
        UA_String_clear(&logins->username);
        UA_String_clear(&logins->password);
        UA_free(logins);
        if (status != UA_STATUSCODE_GOOD) {
            return false;
        }
    } else {
        // Set access control explicitly either way.
        //
        // `UA_ServerConfig_setDefaultWithSecurityPolicies` turns anonymous OFF
        // - correct for a secure server, but it would make the encryption rows
        // of the matrix fail for an identity reason while appearing to fail for
        // a channel reason. Each row tests one thing, so the identity policy is
        // stated rather than inherited.
        if (config->accessControl.clear != nullptr) {
            config->accessControl.clear(&config->accessControl);
        }
        if (UA_AccessControl_default(config, security.anonymous, nullptr, 0, nullptr) !=
            UA_STATUSCODE_GOOD) {
            return false;
        }
        clearEndpointTokenPolicies(config);
    }

    return true;
}

bool OpcUaTestServer::start(const Security& security) {
    port_ = findFreePort();
    if (port_ == 0) {
        return false;
    }

    std::memset(&config_, 0, sizeof(config_));
    if (!configure(security)) {
        UA_ServerConfig_clean(&config_);
        return false;
    }

    server_ = UA_Server_newWithConfig(&config_);
    if (server_ == nullptr) {
        UA_ServerConfig_clean(&config_);
        return false;
    }

    if (!buildAddressSpace()) {
        UA_Server_delete(server_);
        server_ = nullptr;
        return false;
    }

    if (UA_Server_run_startup(server_) != UA_STATUSCODE_GOOD) {
        UA_Server_delete(server_);
        server_ = nullptr;
        return false;
    }

    running_.store(true);
    worker_ = std::thread{[this] { serve(); }};

    // Wait for the listener to actually accept. Without this the first client
    // connect races the server's own startup and fails intermittently, which
    // would read as a driver bug.
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
    return true;
}

void OpcUaTestServer::stop() {
    running_.store(false);
    if (worker_.joinable()) {
        worker_.join();
    }
    if (server_ != nullptr) {
        UA_Server_run_shutdown(server_);
        UA_Server_delete(server_);
        server_ = nullptr;
    }
}

std::string OpcUaTestServer::endpoint() const {
    return "opc.tcp://127.0.0.1:" + std::to_string(port_);
}

void OpcUaTestServer::serve() {
    while (running_.load()) {
        {
            const std::lock_guard lock{serverMutex_};
            // A short timeout rather than a long one: stop() has to be
            // observed promptly, and a test binary that takes a second to shut
            // down per server multiplies across the suite.
            UA_Server_run_iterate(server_, false);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
    }
}

bool OpcUaTestServer::buildAddressSpace() {
    // The namespace URI a plant server would publish. Registering it is what
    // makes kNamespaceIndex 2 rather than an accident of ordering.
    if (UA_Server_addNamespace(server_, "urn:otgate:test:plant") != kNamespaceIndex) {
        return false;
    }

    const UA_NodeId objectsFolder = UA_NODEID_NUMERIC(0, UA_NS0ID_OBJECTSFOLDER);

    if (addFolder(server_, "Plant", "Plant", objectsFolder) != UA_STATUSCODE_GOOD) {
        return false;
    }
    UA_NodeId plant = UA_NODEID_STRING_ALLOC(kNamespaceIndex, "Plant");

    bool ok = addFolder(server_, "Plant.Line1", "Line1", plant) == UA_STATUSCODE_GOOD &&
              addFolder(server_, "Plant.Line2", "Line2", plant) == UA_STATUSCODE_GOOD;
    UA_NodeId_clear(&plant);
    if (!ok) {
        return false;
    }

    UA_NodeId line1 = UA_NODEID_STRING_ALLOC(kNamespaceIndex, "Plant.Line1");
    UA_NodeId line2 = UA_NODEID_STRING_ALLOC(kNamespaceIndex, "Plant.Line2");

    const UA_Double temperature = 20.5;
    const UA_Float pressure = 1.013F;
    const UA_Boolean running = true;
    const UA_Int32 counter = 0;
    UA_String batchId = UA_STRING_ALLOC("BATCH-0001");

    ok =
        addVariable(server_, "Plant.Line1.Temperature", "Temperature", line1,
                    &UA_TYPES[UA_TYPES_DOUBLE], &temperature,
                    true) == UA_STATUSCODE_GOOD &&
        addVariable(server_, "Plant.Line1.Pressure", "Pressure", line1,
                    &UA_TYPES[UA_TYPES_FLOAT], &pressure, true) == UA_STATUSCODE_GOOD &&
        addVariable(server_, "Plant.Line1.Running", "Running", line1,
                    &UA_TYPES[UA_TYPES_BOOLEAN], &running, true) == UA_STATUSCODE_GOOD &&
        // READ-ONLY on purpose: the contract needs a node that exists and
        // refuses a write, and a UA server enforcing its own AccessLevel is a
        // real refusal rather than one the test fabricates.
        addVariable(server_, "Plant.Line1.Counter", "Counter", line1,
                    &UA_TYPES[UA_TYPES_INT32], &counter, false) == UA_STATUSCODE_GOOD &&
        addVariable(server_, "Plant.Line1.BatchId", "BatchId", line1,
                    &UA_TYPES[UA_TYPES_STRING], &batchId, true) == UA_STATUSCODE_GOOD &&
        addVariable(server_, "Plant.Line2.Temperature", "Temperature", line2,
                    &UA_TYPES[UA_TYPES_DOUBLE], &temperature, true) == UA_STATUSCODE_GOOD;

    UA_String_clear(&batchId);
    UA_NodeId_clear(&line1);
    UA_NodeId_clear(&line2);
    return ok;
}

// ---------------------------------------------------------------------------

namespace {

template<typename T>
void writeScalar(UA_Server* server, std::mutex& mutex, const char* identifier,
                 const UA_DataType* type, const T& value) {
    if (server == nullptr) {
        return;
    }
    UA_Variant variant;
    UA_Variant_init(&variant);
    UA_Variant_setScalarCopy(&variant, &value, type);
    UA_NodeId nodeId =
        UA_NODEID_STRING_ALLOC(OpcUaTestServer::kNamespaceIndex, identifier);
    {
        const std::lock_guard lock{mutex};
        static_cast<void>(UA_Server_writeValue(server, nodeId, variant));
    }
    UA_NodeId_clear(&nodeId);
    UA_Variant_clear(&variant);
}

}  // namespace

void OpcUaTestServer::setDouble(const char* identifier, double value) {
    writeScalar<UA_Double>(server_, serverMutex_, identifier, &UA_TYPES[UA_TYPES_DOUBLE],
                           value);
}

void OpcUaTestServer::setFloat(const char* identifier, float value) {
    writeScalar<UA_Float>(server_, serverMutex_, identifier, &UA_TYPES[UA_TYPES_FLOAT],
                          value);
}

void OpcUaTestServer::setInt32(const char* identifier, std::int32_t value) {
    writeScalar<UA_Int32>(server_, serverMutex_, identifier, &UA_TYPES[UA_TYPES_INT32],
                          value);
}

void OpcUaTestServer::setBool(const char* identifier, bool value) {
    writeScalar<UA_Boolean>(server_, serverMutex_, identifier,
                            &UA_TYPES[UA_TYPES_BOOLEAN], value);
}

void OpcUaTestServer::setString(const char* identifier, const char* value) {
    UA_String text = UA_STRING_ALLOC(value);
    writeScalar<UA_String>(server_, serverMutex_, identifier, &UA_TYPES[UA_TYPES_STRING],
                           text);
    UA_String_clear(&text);
}

// ---------------------------------------------------------------------------

namespace {

/// Read one value out of the server's own address space.
[[nodiscard]] bool readScalar(UA_Server* server, std::mutex& mutex,
                              const char* identifier, UA_Variant& out) {
    if (server == nullptr) {
        return false;
    }
    UA_NodeId nodeId =
        UA_NODEID_STRING_ALLOC(OpcUaTestServer::kNamespaceIndex, identifier);
    UA_StatusCode status = UA_STATUSCODE_BADINTERNALERROR;
    {
        const std::lock_guard lock{mutex};
        status = UA_Server_readValue(server, nodeId, &out);
    }
    UA_NodeId_clear(&nodeId);
    return status == UA_STATUSCODE_GOOD;
}

}  // namespace

double OpcUaTestServer::readDouble(const char* identifier) const {
    UA_Variant value;
    UA_Variant_init(&value);
    double out = 0.0;
    if (readScalar(server_, serverMutex_, identifier, value) &&
        UA_Variant_hasScalarType(&value, &UA_TYPES[UA_TYPES_DOUBLE])) {
        out = *static_cast<UA_Double*>(value.data);
    }
    UA_Variant_clear(&value);
    return out;
}

std::int32_t OpcUaTestServer::readInt32(const char* identifier) const {
    UA_Variant value;
    UA_Variant_init(&value);
    std::int32_t out = 0;
    if (readScalar(server_, serverMutex_, identifier, value) &&
        UA_Variant_hasScalarType(&value, &UA_TYPES[UA_TYPES_INT32])) {
        out = *static_cast<UA_Int32*>(value.data);
    }
    UA_Variant_clear(&value);
    return out;
}

bool OpcUaTestServer::readBool(const char* identifier) const {
    UA_Variant value;
    UA_Variant_init(&value);
    bool out = false;
    if (readScalar(server_, serverMutex_, identifier, value) &&
        UA_Variant_hasScalarType(&value, &UA_TYPES[UA_TYPES_BOOLEAN])) {
        out = *static_cast<UA_Boolean*>(value.data);
    }
    UA_Variant_clear(&value);
    return out;
}

std::string OpcUaTestServer::readString(const char* identifier) const {
    UA_Variant value;
    UA_Variant_init(&value);
    std::string out;
    if (readScalar(server_, serverMutex_, identifier, value) &&
        UA_Variant_hasScalarType(&value, &UA_TYPES[UA_TYPES_STRING])) {
        const auto* const text = static_cast<UA_String*>(value.data);
        if (text->data != nullptr && text->length > 0) {
            out.assign(reinterpret_cast<const char*>(text->data), text->length);
        }
    }
    UA_Variant_clear(&value);
    return out;
}

}  // namespace otgate::test

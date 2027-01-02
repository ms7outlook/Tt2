#include "otgate/drivers/opcua_client_driver.hpp"

#include <array>
#include <cstring>

#include "otgate/common/log.hpp"
#include "otgate/opcua/logger.hpp"

#include <open62541/client.h>
#include <open62541/client_config_default.h>
#include <open62541/client_highlevel.h>
#include <open62541/client_subscriptions.h>
#include <open62541/plugin/create_certificate.h>
#include <open62541/plugin/log_stdout.h>
#include <open62541/plugin/pki_default.h>
#include <open62541/plugin/securitypolicy.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "otgate/opcua/convert.hpp"
#include "otgate/opcua/raii.hpp"

namespace otgate::drivers::opcua {
namespace {

using driver::BrowseCursor;
using driver::BrowseEntry;
using driver::BrowsePage;
using driver::ConnectionState;
using driver::NodeRef;
using namespace otgate::opcua;

/// The client's application URI. It must match the URI in the generated
/// certificate's SubjectAltName or a server refuses the session.
#define OTGATE_UA_APPLICATION_URI "urn:otgate:connector"

constexpr std::string_view kDriverId = "opcua-client";

/// How many nodes one browse call asks for. UA servers are allowed to return
/// fewer and hand back a continuation point; 1000 is large enough that a
/// typical folder is one call and small enough that a 500k-node server does not
/// arrive in one allocation.
constexpr std::uint32_t kBrowseBatch = 1000;

[[nodiscard]] Status statusFrom(UA_StatusCode code, const std::string& what) {
    return Status{fromUaStatus(code),
                  std::string{kDriverId} + ": " + what + ": " + UA_StatusCode_name(code)};
}

/// Read a whole file as a UA_ByteString, for certificates and keys.
///
/// The caller owns the result. A missing file is an error naming the path: a
/// certificate path typo must not look like a rejected connection, because the
/// two have completely different fixes.
[[nodiscard]] Result<UA_ByteString> loadFile(const std::string& path) {
    std::ifstream file{path, std::ios::binary | std::ios::ate};
    if (!file) {
        return Status{StatusCode::BadConfigurationError,
                      std::string{kDriverId} + ": cannot open '" + path + "'"};
    }
    const auto size = static_cast<std::streamsize>(file.tellg());
    if (size <= 0) {
        return Status{StatusCode::BadConfigurationError,
                      std::string{kDriverId} + ": '" + path + "' is empty"};
    }
    file.seekg(0);

    UA_ByteString out = UA_BYTESTRING_NULL;
    if (UA_ByteString_allocBuffer(&out, static_cast<std::size_t>(size)) !=
        UA_STATUSCODE_GOOD) {
        return Status{StatusCode::BadOutOfMemory,
                      std::string{kDriverId} + ": out of memory reading '" + path + "'"};
    }
    if (!file.read(reinterpret_cast<char*>(out.data), size)) {
        UA_ByteString_clear(&out);
        return Status{StatusCode::BadConfigurationError,
                      std::string{kDriverId} + ": short read on '" + path + "'"};
    }
    return out;
}

/// Resolve a credential reference to a secret, WITHOUT the secret ever being in
/// the model.
///
/// Expand a security policy short name to its full UA URI.
///
/// A full URI is passed through unchanged, so an operator who pasted one from a
/// server's endpoint list still gets exactly what they wrote.
[[nodiscard]] std::string expandSecurityPolicy(std::string_view policy) {
    constexpr std::string_view kPrefix = "http://opcfoundation.org/UA/SecurityPolicy#";
    if (policy.starts_with("http://") || policy.starts_with("https://")) {
        return std::string{policy};
    }
    return std::string{kPrefix} + std::string{policy};
}

/// A `UA_String` over a string literal, without open62541's C-style cast.
///
/// `UA_STRING_STATIC` expands to `(UA_Byte*)"..."`, which this build rejects
/// under -Werror=old-style-cast and -Werror=write-strings. Nothing writes
/// through the pointer; open62541's API simply predates const-correctness here.
[[nodiscard]] UA_String uaLiteral(const char* text) noexcept {
    UA_String out;
    out.length = std::char_traits<char>::length(text);
    // UA_String has no
    // const variant. Nothing writes through it; see the comment above.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
    out.data = reinterpret_cast<UA_Byte*>(const_cast<char*>(text));
    return out;
}

/// A self-signed client certificate and its key, owned by the caller.
struct GeneratedCertificate {
    UA_ByteString certificate{};
    UA_ByteString privateKey{};
};

/// Generate an ephemeral self-signed client certificate.
///
/// UA will not open an encrypted channel without a client certificate, even
/// when the server does not authenticate clients by one - so without this, an
/// encrypted connection is impossible until somebody runs openssl by hand.
///
/// 2048 bits, not the 4096 default: Basic256Sha256 permits it and a 4096-bit
/// key takes seconds to generate, which a Connector pays on every reconnect.
///
/// The application URI must match the one in the certificate's SubjectAltName
/// or the server rejects the session, so both are set from the same constant.
[[nodiscard]] Result<GeneratedCertificate> generateSelfSignedClientCertificate() {
    // Our logger, never UA_Log_Stdout: open62541's stdout logger calls
    // localtime() and is therefore not thread-safe, and the Connector runs one
    // thread per datasource. See libs/opcua/logger.hpp.
    ::otgate::opcua::UaLogger logger{"opcua.client.pki"};
    // std::array, not a C array: it carries its own size, so the literal 3 and
    // 2 passed to UA_CreateCertificate below come from the array rather than
    // being repeated and able to drift from it.
    std::array<UA_String, 3> subject{uaLiteral("C=DE"), uaLiteral("O=otgate"),
                                     uaLiteral("CN=otgate-connector")};
    std::array<UA_String, 2> subjectAltName{uaLiteral("DNS:localhost"),
                                            uaLiteral("URI:" OTGATE_UA_APPLICATION_URI)};

    UA_KeyValueMap* const params = UA_KeyValueMap_new();
    if (params == nullptr) {
        return Status{StatusCode::BadOutOfMemory,
                      std::string{kDriverId} + ": out of memory generating a key"};
    }
    const UA_UInt16 keySize = 2048;
    UA_QualifiedName keySizeKey;
    keySizeKey.namespaceIndex = 0;
    keySizeKey.name = uaLiteral("key-size-bits");
    UA_Variant keySizeValue;
    UA_Variant_init(&keySizeValue);
    // UA_Variant_setScalar takes void*, so a const source has to be cast. It
    // does not copy and does not write: UA_KeyValueMap_set below copies out of
    // it.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
    UA_Variant_setScalar(&keySizeValue, const_cast<UA_UInt16*>(&keySize),
                         &UA_TYPES[UA_TYPES_UINT16]);
    static_cast<void>(UA_KeyValueMap_set(params, keySizeKey, &keySizeValue));

    GeneratedCertificate out;
    const UA_StatusCode status = UA_CreateCertificate(
        logger.get(), subject.data(), subject.size(), subjectAltName.data(),
        subjectAltName.size(), UA_CERTIFICATEFORMAT_DER, params, &out.privateKey,
        &out.certificate);
    UA_KeyValueMap_delete(params);

    if (status != UA_STATUSCODE_GOOD) {
        UA_ByteString_clear(&out.certificate);
        UA_ByteString_clear(&out.privateKey);
        return fromUaStatus(status);
    }
    return out;
}

/// The model carries `driver.credentialRef`, a name; the Connector resolves it
/// locally. Until step 7's `StoredCredential` object exists, the resolution is
/// a file of `name=secret` lines (mode 0600) or an environment variable. The
/// reference spelling does not change when step 7 lands.
///
/// Why this exists at all: driver settings live in MongoDB and travel over the
/// Core<->Connector link, and that link is plaintext until step 18. A plant
/// password in `driver.password` would be written to the database in clear and
/// sent over the wire in clear.
[[nodiscard]] Result<std::string> resolveCredential(const std::string& reference,
                                                    const std::string& file) {
    if (reference.empty()) {
        return Status{StatusCode::BadConfigurationError,
                      std::string{kDriverId} + ": empty credential reference"};
    }

    if (!file.empty()) {
        std::ifstream input{file};
        if (!input) {
            return Status{StatusCode::BadConfigurationError,
                          std::string{kDriverId} +
                              ": cannot open the credentials "
                              "file '" +
                              file + "'"};
        }
        std::string line;
        while (std::getline(input, line)) {
            if (line.empty() || line[0] == '#') {
                continue;
            }
            const auto equals = line.find('=');
            if (equals == std::string::npos) {
                continue;
            }
            if (line.substr(0, equals) == reference) {
                return line.substr(equals + 1);
            }
        }
    }

    // The environment is the fallback, which is what a container deployment
    // uses. The VALUE is never logged, here or anywhere: only the reference.
    const std::string variable = "OTGATE_CREDENTIAL_" + reference;
    // getenv is unsafe only against a
    // concurrent setenv, and nothing in this process calls setenv: the
    // environment is read once, at connect, on the datasource thread. The
    // thread-safe alternatives (secure_getenv, /proc/self/environ) solve a
    // different problem and this one has no other portable answer.
    // NOLINTNEXTLINE(concurrency-mt-unsafe)
    if (const char* const fromEnvironment = std::getenv(variable.c_str());
        fromEnvironment != nullptr) {
        return std::string{fromEnvironment};
    }

    return Status{StatusCode::BadConfigurationError,
                  std::string{kDriverId} + ": credential '" + reference +
                      "' was not found in the credentials file or in " + variable +
                      ". The secret is deliberately not stored in the model"};
}

/// UA security modes by name, so a configuration says what it means.
[[nodiscard]] Result<UA_MessageSecurityMode> parseSecurityMode(std::string_view text) {
    if (text == "none") {
        return UA_MESSAGESECURITYMODE_NONE;
    }
    if (text == "sign") {
        return UA_MESSAGESECURITYMODE_SIGN;
    }
    if (text == "signandencrypt") {
        return UA_MESSAGESECURITYMODE_SIGNANDENCRYPT;
    }
    return Status{StatusCode::BadConfigurationError,
                  std::string{kDriverId} + ": unknown security mode '" +
                      std::string{text} + "'. Expected none, sign or signandencrypt"};
}

}  // namespace

// ---------------------------------------------------------------------------

struct OpcUaClientDriver::Impl {
    UA_Client* client{nullptr};

    /// open62541's log output, routed into otgate's logger.
    ///
    /// NOT UA_Log_Stdout, which is not thread-safe: it calls localtime(), which
    /// mutates libc's global timezone state, and the Connector runs one thread
    /// per datasource - so four UA datasources on one Connector is four threads
    /// racing inside tzset on every log line. TSan finds it; see
    /// libs/opcua/logger.hpp.
    ///
    /// A member so it outlives the client, which keeps the pointer rather than
    /// a copy.
    ::otgate::opcua::UaLogger logger{"opcua.client"};

    /// The subscription, if one is active. Held so unsubscribeAll can delete it
    /// and so a reconnect can tell whether to rebuild it.
    std::uint32_t subscriptionId{0};
    bool hasSubscription{false};

    std::vector<NodeRef> nodes;
    driver::DataCallback callback;
    driver::SubscribeOptions options;

    /// monitored item id -> index into `nodes`.
    ///
    /// open62541 hands a void* context to each notification; an index through
    /// this map is used instead of a pointer into `nodes`, because a vector
    /// reallocation would dangle a raw pointer and the callback would write
    /// through it.
    std::unordered_map<std::uint32_t, std::size_t> itemToNode;

    mutable std::mutex statsMutex;
    OpcUaStats stats;

    /// Set by the notification callback, drained by service(). The callback
    /// cannot invoke the host's DataCallback directly with a clean conscience
    /// because open62541 calls it from inside run_iterate while holding its own
    /// state - so values are staged here and delivered once run_iterate
    /// returns. Same thread throughout, so no lock is needed.
    std::vector<NodeRef> pendingRefs;
    std::vector<VQT> pendingValues;

    void bumpStats(const std::function<void(OpcUaStats&)>& apply) {
        const std::lock_guard lock{statsMutex};
        apply(stats);
    }

    void closeClient() {
        if (client != nullptr) {
            // Deleting the client tears down the subscription with it, so the
            // order here matters only in that nothing may touch the client
            // afterwards.
            UA_Client_delete(client);
            client = nullptr;
        }
        subscriptionId = 0;
        hasSubscription = false;
        itemToNode.clear();
    }

    void clearSubscription() {
        nodes.clear();
        itemToNode.clear();
        callback = nullptr;
        pendingRefs.clear();
        pendingValues.clear();
        subscriptionId = 0;
        hasSubscription = false;
    }
};

namespace {

/// open62541's data-change callback. Staged rather than delivered, per the note
/// on `pendingRefs`.
void onDataChange(UA_Client* /*client*/, UA_UInt32 /*subscriptionId*/,
                  void* /*subscriptionContext*/, UA_UInt32 monitoredItemId,
                  void* monitoredItemContext, UA_DataValue* value) {
    auto* const impl = static_cast<OpcUaClientDriver::Impl*>(monitoredItemContext);
    if (impl == nullptr || value == nullptr) {
        return;
    }
    const auto found = impl->itemToNode.find(monitoredItemId);
    if (found == impl->itemToNode.end() || found->second >= impl->nodes.size()) {
        return;
    }

    VQT sample = fromUaDataValue(*value);
    // A server that omits the source timestamp leaves it absent rather than
    // having one invented here; step 5's ingest substitutes the server time in
    // one place, so the substitution stays visible.
    impl->pendingRefs.push_back(impl->nodes[found->second]);
    impl->pendingValues.push_back(std::move(sample));
    impl->bumpStats([](OpcUaStats& s) { ++s.notifications; });
}

}  // namespace

// ---------------------------------------------------------------------------

OpcUaClientDriver::OpcUaClientDriver()
    : DriverBase(driver::DriverInfo{
          std::string{kDriverId}, "OPC UA client", "1.0.0",
          driver::DriverCapabilities{/*browse=*/true, /*subscribe=*/true, /*poll=*/true,
                                     /*write=*/true,
                                     // historyRead stays false until step 11's
                                     // HistoryTransporter consumes it; see the header.
                                     /*historyRead=*/false,
                                     // discovery arrives in step 13 with probe().
                                     /*discovery=*/false,
                                     /*structuredTypes=*/true}}),
      impl_(std::make_unique<Impl>()) {}

OpcUaClientDriver::~OpcUaClientDriver() {
    impl_->closeClient();
}

// ---------------------------------------------------------------------------

Status OpcUaClientDriver::connect(const driver::ConnectionConfig& config) {
    if (state() == ConnectionState::Connected) {
        return Status::ok();  // idempotent, as the SPI requires
    }

    impl_->closeClient();
    setState(ConnectionState::Connecting);

    // Built from a ZEROED config with our logger already in it, rather than
    // from UA_Client_new().
    //
    // UA_Client_new() calls UA_ClientConfig_setDefault on its own zeroed
    // config, which allocates the stdout logger AND builds an EventLoop holding
    // a pointer to it. Assigning config->logging afterwards changes nothing for
    // the EventLoop - which is where most of open62541's log output comes from -
    // so the unsafe localtime() path would stay live. Installing it before the
    // EventLoop exists is the only way to replace it.
    UA_ClientConfig bootstrap;
    std::memset(&bootstrap, 0, sizeof(bootstrap));
    bootstrap.logging = impl_->logger.get();
    if (UA_ClientConfig_setDefault(&bootstrap) != UA_STATUSCODE_GOOD) {
        const Status bad{StatusCode::BadOutOfMemory,
                         std::string{kDriverId} + ": could not build a client config"};
        setState(ConnectionState::Faulted, bad);
        return bad;
    }
    impl_->client = UA_Client_newWithConfig(&bootstrap);
    if (impl_->client == nullptr) {
        UA_ClientConfig_clear(&bootstrap);
    }
    if (impl_->client == nullptr) {
        const Status bad{StatusCode::BadOutOfMemory,
                         std::string{kDriverId} + ": could not allocate a client"};
        setState(ConnectionState::Faulted, bad);
        return bad;
    }

    UA_ClientConfig* const clientConfig = UA_Client_getConfig(impl_->client);

    const auto modeText = config.settingOr("securityMode", "none");
    const auto mode = parseSecurityMode(modeText);
    if (!mode) {
        impl_->closeClient();
        setState(ConnectionState::Faulted, mode.status());
        return mode.status();
    }

    const std::string certificatePath = config.settingOr("certificate", "");
    const std::string keyPath = config.settingOr("privateKey", "");

    if (*mode == UA_MESSAGESECURITYMODE_NONE && certificatePath.empty()) {
        // An unencrypted session. Defaults are fine, and this is the path a
        // test server and a permissive plant server both take.
        UA_ClientConfig_setDefault(clientConfig);
    } else {
        // Encrypted. The certificate and key are paths on the CONNECTOR's own
        // filesystem - the key itself is never shipped through the model.
        //
        // When NEITHER is configured, generate an ephemeral self-signed client
        // certificate rather than refusing.
        //
        // UA requires a client certificate to open an encrypted channel at all,
        // so refusing here made encryption impossible until an engineer
        // generated one by hand - which, faced with a deadline, is how a plant
        // ends up running unencrypted. A generated certificate gets the channel
        // encrypted and the server authenticated today.
        //
        // It is deliberately EPHEMERAL and deliberately logged as such: a
        // server that authenticates its clients by certificate will not
        // recognise a new one after a restart, so a production deployment still
        // wants a stable configured pair. That is a warning, not a refusal.
        if (!certificatePath.empty() != !keyPath.empty()) {
            const Status bad{StatusCode::BadConfigurationError,
                             std::string{kDriverId} + ": security mode '" +
                                 std::string{modeText} +
                                 "' was given only one of driver.certificate and "
                                 "driver.privateKey; it needs both (paths on "
                                 "the Connector, not the key material)"};
            impl_->closeClient();
            setState(ConnectionState::Faulted, bad);
            return bad;
        }

        // Either load the configured pair, or generate an ephemeral one.
        //
        // Generating rather than refusing: UA requires a client certificate to
        // open an encrypted channel at all, so refusing made encryption
        // impossible until an engineer generated one by hand - which, faced
        // with a deadline, is how a plant ends up running unencrypted instead.
        //
        // What it is NOT is a substitute for a configured pair. The generated
        // certificate lives only as long as this connection, so a server that
        // authenticates clients BY certificate will not recognise it next time.
        // That is why it warns, loudly, naming the settings that fix it - and
        // why it does not write a key to disk behind the operator's back.
        Result<UA_ByteString> certificate = Status::ok();
        Result<UA_ByteString> privateKey = Status::ok();
        bool certificateWasGenerated = false;

        if (certificatePath.empty()) {
            certificateWasGenerated = true;
            auto generated = generateSelfSignedClientCertificate();
            if (!generated) {
                impl_->closeClient();
                setState(ConnectionState::Faulted, generated.status());
                return generated.status();
            }
            certificate = generated->certificate;
            privateKey = generated->privateKey;
            OTGATE_WARN(
                "{}: no driver.certificate configured for security mode '{}', so "
                "an ephemeral self-signed client certificate was generated. The "
                "channel is encrypted and the server is authenticated, but a "
                "server that authenticates its CLIENTS by certificate will not "
                "recognise this one again - set driver.certificate and "
                "driver.privateKey for that.",
                kDriverId, modeText);
        } else {
            certificate = loadFile(certificatePath);
            if (!certificate) {
                impl_->closeClient();
                setState(ConnectionState::Faulted, certificate.status());
                return certificate.status();
            }
            privateKey = loadFile(keyPath);
            if (!privateKey) {
                UA_ByteString_clear(&*certificate);
                impl_->closeClient();
                setState(ConnectionState::Faulted, privateKey.status());
                return privateKey.status();
            }
        }

        // The trust list. An EMPTY trust list means this client accepts any
        // server certificate, which is the wrong default for a plant - so an
        // explicit `driver.trustList` is required for encrypted modes unless
        // `driver.trustAnyServer` is set deliberately. A gateway that silently
        // trusted anything would make the encryption theatre.
        std::vector<UA_ByteString> trustList;
        const std::string trustPath = config.settingOr("trustList", "");
        const bool trustAny = config.settingOr("trustAnyServer", "false") == "true";

        if (!trustPath.empty()) {
            auto trusted = loadFile(trustPath);
            if (!trusted) {
                UA_ByteString_clear(&*certificate);
                UA_ByteString_clear(&*privateKey);
                impl_->closeClient();
                setState(ConnectionState::Faulted, trusted.status());
                return trusted.status();
            }
            trustList.push_back(*trusted);
        } else if (!trustAny) {
            const Status bad{
                StatusCode::BadConfigurationError,
                std::string{kDriverId} + ": security mode '" + std::string{modeText} +
                    "' needs driver.trustList, or driver.trustAnyServer=true to "
                    "accept any server certificate. An empty trust list would "
                    "make the encryption pointless"};
            UA_ByteString_clear(&*certificate);
            UA_ByteString_clear(&*privateKey);
            impl_->closeClient();
            setState(ConnectionState::Faulted, bad);
            return bad;
        }

        const UA_StatusCode configured = UA_ClientConfig_setDefaultEncryption(
            clientConfig, *certificate, *privateKey, trustList.data(), trustList.size(),
            nullptr, 0);

        UA_ByteString_clear(&*certificate);
        UA_ByteString_clear(&*privateKey);
        for (auto& entry : trustList) {
            UA_ByteString_clear(&entry);
        }

        if (configured != UA_STATUSCODE_GOOD) {
            const auto bad = statusFrom(configured, "configuring encryption");
            impl_->closeClient();
            setState(ConnectionState::Faulted, bad);
            return bad;
        }

        if (certificateWasGenerated) {
            // The application URI must MATCH the URI in the certificate's
            // SubjectAltName, or the server refuses the session with
            // BadIdentityTokenRejected - the channel opens, the handshake
            // succeeds, and then the session is rejected for a reason that
            // names neither the URI nor the certificate.
            //
            // `UA_ClientConfig_setDefaultEncryption` installs open62541's own
            // default URI, so this has to be set AFTER it rather than before.
            // Only for a generated certificate: a configured one carries the
            // operator's own URI and overriding it would break exactly the
            // deployment that did the work properly.
            UA_String_clear(&clientConfig->clientDescription.applicationUri);
            clientConfig->clientDescription.applicationUri =
                UA_STRING_ALLOC(OTGATE_UA_APPLICATION_URI);
        }

        clientConfig->securityMode = *mode;

        if (const auto policy = config.setting("securityPolicy"); policy) {
            // Accept the SHORT NAME as well as the full URI.
            //
            // UA matches endpoints on the full
            // `http://opcfoundation.org/UA/SecurityPolicy#Basic256Sha256`, but
            // everyone - the specification's own tables, UaExpert, every
            // vendor's documentation - writes `Basic256Sha256`. Passing the
            // short name through verbatim matches no endpoint, and the failure
            // reads "no suitable endpoint found" with no hint that the policy
            // name was the problem.
            clientConfig->securityPolicyUri =
                UA_STRING_ALLOC(expandSecurityPolicy(*policy).c_str());
        }

        if (trustAny) {
            // Accept any server certificate. Explicit, logged, and never the
            // default - it exists for a commissioning visit, not for a running
            // plant.
            UA_CertificateVerification_AcceptAll(&clientConfig->certificateVerification);
        }
    }

    clientConfig->timeout = static_cast<UA_UInt32>(config.timeout.count());

    // Identity. Three ways, as chosen.
    const std::string username = config.settingOr("username", "");
    const std::string credentialRef = config.settingOr("credentialRef", "");

    UA_StatusCode connected = UA_STATUSCODE_GOOD;
    if (username.empty()) {
        // Anonymous.
        connected = UA_Client_connect(impl_->client, config.endpoint.c_str());
    } else {
        if (credentialRef.empty()) {
            const Status bad{
                StatusCode::BadConfigurationError,
                std::string{kDriverId} +
                    ": driver.username is set but driver.credentialRef is not. The "
                    "password is resolved locally by the Connector and is "
                    "deliberately not stored in the model"};
            impl_->closeClient();
            setState(ConnectionState::Faulted, bad);
            return bad;
        }
        const auto secret =
            resolveCredential(credentialRef, config.settingOr("credentialsFile", ""));
        if (!secret) {
            impl_->closeClient();
            setState(ConnectionState::Faulted, secret.status());
            return secret.status();
        }
        connected = UA_Client_connectUsername(impl_->client, config.endpoint.c_str(),
                                              username.c_str(), secret->c_str());
        // The secret's lifetime ends here. It was never in the model, never on
        // the link, and is never logged.
    }

    if (connected != UA_STATUSCODE_GOOD) {
        // A wrong password must report BadUserAccessDenied rather than a
        // generic failure, because the two have different fixes and an operator
        // chasing a network fault that is really a password is an hour lost.
        // fromUaStatus preserves whichever the server sent.
        const auto bad = statusFrom(connected, "connecting to '" + config.endpoint + "'");
        impl_->closeClient();
        setState(ConnectionState::Faulted, bad);
        return bad;
    }

    setState(ConnectionState::Connected);
    return Status::ok();
}

Status OpcUaClientDriver::disconnect() {
    // Must succeed from any state: this is the cleanup path, and refusing to
    // close a faulted driver leaks the socket it is faulted on.
    impl_->clearSubscription();
    impl_->closeClient();
    setState(ConnectionState::Disconnected);
    return Status::ok();
}

// ---------------------------------------------------------------------------

Result<BrowsePage> OpcUaClientDriver::browse(const NodeRef& parent,
                                             const BrowseCursor& cursor) {
    if (const auto ready = requireConnected(); !ready) {
        return ready;
    }
    impl_->bumpStats([](OpcUaStats& s) { ++s.browseCalls; });

    BrowsePage page;

    // A continuation: the cursor IS the server's own continuation point, base64
    // encoded. That is what makes `malformedBrowseCursorIsRefused` a real test
    // rather than a formality - a corrupt cursor reaches the server and must
    // come back as a refusal, not as a wrong page.
    if (!cursor.empty()) {
        UA_ByteString point = UA_BYTESTRING_NULL;
        const UA_String encoded = borrowUaString(cursor);
        if (UA_ByteString_fromBase64(&point, &encoded) != UA_STATUSCODE_GOOD) {
            return Status{StatusCode::BadContinuationPointInvalid,
                          std::string{kDriverId} +
                              ": browse cursor is not a valid continuation point"};
        }

        UA_BrowseNextRequest request;
        UA_BrowseNextRequest_init(&request);
        request.continuationPointsSize = 1;
        request.continuationPoints = &point;
        request.releaseContinuationPoints = false;

        UA_BrowseNextResponse response =
            UA_Client_Service_browseNext(impl_->client, request);
        // The request's arrays are borrowed, so only the response is cleared -
        // clearing the request would free `point` twice.
        UA_ByteString_clear(&point);

        if (response.responseHeader.serviceResult != UA_STATUSCODE_GOOD) {
            const auto bad =
                statusFrom(response.responseHeader.serviceResult, "continuing a browse");
            UA_BrowseNextResponse_clear(&response);
            return bad;
        }
        if (response.resultsSize != 1) {
            UA_BrowseNextResponse_clear(&response);
            return Status{
                StatusCode::BadContinuationPointInvalid,
                std::string{kDriverId} + ": the server did not continue the browse"};
        }

        const UA_BrowseResult& result = response.results[0];
        if (result.statusCode != UA_STATUSCODE_GOOD) {
            const auto bad = statusFrom(result.statusCode, "continuing a browse");
            UA_BrowseNextResponse_clear(&response);
            return bad;
        }

        for (std::size_t i = 0; i < result.referencesSize; ++i) {
            const UA_ReferenceDescription& reference = result.references[i];
            BrowseEntry entry;
            entry.node.address = formatNodeId(reference.nodeId.nodeId);
            entry.name = fromUaString(reference.browseName.name);
            entry.isValue = reference.nodeClass == UA_NODECLASS_VARIABLE;
            entry.hasChildren = reference.nodeClass == UA_NODECLASS_OBJECT;
            page.entries.push_back(std::move(entry));
        }
        if (result.continuationPoint.length > 0) {
            UA_String again = UA_STRING_NULL;
            UA_ByteString_toBase64(&result.continuationPoint, &again);
            page.nextCursor = fromUaString(again);
            UA_String_clear(&again);
        }
        UA_BrowseNextResponse_clear(&response);
        impl_->bumpStats([&](OpcUaStats& s) { s.nodesBrowsed += page.entries.size(); });
        // A continued page needs its types filled in exactly as a first page
        // does - a tag on page two is not less of a tag.
        describeVariables(page);
        return page;
    }

    // A fresh browse. An empty parent address means the Objects folder, which is
    // where a UA server's real content lives - starting at the true root would
    // hand back the type system first, which is never what an engineer wants to
    // see.
    UaNodeId parentId;
    if (parent.address.empty()) {
        parentId.adopt(UA_NODEID_NUMERIC(0, UA_NS0ID_OBJECTSFOLDER));
    } else {
        auto parsed = parseNodeId(parent.address);
        if (!parsed) {
            return parsed.status();
        }
        parentId = std::move(*parsed);
    }

    UA_BrowseDescription description;
    UA_BrowseDescription_init(&description);
    description.nodeId = *parentId;
    description.resultMask = UA_BROWSERESULTMASK_ALL;
    description.browseDirection = UA_BROWSEDIRECTION_FORWARD;
    // HierarchicalReferences, with subtypes: Organizes, HasComponent and
    // HasProperty are all subtypes of it, and a server uses all three for what
    // an engineer thinks of as "the tree".
    description.referenceTypeId = UA_NODEID_NUMERIC(0, UA_NS0ID_HIERARCHICALREFERENCES);
    description.includeSubtypes = true;
    description.nodeClassMask = UA_NODECLASS_OBJECT | UA_NODECLASS_VARIABLE;

    UA_BrowseRequest request;
    UA_BrowseRequest_init(&request);
    request.requestedMaxReferencesPerNode = kBrowseBatch;
    request.nodesToBrowse = &description;
    request.nodesToBrowseSize = 1;

    UA_BrowseResponse response = UA_Client_Service_browse(impl_->client, request);
    // Only the response is cleared: `description` borrows `parentId`, which the
    // holder owns.

    if (response.responseHeader.serviceResult != UA_STATUSCODE_GOOD) {
        const auto bad = statusFrom(
            response.responseHeader.serviceResult,
            "browsing '" +
                (parent.address.empty() ? std::string{"Objects"} : parent.address) + "'");
        UA_BrowseResponse_clear(&response);
        return bad;
    }
    if (response.resultsSize != 1) {
        UA_BrowseResponse_clear(&response);
        return Status{StatusCode::BadUnexpectedError,
                      std::string{kDriverId} + ": the server returned " +
                          std::to_string(response.resultsSize) +
                          " browse results for one request"};
    }

    const UA_BrowseResult& result = response.results[0];
    if (result.statusCode != UA_STATUSCODE_GOOD) {
        const auto bad =
            statusFrom(result.statusCode, "browsing '" + parent.address + "'");
        UA_BrowseResponse_clear(&response);
        return bad;
    }

    for (std::size_t i = 0; i < result.referencesSize; ++i) {
        const UA_ReferenceDescription& reference = result.references[i];
        BrowseEntry entry;
        entry.node.address = formatNodeId(reference.nodeId.nodeId);
        entry.name = fromUaString(reference.browseName.name);
        entry.isValue = reference.nodeClass == UA_NODECLASS_VARIABLE;
        // A variable can have children too (properties), but for the purpose of
        // building a tag tree the distinction that matters is whether it HOLDS
        // a value, so an Object is the thing worth recursing into.
        entry.hasChildren = reference.nodeClass == UA_NODECLASS_OBJECT;
        page.entries.push_back(std::move(entry));
    }

    if (result.continuationPoint.length > 0) {
        UA_String encoded = UA_STRING_NULL;
        UA_ByteString_toBase64(&result.continuationPoint, &encoded);
        page.nextCursor = fromUaString(encoded);
        UA_String_clear(&encoded);
    }

    UA_BrowseResponse_clear(&response);
    impl_->bumpStats([&](OpcUaStats& s) { s.nodesBrowsed += page.entries.size(); });
    describeVariables(page);
    return page;
}

// ---------------------------------------------------------------------------

void OpcUaClientDriver::describeVariables(BrowsePage& page) {
    // Fill in each variable's DATA TYPE and WRITABILITY.
    //
    // UA's Browse service does not return them - it gives the node class, the
    // browse name and the reference, and nothing about the value. But the model
    // cannot create a tag without knowing its type: a Double archived as a
    // String is unusable, and a tag whose writability is unknown cannot be
    // offered to a northbound client as a setpoint. The contract's
    // browseReturnsUsableNodes caught this file returning Null for every type.
    //
    // One Read service call for the whole page, not one per node. A page is up
    // to 1000 nodes, and 1000 round trips to describe one folder would make
    // browsing a large server take minutes.
    std::vector<std::size_t> variableSlots;
    for (std::size_t i = 0; i < page.entries.size(); ++i) {
        if (page.entries[i].isValue) {
            variableSlots.push_back(i);
        }
    }
    if (variableSlots.empty()) {
        return;
    }

    std::vector<UaNodeId> ids;
    std::vector<UA_ReadValueId> toRead;
    // Two attributes per variable, so the request is twice the node count.
    ids.reserve(variableSlots.size());
    toRead.reserve(variableSlots.size() * 2);

    std::vector<std::size_t> describable;
    for (const std::size_t slot : variableSlots) {
        auto id = parseNodeId(page.entries[slot].node.address);
        if (!id) {
            continue;  // leave the defaults; the address itself is still usable
        }
        ids.push_back(std::move(*id));
        describable.push_back(slot);

        UA_ReadValueId dataType;
        UA_ReadValueId_init(&dataType);
        dataType.nodeId = *ids.back();
        dataType.attributeId = UA_ATTRIBUTEID_DATATYPE;
        toRead.push_back(dataType);

        UA_ReadValueId accessLevel;
        UA_ReadValueId_init(&accessLevel);
        accessLevel.nodeId = *ids.back();
        accessLevel.attributeId = UA_ATTRIBUTEID_ACCESSLEVEL;
        toRead.push_back(accessLevel);
    }
    if (toRead.empty()) {
        return;
    }

    UA_ReadRequest request;
    UA_ReadRequest_init(&request);
    request.nodesToRead = toRead.data();
    request.nodesToReadSize = toRead.size();

    UA_ReadResponse response = UA_Client_Service_read(impl_->client, request);
    if (response.responseHeader.serviceResult != UA_STATUSCODE_GOOD) {
        // The addresses are still correct and usable, so a failure here leaves
        // the page as it was rather than discarding a good browse: an unknown
        // type is worth reporting upward, a lost tag tree is not.
        UA_ReadResponse_clear(&response);
        return;
    }

    for (std::size_t i = 0; i < describable.size(); ++i) {
        const std::size_t typeIndex = i * 2;
        const std::size_t accessIndex = typeIndex + 1;
        BrowseEntry& entry = page.entries[describable[i]];

        if (typeIndex < response.resultsSize) {
            const UA_DataValue& value = response.results[typeIndex];
            if (value.hasValue &&
                UA_Variant_hasScalarType(&value.value, &UA_TYPES[UA_TYPES_NODEID])) {
                const auto* const typeId =
                    static_cast<const UA_NodeId*>(value.value.data);
                // The DataType attribute is a NodeId naming the type, so it has
                // to be resolved to the actual UA_DataType before our own
                // DataType can be derived from it.
                const UA_DataType* const resolved = UA_findDataType(typeId);
                entry.type = dataTypeForUa(resolved);
            }
        }

        if (accessIndex < response.resultsSize) {
            const UA_DataValue& value = response.results[accessIndex];
            if (value.hasValue &&
                UA_Variant_hasScalarType(&value.value, &UA_TYPES[UA_TYPES_BYTE])) {
                const auto level = *static_cast<const UA_Byte*>(value.value.data);
                entry.writable = (level & UA_ACCESSLEVELMASK_WRITE) != 0;
            }
        }
    }

    UA_ReadResponse_clear(&response);
}

// ---------------------------------------------------------------------------

Result<std::vector<VQT>> OpcUaClientDriver::read(std::span<const NodeRef> nodes) {
    if (const auto ready = requireConnected(); !ready) {
        return ready;
    }
    if (nodes.empty()) {
        return std::vector<VQT>{};
    }

    // One Read service call for the whole set, not one per node. A UA round trip
    // is ~1ms on a plant network, so 200 tags as 200 calls is 200ms per scan and
    // as one call is 1ms - the same argument as Modbus's scan planner, with the
    // batching built into the protocol rather than into the driver.
    std::vector<UA_ReadValueId> toRead(nodes.size());
    std::vector<UaNodeId> ids;
    ids.reserve(nodes.size());
    std::vector<bool> parsed(nodes.size(), false);

    for (std::size_t i = 0; i < nodes.size(); ++i) {
        UA_ReadValueId_init(&toRead[i]);
        auto id = parseNodeId(nodes[i].address);
        if (!id) {
            ids.emplace_back();
            continue;
        }
        ids.push_back(std::move(*id));
        toRead[i].nodeId = *ids.back();
        toRead[i].attributeId = UA_ATTRIBUTEID_VALUE;
        parsed[i] = true;
    }

    UA_ReadRequest request;
    UA_ReadRequest_init(&request);
    request.nodesToRead = toRead.data();
    request.nodesToReadSize = toRead.size();
    // Both timestamps: sourceTime is the device's own notion and serverTime is
    // when the UA server saw it, and step 3's archive keeps both because the
    // gap between them is the only way to tell a slow poll from a slow device.
    request.timestampsToReturn = UA_TIMESTAMPSTORETURN_BOTH;

    UA_ReadResponse response = UA_Client_Service_read(impl_->client, request);
    // Only the response is cleared: nodesToRead borrows the holders' node ids.

    if (response.responseHeader.serviceResult != UA_STATUSCODE_GOOD) {
        const auto code = response.responseHeader.serviceResult;
        const auto bad =
            statusFrom(code, "reading " + std::to_string(nodes.size()) + " node(s)");
        UA_ReadResponse_clear(&response);
        if (fromUaStatus(code) == StatusCode::BadConnectionClosed ||
            fromUaStatus(code) == StatusCode::BadServerNotConnected) {
            setState(ConnectionState::Reconnecting, bad);
        }
        return bad;
    }

    std::vector<VQT> out(nodes.size());
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        if (!parsed[i]) {
            out[i].quality = StatusCode::BadNodeIdInvalid;
            continue;
        }
        if (i >= response.resultsSize) {
            // A server that returned fewer results than requested is not
            // trustworthy about which is which, so the tail is marked bad
            // rather than left looking Good-with-no-value.
            out[i].quality = StatusCode::BadUnexpectedError;
            continue;
        }
        out[i] = fromUaDataValue(response.results[i]);
    }

    UA_ReadResponse_clear(&response);
    impl_->bumpStats([](OpcUaStats& s) { ++s.reads; });
    return out;
}

// ---------------------------------------------------------------------------

Result<std::vector<Status>> OpcUaClientDriver::write(
    std::span<const driver::WriteRequest> requests) {
    if (const auto ready = requireConnected(); !ready) {
        return ready;
    }
    if (requests.empty()) {
        return std::vector<Status>{};
    }

    std::vector<Status> out(requests.size(),
                            Status{StatusCode::BadInternalError,
                                   std::string{kDriverId} + ": write not attempted"});

    std::vector<UA_WriteValue> toWrite;
    std::vector<UaNodeId> ids;
    std::vector<UaVariant> values;
    std::vector<std::size_t> slots;  ///< toWrite index -> requests index
    toWrite.reserve(requests.size());
    ids.reserve(requests.size());
    values.reserve(requests.size());

    for (std::size_t i = 0; i < requests.size(); ++i) {
        auto id = parseNodeId(requests[i].node.address);
        if (!id) {
            out[i] = id.status();
            continue;
        }
        auto encoded = toUaVariant(requests[i].value);
        if (!encoded) {
            out[i] = encoded.status();
            continue;
        }

        ids.push_back(std::move(*id));
        values.push_back(std::move(*encoded));

        UA_WriteValue entry;
        UA_WriteValue_init(&entry);
        entry.nodeId = *ids.back();
        entry.attributeId = UA_ATTRIBUTEID_VALUE;
        // Borrowed, not copied: the holder in `values` stays the owner until
        // the write service call has returned, which is why `values` is kept
        // alive alongside `toWrite` rather than being a temporary.
        entry.value.value = *values.back();
        entry.value.hasValue = true;
        toWrite.push_back(entry);
        slots.push_back(i);
    }

    if (toWrite.empty()) {
        return out;  // everything failed to parse or encode; statuses are set
    }

    UA_WriteRequest request;
    UA_WriteRequest_init(&request);
    request.nodesToWrite = toWrite.data();
    request.nodesToWriteSize = toWrite.size();

    UA_WriteResponse response = UA_Client_Service_write(impl_->client, request);

    if (response.responseHeader.serviceResult != UA_STATUSCODE_GOOD) {
        const auto bad = statusFrom(response.responseHeader.serviceResult, "writing");
        UA_WriteResponse_clear(&response);
        for (const std::size_t slot : slots) {
            out[slot] = bad;
        }
        return out;
    }

    for (std::size_t i = 0; i < slots.size(); ++i) {
        if (i >= response.resultsSize) {
            out[slots[i]] = Status{StatusCode::BadUnexpectedError,
                                   std::string{kDriverId} +
                                       ": the server returned fewer write results "
                                       "than requested"};
            continue;
        }
        const UA_StatusCode code = response.results[i];
        out[slots[i]] =
            code == UA_STATUSCODE_GOOD
                ? Status::ok()
                : statusFrom(code, "writing '" + requests[slots[i]].node.address + "'");
    }

    UA_WriteResponse_clear(&response);
    impl_->bumpStats([&](OpcUaStats& s) { s.writes += slots.size(); });
    return out;
}

// ---------------------------------------------------------------------------

Status OpcUaClientDriver::subscribe(std::span<const NodeRef> nodes,
                                    const driver::SubscribeOptions& options,
                                    driver::DataCallback callback) {
    if (const auto ready = requireConnected(); !ready) {
        return ready;
    }

    // Replaces the previous set, as the Modbus driver does and for the same
    // reason: the Connector re-subscribes wholesale on a config change.
    if (impl_->hasSubscription && impl_->subscriptionId != 0) {
        UA_Client_Subscriptions_deleteSingle(impl_->client, impl_->subscriptionId);
    }
    impl_->clearSubscription();

    impl_->callback = std::move(callback);
    impl_->options = options;

    if (nodes.empty()) {
        return Status::ok();
    }

    UA_CreateSubscriptionRequest subscriptionRequest =
        UA_CreateSubscriptionRequest_default();
    subscriptionRequest.requestedPublishingInterval =
        static_cast<UA_Double>(options.publishingInterval.count());

    const UA_CreateSubscriptionResponse subscriptionResponse =
        UA_Client_Subscriptions_create(impl_->client, subscriptionRequest, impl_.get(),
                                       nullptr, nullptr);
    if (subscriptionResponse.responseHeader.serviceResult != UA_STATUSCODE_GOOD) {
        const auto bad = statusFrom(subscriptionResponse.responseHeader.serviceResult,
                                    "creating a subscription");
        impl_->clearSubscription();
        return bad;
    }

    impl_->subscriptionId = subscriptionResponse.subscriptionId;
    impl_->hasSubscription = true;
    impl_->nodes.assign(nodes.begin(), nodes.end());

    // Monitored items are created one at a time rather than as a batch. The
    // batch API exists, but a batch hides WHICH node the server rejected, and a
    // subscription silently missing one tag is far worse to diagnose than a
    // refused subscribe naming it.
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        auto id = parseNodeId(nodes[i].address);
        if (!id) {
            UA_Client_Subscriptions_deleteSingle(impl_->client, impl_->subscriptionId);
            impl_->clearSubscription();
            return id.status();
        }

        UA_MonitoredItemCreateRequest itemRequest =
            UA_MonitoredItemCreateRequest_default(**id);
        itemRequest.requestedParameters.samplingInterval =
            static_cast<UA_Double>(options.publishingInterval.count());
        if (options.queueSize > 0) {
            itemRequest.requestedParameters.queueSize = options.queueSize;
            // Discard the OLDEST when the queue overflows, so a burst keeps its
            // most recent values rather than its first ones.
            itemRequest.requestedParameters.discardOldest = true;
        }

        // An absolute deadband is applied by the SERVER when it supports one,
        // which saves the bandwidth rather than filtering after paying for it.
        UA_DataChangeFilter filter;
        UA_DataChangeFilter_init(&filter);
        if (options.deadbandAbsolute > 0.0) {
            filter.trigger = UA_DATACHANGETRIGGER_STATUSVALUE;
            filter.deadbandType = static_cast<UA_UInt32>(UA_DEADBANDTYPE_ABSOLUTE);
            filter.deadbandValue = options.deadbandAbsolute;
            itemRequest.requestedParameters.filter.encoding = UA_EXTENSIONOBJECT_DECODED;
            itemRequest.requestedParameters.filter.content.decoded.type =
                &UA_TYPES[UA_TYPES_DATACHANGEFILTER];
            itemRequest.requestedParameters.filter.content.decoded.data = &filter;
        }

        const UA_MonitoredItemCreateResult itemResult =
            UA_Client_MonitoredItems_createDataChange(
                impl_->client, impl_->subscriptionId, UA_TIMESTAMPSTORETURN_BOTH,
                itemRequest, impl_.get(), onDataChange, nullptr);

        if (itemResult.statusCode != UA_STATUSCODE_GOOD) {
            const auto bad = statusFrom(itemResult.statusCode,
                                        "monitoring '" + nodes[i].address + "'");
            UA_Client_Subscriptions_deleteSingle(impl_->client, impl_->subscriptionId);
            impl_->clearSubscription();
            return bad;
        }

        impl_->itemToNode.emplace(itemResult.monitoredItemId, i);
    }

    // The initial value is delivered HERE, synchronously, rather than waiting
    // for UA's first publish.
    //
    // UA does send initial values on a new monitored item, but it sends them
    // through the subscription's publish cycle - so they arrive on a later
    // service() call, and a caller that subscribed and then asked "what is the
    // value?" would see nothing. The contract requires it on return and the
    // contract is right: without it a newly started Connector shows every tag
    // as having no value until it next changes, which on a stable process is
    // hours.
    //
    // A Read, not a wait: it runs on the datasource thread like every other
    // call here, and it is one service call for the whole node set.
    if (options.reportInitialValue && impl_->callback) {
        auto initial = read(impl_->nodes);
        if (initial) {
            impl_->callback(impl_->nodes, *initial);
        }
        // A failure is not fatal to the subscription: the monitored items are
        // live, so the next publish will deliver. It is the INITIAL value that
        // was missed, and reporting a failed subscribe would throw away a
        // working one.
    }

    return Status::ok();
}

Status OpcUaClientDriver::unsubscribeAll() {
    // Idempotent and safe with no subscription: a callback firing into a
    // destroyed host is a use-after-free, so this is not a nicety.
    if (impl_->client != nullptr && impl_->hasSubscription &&
        impl_->subscriptionId != 0) {
        UA_Client_Subscriptions_deleteSingle(impl_->client, impl_->subscriptionId);
    }
    impl_->clearSubscription();
    return Status::ok();
}

// ---------------------------------------------------------------------------

Status OpcUaClientDriver::service(std::chrono::milliseconds budget) {
    // Safe in every state: the host calls this unconditionally on every worker
    // iteration, including before the first connect.
    if (impl_->client == nullptr || state() == ConnectionState::Disconnected) {
        return Status::ok();
    }

    // THIS is where open62541 does its work and where it invokes the data-change
    // callback - on this thread, which is the datasource thread. That is how the
    // SPI's threading contract is satisfied by construction. The budget is
    // passed straight through as the iterate timeout, so the call returns when
    // the host said it should.
    const UA_StatusCode iterated =
        UA_Client_run_iterate(impl_->client, static_cast<UA_UInt32>(budget.count()));

    // Values staged by the callback are delivered HERE, after run_iterate has
    // returned - so the host's callback never runs while open62541 holds its own
    // internal state, and a host that calls back into the driver cannot reenter
    // it mid-iterate.
    if (!impl_->pendingRefs.empty() && impl_->callback) {
        impl_->callback(impl_->pendingRefs, impl_->pendingValues);
    }
    impl_->pendingRefs.clear();
    impl_->pendingValues.clear();

    if (iterated != UA_STATUSCODE_GOOD) {
        impl_->bumpStats([](OpcUaStats& s) { ++s.serviceFaults; });
        const auto bad = statusFrom(iterated, "servicing the client");
        // open62541 recovers its own session, so this is Reconnecting rather
        // than Faulted - and the state change is what the Connector reports
        // upward rather than a log line nobody reads.
        if (state() == ConnectionState::Connected) {
            setState(ConnectionState::Reconnecting, bad);
            impl_->bumpStats([](OpcUaStats& s) { ++s.reconnects; });
        }
        return Status::ok();
    }

    // The session recovered on its own.
    if (state() == ConnectionState::Reconnecting) {
        UA_SessionState sessionState{};
        UA_SecureChannelState channelState{};
        UA_Client_getState(impl_->client, &channelState, &sessionState, nullptr);
        if (sessionState == UA_SESSIONSTATE_ACTIVATED) {
            setState(ConnectionState::Connected);
        }
    }

    return Status::ok();
}

// ---------------------------------------------------------------------------

OpcUaStats OpcUaClientDriver::stats() const {
    const std::lock_guard lock{impl_->statsMutex};
    return impl_->stats;
}

}  // namespace otgate::drivers::opcua

// Control messages.
//
// Everything that is not a value batch. These are rare - a handshake per
// connection, a config push per change, a ping per few seconds - and they
// benefit from being self-describing, so they go over MessagePack (via
// nlohmann, already a dependency) rather than the hand-packed columnar layout
// the value path uses.
//
// That split is deliberate, and the frame header carries the body codec per
// frame so the two can evolve independently. Using one encoding for both would
// mean either paying MessagePack's per-field key overhead 50,000 times a second
// on the hot path, or hand-packing a config push whose shape changes every time
// an object kind gains a property.
//
// COMPATIBILITY RULE, which is the reason for MessagePack rather than a packed
// struct: a decoder ignores keys it does not know and supplies defaults for
// keys that are absent. So adding a field is a non-breaking change, and a newer
// Core can talk to an older Connector. This is the thing Ignition's Java
// serialization gave up, and why their 8.3 needs an explicit compatibility flag
// to speak to 8.1.

#ifndef OTGATE_WIRE_MESSAGES_HPP
#define OTGATE_WIRE_MESSAGES_HPP

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "otgate/common/status.hpp"
#include "otgate/model/object.hpp"
#include "otgate/model/vqt.hpp"
#include "otgate/wire/frame.hpp"

namespace otgate::wire {

// ---------------------------------------------------------------------------
// Handshake
// ---------------------------------------------------------------------------

/// Connector -> Core, first frame on the link.
struct Hello {
    /// Stable across restarts, so a Core can recognise a returning Connector
    /// and resume its session rather than treating it as new - which is what
    /// makes store-and-forward resumable across a Connector restart and not
    /// just across a dropped socket.
    std::string connectorId;

    std::string connectorName;
    std::string softwareVersion;
    std::string hostname;

    /// Codecs this build can use, best first.
    std::vector<BodyCodec> codecs;

    /// Driver ids this Connector has loaded. The Core refuses a config naming a
    /// driver the Connector does not have, with a message that says which -
    /// rather than pushing it and letting every datasource fault one by one.
    std::vector<std::string> drivers;

    /// The configVersion the Connector currently holds, so the Core can skip a
    /// push that would change nothing.
    std::uint64_t configVersion{0};

    /// How many samples are waiting in the spool. Diagnostic, and it tells the
    /// Core to expect a backfill burst before steady state.
    std::uint64_t spooledSamples{0};
};

/// Core -> Connector, in reply.
struct Welcome {
    std::string sessionId;
    std::string coreVersion;

    /// The codec agreed for this link, chosen from Hello's list.
    BodyCodec codec{BodyCodec::None};

    /// How often the Core expects a Ping. The Connector drives the heartbeat
    /// because it is the end that dialled out; the Core sets the rate because
    /// it is the end that has to hold the connections.
    std::chrono::milliseconds heartbeatInterval{10000};

    /// Largest value batch the Core will accept, in samples. Negotiated rather
    /// than fixed so a small Core is not overwhelmed by a large Connector.
    std::uint32_t maxBatchSamples{10000};

    /// Set when the Core is refusing the link. The Connector logs it and backs
    /// off rather than reconnecting in a tight loop.
    Status accepted{StatusCode::Good};
};

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

/// Core -> Connector: here is your configuration.
///
/// The whole subtree, not a delta. A Connector's config is small (one
/// Connector's datasources and source items), and a full push is
/// self-correcting: a Connector that missed an update converges on the next
/// one instead of applying a delta to the wrong base. Deltas would be smaller
/// and would make "what does this Connector actually have?" unanswerable.
struct ApplyConfig {
    std::uint64_t configVersion{0};
    std::vector<Object> objects;

    /// True when this is the complete configuration and the Connector should
    /// delete anything not in it. False for an additive push.
    bool authoritative{true};
};

struct ConfigAck {
    std::uint64_t configVersion{0};
    Status status{StatusCode::Good};

    /// Which objects could not be applied, and why. A partial failure has to
    /// name the objects: a Connector that refuses one datasource out of forty
    /// and reports only "failed" leaves an operator with nothing to act on.
    std::vector<std::pair<ObjectId, Status>> rejected;
};

// ---------------------------------------------------------------------------
// Data acknowledgement
// ---------------------------------------------------------------------------

/// Core -> Connector: everything at or below this sequence is durable.
///
/// "Durable" means written to MongoDB, not received. The Connector's spool
/// releases on this and nothing else, so a Core that crashes between receiving
/// a batch and writing it causes a re-send, not a loss.
struct ValueBatchAck {
    std::uint64_t throughSequence{0};
    Status status{StatusCode::Good};
};

// ---------------------------------------------------------------------------
// Northbound operations, Core -> Connector
// ---------------------------------------------------------------------------

struct WriteItem {
    ObjectId objectId;  ///< the SourceItem to write
    Variant value;
};

struct WriteRequestMessage {
    std::uint64_t requestId{0};
    std::vector<WriteItem> items;
};

struct WriteResponseMessage {
    std::uint64_t requestId{0};
    /// One status per item, in request order - the same rule as the driver SPI,
    /// for the same reason: a northbound client writing four setpoints has to
    /// learn which one failed.
    std::vector<Status> statuses;
};

struct ReadRequestMessage {
    std::uint64_t requestId{0};
    std::vector<ObjectId> objectIds;
};

struct ReadResponseMessage {
    std::uint64_t requestId{0};
    std::vector<VQT> values;  ///< one per request, in order
    Status status{StatusCode::Good};
};

struct BrowseRequestMessage {
    std::uint64_t requestId{0};
    ObjectId datasourceId;
    std::string parentAddress;  ///< empty for the datasource's root
    std::string cursor;
};

struct BrowsedNode {
    std::string address;
    std::string name;
    DataType type{DataType::Null};
    bool hasChildren{false};
    bool isValue{false};
    bool writable{false};
};

struct BrowseResponseMessage {
    std::uint64_t requestId{0};
    std::vector<BrowsedNode> nodes;
    std::string nextCursor;
    Status status{StatusCode::Good};
};

// ---------------------------------------------------------------------------
// Liveness
// ---------------------------------------------------------------------------

struct Ping {
    std::uint64_t token{0};
    /// Sender's clock, for round-trip measurement and for spotting a Connector
    /// whose clock is wrong - which matters, because its timestamps are what
    /// the archive is keyed on.
    Timestamp sentAt;
};

struct Pong {
    std::uint64_t token{0};
    Timestamp sentAt;     ///< echoed from the Ping
    Timestamp repliedAt;  ///< responder's clock
};

struct Bye {
    Status reason{StatusCode::Good};

    /// Whether the sender intends to come back. A planned shutdown tells the
    /// other end not to retry; a restart tells it to expect a reconnect and
    /// hold the session state.
    bool reconnecting{false};
};

// ---------------------------------------------------------------------------
// Encode / decode
// ---------------------------------------------------------------------------
//
// One pair per message. Each decode tolerates absent keys and ignores unknown
// ones, which is the compatibility rule above.

[[nodiscard]] std::vector<std::byte> encode(const Hello& message);
[[nodiscard]] std::vector<std::byte> encode(const Welcome& message);
[[nodiscard]] std::vector<std::byte> encode(const ApplyConfig& message);
[[nodiscard]] std::vector<std::byte> encode(const ConfigAck& message);
[[nodiscard]] std::vector<std::byte> encode(const ValueBatchAck& message);
[[nodiscard]] std::vector<std::byte> encode(const WriteRequestMessage& message);
[[nodiscard]] std::vector<std::byte> encode(const WriteResponseMessage& message);
[[nodiscard]] std::vector<std::byte> encode(const ReadRequestMessage& message);
[[nodiscard]] std::vector<std::byte> encode(const ReadResponseMessage& message);
[[nodiscard]] std::vector<std::byte> encode(const BrowseRequestMessage& message);
[[nodiscard]] std::vector<std::byte> encode(const BrowseResponseMessage& message);
[[nodiscard]] std::vector<std::byte> encode(const Ping& message);
[[nodiscard]] std::vector<std::byte> encode(const Pong& message);
[[nodiscard]] std::vector<std::byte> encode(const Bye& message);

[[nodiscard]] Result<Hello> decodeHello(std::span<const std::byte> body);
[[nodiscard]] Result<Welcome> decodeWelcome(std::span<const std::byte> body);
[[nodiscard]] Result<ApplyConfig> decodeApplyConfig(std::span<const std::byte> body);
[[nodiscard]] Result<ConfigAck> decodeConfigAck(std::span<const std::byte> body);
[[nodiscard]] Result<ValueBatchAck> decodeValueBatchAck(std::span<const std::byte> body);
[[nodiscard]] Result<WriteRequestMessage> decodeWriteRequest(
    std::span<const std::byte> body);
[[nodiscard]] Result<WriteResponseMessage> decodeWriteResponse(
    std::span<const std::byte> body);
[[nodiscard]] Result<ReadRequestMessage> decodeReadRequest(
    std::span<const std::byte> body);
[[nodiscard]] Result<ReadResponseMessage> decodeReadResponse(
    std::span<const std::byte> body);
[[nodiscard]] Result<BrowseRequestMessage> decodeBrowseRequest(
    std::span<const std::byte> body);
[[nodiscard]] Result<BrowseResponseMessage> decodeBrowseResponse(
    std::span<const std::byte> body);
[[nodiscard]] Result<Ping> decodePing(std::span<const std::byte> body);
[[nodiscard]] Result<Pong> decodePong(std::span<const std::byte> body);
[[nodiscard]] Result<Bye> decodeBye(std::span<const std::byte> body);

/// The MessageType a given message struct travels as, so a caller cannot pair
/// the wrong type with the wrong body.
template<typename T>
struct MessageTraits;

// clang-format off
template<> struct MessageTraits<Hello>                { static constexpr MessageType kType = MessageType::Hello; };
template<> struct MessageTraits<Welcome>              { static constexpr MessageType kType = MessageType::Welcome; };
template<> struct MessageTraits<ApplyConfig>          { static constexpr MessageType kType = MessageType::ApplyConfig; };
template<> struct MessageTraits<ConfigAck>            { static constexpr MessageType kType = MessageType::ConfigAck; };
template<> struct MessageTraits<ValueBatchAck>        { static constexpr MessageType kType = MessageType::ValueBatchAck; };
template<> struct MessageTraits<WriteRequestMessage>  { static constexpr MessageType kType = MessageType::WriteRequest; };
template<> struct MessageTraits<WriteResponseMessage> { static constexpr MessageType kType = MessageType::WriteResponse; };
template<> struct MessageTraits<ReadRequestMessage>   { static constexpr MessageType kType = MessageType::ReadRequest; };
template<> struct MessageTraits<ReadResponseMessage>  { static constexpr MessageType kType = MessageType::ReadResponse; };
template<> struct MessageTraits<BrowseRequestMessage> { static constexpr MessageType kType = MessageType::BrowseRequest; };
template<> struct MessageTraits<BrowseResponseMessage>{ static constexpr MessageType kType = MessageType::BrowseResponse; };
template<> struct MessageTraits<Ping>                 { static constexpr MessageType kType = MessageType::Ping; };
template<> struct MessageTraits<Pong>                 { static constexpr MessageType kType = MessageType::Pong; };
template<> struct MessageTraits<Bye>                  { static constexpr MessageType kType = MessageType::Bye; };
// clang-format on

/// Build a ready-to-send frame from any control message.
template<typename T>
[[nodiscard]] Result<Frame> frameFor(const T& message,
                                     BodyCodec codec = BodyCodec::None) {
    const auto body = encode(message);
    return makeFrame(MessageTraits<T>::kType, body, codec);
}

}  // namespace otgate::wire

#endif  // OTGATE_WIRE_MESSAGES_HPP

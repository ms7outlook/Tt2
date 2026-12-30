// The Core <-> Connector session.
//
// One TCP connection, framed, with a handshake, heartbeats, and reconnect with
// backoff. Both ends use this class; which end dials is a configuration choice,
// not a different implementation.
//
// WHO DIALS WHOM, AND WHY IT IS THIS WAY ROUND. The Connector LISTENS and the
// Core CONNECTS - the same shape inmation uses, where the Connector listens on
// 6510 and the Core dials in. It looks backwards: the Connector is the edge
// device and the Core is the server. It is right because of what a plant
// firewall allows. A Connector sits on the process network; a Core sits in IT.
// Getting one inbound rule approved into the process network, to one port on
// one host, is a conversation a plant will have. Getting outbound rules for
// every Connector to reach a server in IT is a different and much longer
// conversation. One inbound rule per Connector beats N outbound rules, and the
// Relay exists for the segments where even that is refused.
//
// THREADING: one io_context, and every callback runs on whatever thread is
// running it. Callers that need their own thread affinity post to their own
// executor. Session does not spawn threads - a library that starts threads
// behind a caller's back is a library that cannot be composed.

#ifndef OTGATE_WIRE_SESSION_HPP
#define OTGATE_WIRE_SESSION_HPP

#include <chrono>
#include <functional>
#include <memory>
#include <string>

#include "otgate/common/status.hpp"
#include "otgate/wire/codec_values.hpp"
#include "otgate/wire/frame.hpp"
#include "otgate/wire/messages.hpp"

namespace otgate::wire {

enum class SessionState : std::uint8_t {
    Idle,         ///< constructed, nothing started
    Listening,    ///< waiting for the peer to dial in
    Connecting,   ///< dialling out
    Handshaking,  ///< TCP up, Hello/Welcome in flight
    Established,  ///< ready for data
    Closing,      ///< Bye sent or received
    Closed,
};

[[nodiscard]] std::string_view sessionStateName(SessionState state) noexcept;

enum class SessionRole : std::uint8_t {
    /// Listens, sends Hello, produces value batches. A Connector.
    Producer,
    /// Dials in, replies Welcome, consumes value batches. A Core.
    Consumer,
};

struct SessionConfig {
    SessionRole role{SessionRole::Producer};

    /// For a Producer: the address to listen on. For a Consumer: the peer to
    /// dial.
    std::string host{"0.0.0.0"};
    std::uint16_t port{6510};

    /// Identity sent in Hello. Required for a Producer.
    std::string connectorId;
    std::string connectorName;
    std::string hostname;

    /// Driver ids this Connector can host, sent in Hello.
    ///
    /// The Core needs this to refuse a configuration naming a driver that is
    /// not installed here - and say which - rather than pushing it and watching
    /// each datasource fault separately with no indication they share a cause.
    std::vector<std::string> drivers;

    /// How many samples are already spooled, sent in Hello so a returning
    /// Connector tells the Core there is a backfill coming before it arrives.
    std::function<std::uint64_t()> spooledSamples;

    /// Reconnect backoff. Doubles from initial to max, with jitter, so a Core
    /// restarting does not get every Connector dialling in on the same
    /// millisecond - which is how a thundering herd turns a brief restart into
    /// an outage.
    std::chrono::milliseconds reconnectInitial{1000};
    std::chrono::milliseconds reconnectMax{60000};

    /// How long to wait for a Welcome before giving up on the link. A TCP
    /// connection that establishes and then goes quiet is the common failure
    /// behind a firewall that accepts SYN and drops the rest.
    std::chrono::milliseconds handshakeTimeout{15000};

    /// Missing this many consecutive heartbeats closes the link. Two, not one,
    /// because a single missed heartbeat is normal on a loaded network and
    /// tearing down a working session for it costs a reconnect and a spool
    /// replay.
    int missedHeartbeatsBeforeClose{2};
};

/// Everything the owner of a session needs to be told. Every handler is
/// optional; an absent one means "I do not care about this message", and the
/// session replies with BadNotSupported where a reply is required rather than
/// silently dropping it.
struct SessionHandlers {
    std::function<void(SessionState, const Status&)> onStateChanged;

    /// Consumer side.
    std::function<Welcome(const Hello&)> onHello;
    std::function<Status(const ValueBatchMessage&)> onValueBatch;
    std::function<void(const ConfigAck&)> onConfigAck;
    std::function<void(const WriteResponseMessage&)> onWriteResponse;
    std::function<void(const BrowseResponseMessage&)> onBrowseResponse;
    std::function<void(const ReadResponseMessage&)> onReadResponse;

    /// Producer side.
    std::function<void(const Welcome&)> onWelcome;
    std::function<ConfigAck(const ApplyConfig&)> onApplyConfig;
    std::function<void(const ValueBatchAck&)> onValueBatchAck;
    std::function<WriteResponseMessage(const WriteRequestMessage&)> onWriteRequest;
    std::function<BrowseResponseMessage(const BrowseRequestMessage&)> onBrowseRequest;
    std::function<ReadResponseMessage(const ReadRequestMessage&)> onReadRequest;

    /// Both.
    std::function<void(const Bye&, bool peerInitiated)> onBye;
};

struct SessionStats {
    std::uint64_t framesSent{0};
    std::uint64_t framesReceived{0};
    std::uint64_t bytesSent{0};
    std::uint64_t bytesReceived{0};
    std::uint64_t connects{0};
    std::uint64_t reconnects{0};
    std::uint64_t protocolErrors{0};
    std::uint64_t unknownFramesSkipped{0};
    std::chrono::milliseconds lastRoundTrip{0};
};

/// An opaque io_context, so this header does not drag Asio into every
/// translation unit that mentions a session. Asio's headers are large enough
/// that including them everywhere is a measurable build cost.
class IoContext {
public:
    IoContext();
    ~IoContext();

    IoContext(const IoContext&) = delete;
    IoContext& operator=(const IoContext&) = delete;
    IoContext(IoContext&&) = delete;
    IoContext& operator=(IoContext&&) = delete;

    /// Run until stopped. Call from as many threads as wanted; one is enough
    /// for a Connector, and a Core serving many Connectors benefits from more.
    void run();

    /// Run whatever is ready and return. For a caller driving its own loop, and
    /// for tests, which must not block.
    std::size_t poll();

    /// Run for at most @p duration. The form a test actually wants: advance the
    /// session without a sleep and without blocking forever if a message never
    /// arrives.
    std::size_t runFor(std::chrono::milliseconds duration);

    void stop();
    [[nodiscard]] bool stopped() const;
    void restart();

    struct Impl;
    [[nodiscard]] Impl& impl() noexcept { return *impl_; }

private:
    std::unique_ptr<Impl> impl_;
};

class Session {
public:
    Session(IoContext& io, SessionConfig config, SessionHandlers handlers);
    ~Session();

    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    Session(Session&&) = delete;
    Session& operator=(Session&&) = delete;

    /// Start listening (Producer) or dialling (Consumer).
    [[nodiscard]] Status start();

    /// Send Bye and close. Does not reconnect afterwards.
    void stop(const Status& reason = Status::ok());

    [[nodiscard]] SessionState state() const noexcept;
    [[nodiscard]] SessionStats stats() const;

    /// The codec agreed in the handshake.
    [[nodiscard]] BodyCodec codec() const noexcept;

    /// Largest batch the peer will accept, from Welcome.
    [[nodiscard]] std::uint32_t maxBatchSamples() const noexcept;

    /// Send a value batch. Producer only, and only once Established.
    [[nodiscard]] Status sendValueBatch(const ValueBatchMessage& batch,
                                        bool requestAck = true);

    /// Send any control message.
    template<typename T>
    [[nodiscard]] Status send(const T& message) {
        auto frame = frameFor(message, codec());
        if (!frame) {
            return frame.status();
        }
        return sendFrame(*frame);
    }

    /// The port actually bound. Differs from config.port when the config asked
    /// for 0, which is how a test gets a free port without racing another test
    /// for a fixed one.
    [[nodiscard]] std::uint16_t boundPort() const noexcept;

private:
    [[nodiscard]] Status sendFrame(const Frame& frame);

    struct Impl;
    std::shared_ptr<Impl> impl_;
};

}  // namespace otgate::wire

#endif  // OTGATE_WIRE_SESSION_HPP

#include "otgate/wire/session.hpp"

#include <atomic>
#include <deque>
#include <mutex>
#include <random>

#if OTGATE_ASIO_BOOST
#include <boost/asio.hpp>
namespace otgate_asio = boost::asio;
using otgate_error_code = boost::system::error_code;
#else
#include <asio.hpp>
namespace otgate_asio = asio;
using otgate_error_code = std::error_code;
#endif

#include "otgate/common/log.hpp"
#include "otgate/common/version.hpp"
#include "otgate/wire/compression.hpp"

namespace otgate::wire {
namespace {

using tcp = otgate_asio::ip::tcp;

[[nodiscard]] Status fromAsio(const otgate_error_code& ec, std::string_view what) {
    if (!ec) {
        return Status::ok();
    }
    // Mapped to UA codes so the whole system speaks one status vocabulary: a
    // northbound client sees BadNoCommunication whether the break was in a
    // driver or on this link.
    StatusCode code = StatusCode::BadCommunicationError;
    if (ec == otgate_asio::error::connection_refused) {
        code = StatusCode::BadConnectionRejected;
    } else if (ec == otgate_asio::error::eof ||
               ec == otgate_asio::error::connection_reset) {
        code = StatusCode::BadConnectionClosed;
    } else if (ec == otgate_asio::error::timed_out) {
        code = StatusCode::BadTimeout;
    } else if (ec == otgate_asio::error::operation_aborted) {
        code = StatusCode::BadShutdown;
    } else if (ec == otgate_asio::error::host_not_found ||
               ec == otgate_asio::error::host_unreachable ||
               ec == otgate_asio::error::network_unreachable) {
        code = StatusCode::BadNoCommunication;
    }
    return Status{code, std::string{what} + ": " + ec.message()};
}

}  // namespace

std::string_view sessionStateName(SessionState state) noexcept {
    switch (state) {
        case SessionState::Idle: return "Idle";
        case SessionState::Listening: return "Listening";
        case SessionState::Connecting: return "Connecting";
        case SessionState::Handshaking: return "Handshaking";
        case SessionState::Established: return "Established";
        case SessionState::Closing: return "Closing";
        case SessionState::Closed: return "Closed";
    }
    return "Unknown";
}

// ---------------------------------------------------------------------------
// IoContext
// ---------------------------------------------------------------------------

struct IoContext::Impl {
    otgate_asio::io_context context;
};

IoContext::IoContext() : impl_(std::make_unique<Impl>()) {}
IoContext::~IoContext() = default;

void IoContext::run() {
    impl_->context.run();
}

std::size_t IoContext::poll() {
    return impl_->context.poll();
}

std::size_t IoContext::runFor(std::chrono::milliseconds duration) {
    // run_for leaves the context stopped when it hits the deadline, and a
    // stopped context silently discards every subsequent handler. Restarting
    // here is what makes repeated runFor calls - the shape every test uses -
    // actually work rather than appearing to hang.
    if (impl_->context.stopped()) {
        impl_->context.restart();
    }
    const std::size_t handled = impl_->context.run_for(duration);
    impl_->context.restart();
    return handled;
}

void IoContext::stop() {
    impl_->context.stop();
}

bool IoContext::stopped() const {
    return impl_->context.stopped();
}

void IoContext::restart() {
    impl_->context.restart();
}

// ---------------------------------------------------------------------------
// Session
// ---------------------------------------------------------------------------

struct Session::Impl : std::enable_shared_from_this<Session::Impl> {
    Impl(otgate_asio::io_context& context, SessionConfig cfg, SessionHandlers hnd)
        : io(context),
          config(std::move(cfg)),
          handlers(std::move(hnd)),
          socket(context),
          acceptor(context),
          handshakeTimer(context),
          heartbeatTimer(context),
          reconnectTimer(context),
          backoff(config.reconnectInitial) {}

    otgate_asio::io_context& io;
    SessionConfig config;
    SessionHandlers handlers;

    tcp::socket socket;
    tcp::acceptor acceptor;
    otgate_asio::steady_timer handshakeTimer;
    otgate_asio::steady_timer heartbeatTimer;
    otgate_asio::steady_timer reconnectTimer;

    std::atomic<SessionState> state{SessionState::Idle};
    std::atomic<bool> stopping{false};
    BodyCodec codec{BodyCodec::None};
    std::uint32_t maxBatch{10000};
    std::uint16_t bound{0};
    std::chrono::milliseconds backoff;
    int missedHeartbeats{0};
    std::uint64_t pingToken{0};
    std::chrono::steady_clock::time_point pingSentAt;

    /// Read buffers. One header-sized array, then a body buffer sized from the
    /// header - which is why the header's limits are validated first.
    std::array<std::byte, kFrameHeaderSize> headerBuffer{};
    std::vector<std::byte> bodyBuffer;

    /// Write queue, so concurrent sends from a caller's thread and from a
    /// handler cannot interleave two frames on the wire. Asio permits only one
    /// outstanding async_write per socket, and violating that produces a
    /// corrupt stream rather than an error.
    mutable std::mutex writeMutex;
    std::deque<std::vector<std::byte>> writeQueue;
    bool writing{false};

    mutable std::mutex statsMutex;
    SessionStats stats;

    [[nodiscard]] static std::shared_ptr<spdlog::logger> log() {
        return ::otgate::log::get("wire.session");
    }

    void setState(SessionState next, const Status& reason = Status::ok()) {
        const SessionState previous = state.exchange(next);
        if (previous == next) {
            return;
        }
        log()->debug("session {} -> {}{}", sessionStateName(previous),
                     sessionStateName(next),
                     reason ? std::string{} : ": " + reason.toString());
        if (handlers.onStateChanged) {
            handlers.onStateChanged(next, reason);
        }
    }

    // --- lifecycle -------------------------------------------------------

    [[nodiscard]] Status startListening() {
        otgate_error_code ec;
        const auto address = otgate_asio::ip::make_address(config.host, ec);
        if (ec) {
            return Status{
                StatusCode::BadConfigurationError,
                "cannot parse listen address '" + config.host + "': " + ec.message()};
        }
        const tcp::endpoint endpoint{address, config.port};

        acceptor.open(endpoint.protocol(), ec);
        if (ec) {
            return fromAsio(ec, "opening the listen socket");
        }
        acceptor.set_option(tcp::acceptor::reuse_address(true), ec);
        acceptor.bind(endpoint, ec);
        if (ec) {
            return fromAsio(ec,
                            "binding " + config.host + ":" + std::to_string(config.port));
        }
        acceptor.listen(tcp::socket::max_listen_connections, ec);
        if (ec) {
            return fromAsio(ec, "listening");
        }
        bound = acceptor.local_endpoint(ec).port();

        setState(SessionState::Listening);
        accept();
        return Status::ok();
    }

    void accept() {
        acceptor.async_accept(
            socket, [self = shared_from_this()](const otgate_error_code& ec) {
                if (self->stopping.load()) {
                    return;
                }
                if (ec) {
                    if (ec != otgate_asio::error::operation_aborted) {
                        // A real failure - the listener itself is unhappy (out
                        // of descriptors, say). Retried on a timer rather than
                        // immediately, which would spin a core at 100% for as
                        // long as the cause lasts.
                        self->log()->warn("session: accept failed: {}", ec.message());
                        self->reconnectTimer.expires_after(self->backoff);
                        self->backoff =
                            std::min(self->config.reconnectMax, self->backoff * 2);
                        self->reconnectTimer.async_wait(
                            [self](const otgate_error_code& timerEc) {
                                if (timerEc || self->stopping.load()) {
                                    return;
                                }
                                self->accept();
                            });
                    }
                    return;
                }
                {
                    const std::lock_guard lock{self->statsMutex};
                    ++self->stats.connects;
                }
                self->onConnected();
            });
    }

    [[nodiscard]] Status startConnecting() {
        setState(SessionState::Connecting);
        auto resolver = std::make_shared<tcp::resolver>(io);
        resolver->async_resolve(
            config.host, std::to_string(config.port),
            [self = shared_from_this(), resolver](
                const otgate_error_code& ec,
                const tcp::resolver::results_type& endpoints) {
                if (self->stopping.load()) {
                    return;
                }
                if (ec) {
                    self->scheduleReconnect(
                        fromAsio(ec, "resolving " + self->config.host));
                    return;
                }
                otgate_asio::async_connect(
                    self->socket, endpoints,
                    [self](const otgate_error_code& connectEc, const tcp::endpoint&) {
                        if (self->stopping.load()) {
                            return;
                        }
                        if (connectEc) {
                            self->scheduleReconnect(fromAsio(connectEc, "connecting"));
                            return;
                        }
                        {
                            const std::lock_guard lock{self->statsMutex};
                            ++self->stats.connects;
                        }
                        self->onConnected();
                    });
            });
        return Status::ok();
    }

    void onConnected() {
        otgate_error_code ec;
        // Nagle off. Frames here are small and latency-sensitive - a write
        // delayed 40 ms waiting for more data turns every northbound write into
        // a visibly slow setpoint.
        socket.set_option(tcp::no_delay(true), ec);

        backoff = config.reconnectInitial;
        missedHeartbeats = 0;
        setState(SessionState::Handshaking);

        // A connection that establishes and then goes quiet is the signature of
        // a firewall accepting SYN and dropping the rest, so the handshake is
        // on a timer from the moment the socket is up.
        handshakeTimer.expires_after(config.handshakeTimeout);
        handshakeTimer.async_wait([self = shared_from_this()](
                                      const otgate_error_code& timerEc) {
            if (timerEc || self->stopping.load()) {
                return;
            }
            if (self->state.load() == SessionState::Handshaking) {
                self->fail(Status{
                    StatusCode::BadTimeout,
                    "no handshake within " +
                        std::to_string(self->config.handshakeTimeout.count()) + " ms"});
            }
        });

        readHeader();

        if (config.role == SessionRole::Producer) {
            Hello hello;
            hello.connectorId = config.connectorId;
            hello.connectorName = config.connectorName;
            hello.hostname = config.hostname;
            hello.softwareVersion = std::string{otgate::kVersion};
            hello.codecs = supportedCodecs();
            hello.drivers = config.drivers;
            // configVersion is left at 0: the Connector does not persist its
            // configuration, so a reconnecting one always wants a fresh push. A
            // stale version number here would invite the Core to skip it.
            if (config.spooledSamples) {
                hello.spooledSamples = config.spooledSamples();
            }
            // Hello itself goes uncompressed: the codec is what it negotiates,
            // so compressing it with the codec it is proposing is circular.
            if (auto frame = frameFor(hello, BodyCodec::None); frame) {
                enqueue(serialize(*frame));
            }
        }
    }

    void fail(const Status& reason) {
        otgate_error_code ec;
        socket.close(ec);
        handshakeTimer.cancel();
        heartbeatTimer.cancel();

        {
            const std::lock_guard lock{writeMutex};
            writeQueue.clear();
            writing = false;
        }

        if (stopping.load()) {
            setState(SessionState::Closed, reason);
            return;
        }
        scheduleReconnect(reason);
    }

    void scheduleReconnect(const Status& reason) {
        if (stopping.load()) {
            setState(SessionState::Closed, reason);
            return;
        }
        setState(SessionState::Closed, reason);

        // A listener has nothing to back off FROM.
        //
        // Backoff exists so a dialler does not hammer a peer that is down. The
        // Producer is not dialling: its acceptor never stopped listening, and
        // the only thing a delay here achieves is holding a returning Core in
        // the TCP backlog until the timer fires - up to reconnectMax, which is
        // a minute. The Core's connect succeeds at the OS level and then
        // nothing answers it, so the outage outlives the thing that caused it.
        //
        // So the socket is replaced and the accept re-armed at once. An accept
        // that FAILS still backs off, in its own error path, because that is a
        // real failure to retry rather than a peer going away.
        if (config.role == SessionRole::Producer) {
            socket = tcp::socket{io};
            setState(SessionState::Listening);
            accept();
            backoff = config.reconnectInitial;
            return;
        }

        // Jitter, so a Core restart does not bring every Connector back on the
        // same millisecond. +/-20% is enough to spread a few hundred
        // reconnects across a second without making the backoff unpredictable.
        thread_local std::mt19937 g_rng{std::random_device{}()};
        std::uniform_real_distribution<double> jitter{0.8, 1.2};
        const auto wait = std::chrono::milliseconds{static_cast<std::int64_t>(
            static_cast<double>(backoff.count()) * jitter(g_rng))};

        log()->info("session: reconnecting in {} ms after {}", wait.count(),
                    reason.toString());

        reconnectTimer.expires_after(wait);
        reconnectTimer.async_wait(
            [self = shared_from_this()](const otgate_error_code& ec) {
                if (ec || self->stopping.load()) {
                    return;
                }
                {
                    const std::lock_guard lock{self->statsMutex};
                    ++self->stats.reconnects;
                }
                self->socket = tcp::socket{self->io};
                if (self->config.role == SessionRole::Producer) {
                    self->accept();
                    self->setState(SessionState::Listening);
                } else {
                    static_cast<void>(self->startConnecting());
                }
            });

        backoff = std::min(config.reconnectMax, backoff * 2);
    }

    // --- reading ---------------------------------------------------------

    // NOLINTBEGIN(misc-no-recursion) - readHeader -> readBody -> dispatch ->
    // readHeader is the read loop, and it is not recursion: each step is an
    // async completion handler, so the stack unwinds through the io_context
    // between them. The chain cannot grow the stack however long the session
    // lasts.
    void readHeader() {
        otgate_asio::async_read(
            socket, otgate_asio::buffer(headerBuffer),
            [self = shared_from_this()](const otgate_error_code& ec, std::size_t) {
                if (self->stopping.load()) {
                    return;
                }
                if (ec) {
                    self->fail(fromAsio(ec, "reading a frame header"));
                    return;
                }

                // Validated before anything is sized from it. A hostile length
                // must cost a comparison, not an allocation.
                auto header = decodeHeader(self->headerBuffer);
                if (!header) {
                    const std::lock_guard lock{self->statsMutex};
                    ++self->stats.protocolErrors;
                    self->fail(header.status());
                    return;
                }

                if (header->bodyLength == 0) {
                    self->dispatch(*header, {});
                    return;
                }
                self->bodyBuffer.assign(header->bodyLength, std::byte{});
                self->readBody(*header);
            });
    }

    void readBody(const FrameHeader& header) {
        otgate_asio::async_read(
            socket, otgate_asio::buffer(bodyBuffer),
            [self = shared_from_this(), header](const otgate_error_code& ec,
                                                std::size_t transferred) {
                if (self->stopping.load()) {
                    return;
                }
                if (ec) {
                    self->fail(fromAsio(ec, "reading a frame body"));
                    return;
                }
                {
                    const std::lock_guard lock{self->statsMutex};
                    self->stats.bytesReceived += kFrameHeaderSize + transferred;
                    ++self->stats.framesReceived;
                }
                auto body = decodeBody(header, self->bodyBuffer);
                if (!body) {
                    const std::lock_guard lock{self->statsMutex};
                    ++self->stats.protocolErrors;
                    self->fail(body.status());
                    return;
                }
                self->dispatch(header, *body);
            });
    }

    void dispatch(const FrameHeader& header, std::span<const std::byte> body) {
        // An unknown type is skipped by its length rather than treated as an
        // error: that is what makes adding a message type a non-breaking
        // change. The frame has already been consumed, so the stream stays in
        // sync.
        if (!isKnownMessageType(header.type)) {
            const std::lock_guard lock{statsMutex};
            ++stats.unknownFramesSkipped;
            readHeader();
            return;
        }

        const Status handled = handle(header, body);
        if (!handled) {
            fail(handled);
            return;
        }
        if (state.load() != SessionState::Closed) {
            readHeader();
        }
    }

    [[nodiscard]] Status handle(const FrameHeader& header,
                                std::span<const std::byte> body);

    // --- writing ---------------------------------------------------------

    /// Close the socket, the acceptor and every timer. MUST run on the
    /// io_context: see ~Session for why. Idempotent, so it is safe from both
    /// the posted teardown and ~Impl.
    void teardown() noexcept {
        // The sockets take an error_code and do not throw. The timers have no
        // such overload here - we build with BOOST_ASIO_NO_DEPRECATED, which
        // removes basic_waitable_timer::cancel(error_code&) - so the throwing
        // form is the only one available and the catch has to stay.
        //
        // It is deliberately empty, which is what the suppression below is for.
        // This function runs from a destructor and from a posted handler and is
        // noexcept; there is nothing it could usefully do with a failure, and
        // nothing safe it could call to report one. A socket or timer that could
        // not be closed is released by the kernel at process exit regardless.
        otgate_error_code ec;
        socket.close(ec);
        acceptor.close(ec);
        try {
            handshakeTimer.cancel();
            heartbeatTimer.cancel();
            reconnectTimer.cancel();
            // NOLINTNEXTLINE(bugprone-empty-catch)
        } catch (...) {
        }
    }

    ~Impl() {
        // Reached only when the last handler holding this Impl has released it,
        // so nothing can be inside an async operation on these sockets now.
        // This is the path that actually closes when the io_context stopped
        // before ~Session's post could run.
        teardown();
    }

    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    void enqueue(std::vector<std::byte> bytes) {
        bool startWrite = false;
        {
            const std::lock_guard lock{writeMutex};
            writeQueue.push_back(std::move(bytes));
            if (!writing) {
                writing = true;
                startWrite = true;
            }
        }
        if (startWrite) {
            writeNext();
        }
    }

    void writeNext() {
        std::vector<std::byte>* front = nullptr;
        {
            const std::lock_guard lock{writeMutex};
            if (writeQueue.empty()) {
                writing = false;
                return;
            }
            front = &writeQueue.front();
        }

        otgate_asio::async_write(socket, otgate_asio::buffer(*front),
                                 [self = shared_from_this()](const otgate_error_code& ec,
                                                             std::size_t transferred) {
                                     if (self->stopping.load()) {
                                         return;
                                     }
                                     if (ec) {
                                         self->fail(fromAsio(ec, "writing a frame"));
                                         return;
                                     }
                                     {
                                         const std::lock_guard lock{self->statsMutex};
                                         self->stats.bytesSent += transferred;
                                         ++self->stats.framesSent;
                                     }
                                     {
                                         const std::lock_guard lock{self->writeMutex};
                                         self->writeQueue.pop_front();
                                     }
                                     self->writeNext();
                                 });
    }
    // NOLINTEND(misc-no-recursion)

    // --- heartbeat --------------------------------------------------------

    void armHeartbeat(std::chrono::milliseconds interval) {
        heartbeatTimer.expires_after(interval);
        heartbeatTimer.async_wait(
            [self = shared_from_this(), interval](const otgate_error_code& ec) {
                if (ec || self->stopping.load()) {
                    return;
                }
                if (self->state.load() != SessionState::Established) {
                    return;
                }

                // Two missed heartbeats, not one: a single miss is normal on a
                // loaded network, and tearing down a working session for it
                // costs a reconnect and a spool replay for nothing.
                if (self->missedHeartbeats >= self->config.missedHeartbeatsBeforeClose) {
                    self->fail(Status{StatusCode::BadNoCommunication,
                                      "peer missed " +
                                          std::to_string(self->missedHeartbeats) +
                                          " heartbeats"});
                    return;
                }

                Ping ping;
                ping.token = ++self->pingToken;
                ping.sentAt = Timestamp::now();
                self->pingSentAt = std::chrono::steady_clock::now();
                ++self->missedHeartbeats;
                if (auto frame = frameFor(ping, self->codec); frame) {
                    self->enqueue(serialize(*frame));
                }
                self->armHeartbeat(interval);
            });
    }
};

// ---------------------------------------------------------------------------

Status Session::Impl::handle(const FrameHeader& header, std::span<const std::byte> body) {
    switch (header.type) {
        case MessageType::Hello: {
            if (config.role != SessionRole::Consumer) {
                return Status{StatusCode::BadInvalidState,
                              "a Producer received a Hello; both ends think they "
                              "are Connectors"};
            }
            auto hello = decodeHello(body);
            if (!hello) {
                return hello.status();
            }

            Welcome welcome;
            welcome.coreVersion = std::string{otgate::kVersion};
            welcome.sessionId = hello->connectorId;
            if (handlers.onHello) {
                welcome = handlers.onHello(*hello);
            }
            // The codec is settled here and nowhere else, from what the peer
            // actually offered - so a Core that gained zstd starts using it
            // without any Connector being reconfigured.
            welcome.codec = negotiateCodec(hello->codecs);

            if (auto frame = frameFor(welcome, BodyCodec::None); frame) {
                enqueue(serialize(*frame));
            }

            if (!welcome.accepted) {
                return Status::ok();  // the Bye path closes it
            }
            codec = welcome.codec;
            maxBatch = welcome.maxBatchSamples;
            handshakeTimer.cancel();
            setState(SessionState::Established);
            armHeartbeat(welcome.heartbeatInterval);
            return Status::ok();
        }

        case MessageType::Welcome: {
            if (config.role != SessionRole::Producer) {
                return Status{StatusCode::BadInvalidState,
                              "a Consumer received a Welcome"};
            }
            auto welcome = decodeWelcome(body);
            if (!welcome) {
                return welcome.status();
            }
            if (!welcome->accepted) {
                // A refusal is reported as itself rather than as a connection
                // error, so the Connector logs why and backs off instead of
                // dialling in again immediately.
                return welcome->accepted;
            }
            codec = welcome->codec;
            maxBatch = welcome->maxBatchSamples;
            handshakeTimer.cancel();
            setState(SessionState::Established);
            if (handlers.onWelcome) {
                handlers.onWelcome(*welcome);
            }
            armHeartbeat(welcome->heartbeatInterval);
            return Status::ok();
        }

        case MessageType::ApplyConfig: {
            // Named for what it is rather than `config`, which shadows Impl's
            // own session configuration - two different things one letter
            // apart is how the wrong one gets read.
            auto pushed = decodeApplyConfig(body);
            if (!pushed) {
                return pushed.status();
            }
            ConfigAck ack;
            ack.configVersion = pushed->configVersion;
            if (handlers.onApplyConfig) {
                ack = handlers.onApplyConfig(*pushed);
            } else {
                ack.status = Status{StatusCode::BadNotSupported,
                                    "this end does not apply configuration"};
            }
            if (auto frame = frameFor(ack, codec); frame) {
                enqueue(serialize(*frame));
            }
            return Status::ok();
        }

        case MessageType::ConfigAck: {
            auto ack = decodeConfigAck(body);
            if (!ack) {
                return ack.status();
            }
            if (handlers.onConfigAck) {
                handlers.onConfigAck(*ack);
            }
            return Status::ok();
        }

        case MessageType::ValueBatch: {
            auto batch = decodeValueBatch(body);
            if (!batch) {
                return batch.status();
            }
            Status outcome{StatusCode::BadNotSupported,
                           "this end does not accept value batches"};
            if (handlers.onValueBatch) {
                outcome = handlers.onValueBatch(*batch);
            }

            // Acked only when the handler says the batch is durable. A Core
            // that acked on receipt would let the Connector drop its copy
            // before MongoDB had it, and a crash in between would be a
            // permanent gap.
            if (header.hasFlag(FrameFlag::AckRequested)) {
                ValueBatchAck ack;
                ack.status = outcome;
                ack.throughSequence = outcome ? batch->sequence : 0;
                if (auto frame = frameFor(ack, codec); frame) {
                    enqueue(serialize(*frame));
                }
            }
            return Status::ok();
        }

        case MessageType::ValueBatchAck: {
            auto ack = decodeValueBatchAck(body);
            if (!ack) {
                return ack.status();
            }
            if (handlers.onValueBatchAck) {
                handlers.onValueBatchAck(*ack);
            }
            return Status::ok();
        }

        case MessageType::WriteRequest: {
            auto request = decodeWriteRequest(body);
            if (!request) {
                return request.status();
            }
            WriteResponseMessage response;
            response.requestId = request->requestId;
            if (handlers.onWriteRequest) {
                response = handlers.onWriteRequest(*request);
            } else {
                // One refusal per item, not one for the batch: the caller's
                // response handler indexes by position.
                response.statuses.assign(
                    request->items.size(),
                    Status{StatusCode::BadNotSupported, "this end does not write"});
            }
            if (auto frame = frameFor(response, codec); frame) {
                enqueue(serialize(*frame));
            }
            return Status::ok();
        }

        case MessageType::WriteResponse: {
            auto response = decodeWriteResponse(body);
            if (!response) {
                return response.status();
            }
            if (handlers.onWriteResponse) {
                handlers.onWriteResponse(*response);
            }
            return Status::ok();
        }

        case MessageType::ReadRequest: {
            auto request = decodeReadRequest(body);
            if (!request) {
                return request.status();
            }
            ReadResponseMessage response;
            response.requestId = request->requestId;
            if (handlers.onReadRequest) {
                response = handlers.onReadRequest(*request);
            } else {
                response.status =
                    Status{StatusCode::BadNotSupported, "this end does not read"};
            }
            if (auto frame = frameFor(response, codec); frame) {
                enqueue(serialize(*frame));
            }
            return Status::ok();
        }

        case MessageType::ReadResponse: {
            auto response = decodeReadResponse(body);
            if (!response) {
                return response.status();
            }
            if (handlers.onReadResponse) {
                handlers.onReadResponse(*response);
            }
            return Status::ok();
        }

        case MessageType::BrowseRequest: {
            auto request = decodeBrowseRequest(body);
            if (!request) {
                return request.status();
            }
            BrowseResponseMessage response;
            response.requestId = request->requestId;
            if (handlers.onBrowseRequest) {
                response = handlers.onBrowseRequest(*request);
            } else {
                response.status =
                    Status{StatusCode::BadNotSupported, "this end does not browse"};
            }
            if (auto frame = frameFor(response, codec); frame) {
                enqueue(serialize(*frame));
            }
            return Status::ok();
        }

        case MessageType::BrowseResponse: {
            auto response = decodeBrowseResponse(body);
            if (!response) {
                return response.status();
            }
            if (handlers.onBrowseResponse) {
                handlers.onBrowseResponse(*response);
            }
            return Status::ok();
        }

        case MessageType::Ping: {
            auto ping = decodePing(body);
            if (!ping) {
                return ping.status();
            }
            Pong pong;
            pong.token = ping->token;
            pong.sentAt = ping->sentAt;
            pong.repliedAt = Timestamp::now();
            if (auto frame = frameFor(pong, codec); frame) {
                enqueue(serialize(*frame));
            }
            // A Ping proves the peer is alive just as well as a Pong does, so
            // it clears the miss counter too. Otherwise two ends that both
            // heartbeat would each count the other's silence while talking.
            missedHeartbeats = 0;
            return Status::ok();
        }

        case MessageType::Pong: {
            auto pong = decodePong(body);
            if (!pong) {
                return pong.status();
            }
            if (pong->token == pingToken) {
                const std::lock_guard lock{statsMutex};
                stats.lastRoundTrip =
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - pingSentAt);
            }
            missedHeartbeats = 0;
            return Status::ok();
        }

        case MessageType::Bye: {
            auto bye = decodeBye(body);
            if (!bye) {
                return bye.status();
            }
            setState(SessionState::Closing, bye->reason);
            if (handlers.onBye) {
                handlers.onBye(*bye, true);
            }
            // reconnecting == false means "do not keep dialling me", which is
            // only meaningful to the side that dials. A Producer is a listener:
            // a Core that shuts down for good must not retire the Connector's
            // listener, because the next Core - a restart, a failover, a
            // replacement - arrives on the same socket, and a Connector that
            // stopped listening is unreachable until someone restarts it. It
            // would also go on spooling with nowhere to send, and eventually
            // refuse values, for a reason nothing in its log explains.
            if (!bye->reconnecting && config.role == SessionRole::Consumer) {
                stopping.store(true);
            }
            fail(bye->reason
                     ? Status{StatusCode::BadConnectionClosed, "peer said goodbye"}
                     : bye->reason);
            return Status::ok();
        }

        case MessageType::Invalid: break;
    }

    return Status{StatusCode::BadDecodingError,
                  "unhandled message type " + std::string{messageTypeName(header.type)}};
}

// ---------------------------------------------------------------------------

Session::Session(IoContext& io, SessionConfig config, SessionHandlers handlers)
    : impl_(std::make_shared<Impl>(io.impl().context, std::move(config),
                                   std::move(handlers))) {}

Session::~Session() {
    // The handlers hold shared_ptrs to Impl, so Impl outlives this object until
    // the io_context drains - which is exactly what makes a pending async
    // callback safe rather than a use-after-free.
    impl_->stopping.store(true);

    // THE TEARDOWN RUNS ON THE IO_CONTEXT, NOT HERE.
    //
    // An Asio socket is not thread-safe, and this destructor runs on whatever
    // thread owns the session's lifetime - which is not an io thread. Closing
    // the socket inline races any io thread currently inside a handler that
    // touches it: TSan caught exactly that, with this destructor's close()
    // against an is_open() inside async_accept on the io thread, reached from
    // an ordinary `service.stop(); io.stop(); thread.join();` shutdown.
    //
    // Posting serialises the close behind whatever handler is running. If the
    // io_context has already stopped the post is simply dropped, and ~Impl
    // below closes instead - safely, because Impl is destroyed only once every
    // handler holding it has released, so no io thread can still be inside one.
    try {
        otgate_asio::post(impl_->io, [impl = impl_] { impl->teardown(); });
    } catch (const std::exception& error) {
        // Nothing escapes a destructor: an exception here calls std::terminate,
        // turning an orderly shutdown into a crash - and on a Connector that
        // means exiting with the spool unflushed, which costs real samples.
        impl_->log()->warn("session: could not post teardown: {}", error.what());
    } catch (...) {
        impl_->log()->warn("session: unknown error posting teardown");
    }
}

Status Session::start() {
    if (impl_->config.role == SessionRole::Producer &&
        impl_->config.connectorId.empty()) {
        return Status{StatusCode::BadConfigurationError,
                      "a Connector session needs a stable connector id"};
    }
    impl_->stopping.store(false);
    return impl_->config.role == SessionRole::Producer ? impl_->startListening()
                                                       : impl_->startConnecting();
}

void Session::stop(const Status& reason) {
    // Bye first, then close, so the peer learns this was deliberate and does
    // not treat it as a dropped link worth retrying.
    if (impl_->state.load() == SessionState::Established) {
        Bye bye;
        bye.reason = reason;
        bye.reconnecting = false;
        if (auto frame = frameFor(bye, impl_->codec); frame) {
            impl_->enqueue(serialize(*frame));
        }
        if (impl_->handlers.onBye) {
            impl_->handlers.onBye(bye, false);
        }
    }
    impl_->stopping.store(true);

    // Timer cancellation goes through the io_context for the same reason the
    // destructor's close does: these are Asio objects being touched from a
    // thread that is not an io thread, while an io thread may be inside a
    // handler that owns them.
    otgate_asio::post(impl_->io, [impl = impl_] {
        impl->reconnectTimer.cancel();
        impl->heartbeatTimer.cancel();
        impl->handshakeTimer.cancel();
    });

    impl_->setState(SessionState::Closing, reason);
}

SessionState Session::state() const noexcept {
    return impl_->state.load();
}

SessionStats Session::stats() const {
    const std::lock_guard lock{impl_->statsMutex};
    return impl_->stats;
}

BodyCodec Session::codec() const noexcept {
    return impl_->codec;
}

std::uint32_t Session::maxBatchSamples() const noexcept {
    return impl_->maxBatch;
}

std::uint16_t Session::boundPort() const noexcept {
    return impl_->bound;
}

Status Session::sendValueBatch(const ValueBatchMessage& batch, bool requestAck) {
    if (impl_->state.load() != SessionState::Established) {
        return Status{StatusCode::BadNotConnected,
                      "session is " + std::string{sessionStateName(impl_->state.load())} +
                          ", not Established"};
    }
    if (batch.samples.size() > impl_->maxBatch) {
        // Refused rather than split here: the caller owns the batch and its
        // sequence numbering, and splitting behind its back would produce two
        // batches with one sequence - which breaks the ack watermark.
        return Status{StatusCode::BadEncodingLimitsExceeded,
                      "batch of " + std::to_string(batch.samples.size()) +
                          " samples exceeds the peer's limit of " +
                          std::to_string(impl_->maxBatch)};
    }

    auto body = encodeValueBatch(batch);
    if (!body) {
        return body.status();
    }
    auto frame = makeFrame(MessageType::ValueBatch, *body, impl_->codec,
                           static_cast<std::uint8_t>(requestAck ? FrameFlag::AckRequested
                                                                : FrameFlag::None));
    if (!frame) {
        return frame.status();
    }
    return sendFrame(*frame);
}

Status Session::sendFrame(const Frame& frame) {
    if (impl_->state.load() != SessionState::Established &&
        frame.header.type != MessageType::Hello &&
        frame.header.type != MessageType::Welcome) {
        return Status{StatusCode::BadNotConnected,
                      "session is " + std::string{sessionStateName(impl_->state.load())} +
                          ", not Established"};
    }
    impl_->enqueue(serialize(frame));
    return Status::ok();
}

}  // namespace otgate::wire

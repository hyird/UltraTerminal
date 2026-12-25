#include "native.runtime.h"

#include <asio/co_spawn.hpp>
#include <asio/experimental/awaitable_operators.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ssl.hpp>
#include <atomic>
#include <chrono>
#include <exception>
#include <map>
#include <mutex>
#include <unordered_map>

#include <ruvia/app.h>
#include <ruvia/asio_bridge.h>
#include <ruvia/db_installer.h>
#include <ruvia/worker_pool.h>
#include <ruvia/worker_timer.h>

#include "common/log.h"
#include "common/worker_rpc.h"
#include "config/server.runtime.h"
#include "features/control/control_exchange.runtime.h"
#include "features/desktop/desktop_exchange.runtime.h"
#include "features/file/file.runtime.h"
#include "features/mcp/snapshot.runtime.h"
#include "features/terminal/terminal_exchange.runtime.h"
#include "native.transport.h"
#include "quic.transport.h"
#include "stream.transport.h"
#include "ultraterimal/protocol/stream.protocol.h"
#include "update.runtime.h"

namespace ultraterimal::server {
namespace {
struct NativeAuthOutcome {
    wire::NativeAccepted response;
    std::optional<DeviceIdentity> device;
};
ruvia::task<void> serveAuthenticated(ruvia::web_worker_context& context, DeviceIdentity device, wire::NativeConnect::Purpose purpose, std::shared_ptr<NativeChannel> channel) {
    try {
        channel->attach(context.worker());
        auto& runtime = context.worker_state<ServerRuntime>();
        if (purpose == wire::NativeConnect::CONTROL) {
            co_await runControlConnection(context, *channel, device);
        } else if (purpose == wire::NativeConnect::AGENT_UPDATE) {
            co_await serveAgentUpdate(context, *channel, device.id);
        } else if (purpose == wire::NativeConnect::FILE_TRANSFER) {
            co_await serveFileTransfer(context, *channel, runtime.shared->fileTransfers, device.id);
        } else if (purpose == wire::NativeConnect::DESKTOP_SNAPSHOT) {
            co_await serveDesktopSnapshot(*channel, runtime.shared->desktopSnapshots, device.id);
        } else if (purpose == wire::NativeConnect::TERMINAL_CHANNEL) {
            co_await runTerminalChannel(context, *channel, device);
        } else {
            co_await runDesktopChannel(context, *channel, device);
        }
    } catch (const std::exception&) {
        // No peer payload, credential or database exception enters logs.
    }
    channel->abort();
}
struct HandshakeTracker {
    static constexpr std::size_t kMaxTotalHandshakes = 64;
    std::mutex mutex;
    std::size_t total = 0;
    std::unordered_map<std::string, std::size_t> byIp;

    bool tryAcquire(const std::string& ip) {
        std::lock_guard lock(mutex);
        if (total >= kMaxTotalHandshakes) {
            return false;
        }
        auto& count = byIp[ip];
        if (count >= kNativeHandshakesPerIp) {
            return false;
        }
        ++total;
        ++count;
        return true;
    }

    void release(const std::string& ip) noexcept {
        std::lock_guard lock(mutex);
        const auto it = byIp.find(ip);
        --total;
        if (--it->second == 0) {
            byIp.erase(it);
        }
    }
};
struct NativePeer : std::enable_shared_from_this<NativePeer> {
    ruvia::event_loop_ref loop;
    std::unique_ptr<NativeStream> stream;
    ruvia::worker_timer_registration authDeadline, readDeadline, writeDeadline;
    std::shared_ptr<NativeChannel> channel;
    std::shared_ptr<std::atomic<std::size_t>> budget;
    std::shared_ptr<HandshakeTracker> handshaking;
    std::string peerAddress;
    std::size_t maximum = protocol::kMaximumNativeHandshakeBytes;
    std::chrono::milliseconds keepaliveInterval{15000};
    bool sessionChannel = false;
    bool stopped = false;

    NativePeer(ruvia::event_loop_ref owner, std::unique_ptr<NativeStream> transport, std::shared_ptr<std::atomic<std::size_t>> receiveBudget, std::shared_ptr<HandshakeTracker> handshakeTracker, std::string peerIp)
        : loop(owner),
          stream(std::move(transport)),
          channel(std::make_shared<NativeChannel>(owner.worker())),
          budget(std::move(receiveBudget)),
          handshaking(std::move(handshakeTracker)),
          peerAddress(std::move(peerIp)) {}
    ~NativePeer() { releaseHandshakeSlot(); }
    void releaseHandshakeSlot() noexcept {
        if (handshaking) {
            handshaking->release(peerAddress);
            handshaking.reset();
        }
    }
    void bind() {
        channel->abortNetwork = [weak = weak_from_this(), owner = loop] {
            (void)owner.defer_cleanup([weak] {
                if (const auto self = weak.lock()) {
                    self->channel->recordCloseCause(NativeCloseCause::kServerAbort);
                    self->stop();
                }
            });
        };
    }
    void stop() {
        if (stopped) {
            return;
        }
        stopped = true;
        authDeadline.cancel();
        readDeadline.cancel();
        writeDeadline.cancel();
        channel->closeQueues();
        stream->cancel();
    }
    void arm(ruvia::worker_timer_registration& timer, NativeCloseCause cause, std::chrono::milliseconds timeout = std::chrono::seconds(10)) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        if (!timer.schedule(loop.worker(), deadline, [self = shared_from_this(), cause](ruvia::worker_timer_status status) noexcept {
                if (status == ruvia::worker_timer_status::expired) {
                    self->channel->recordCloseCause(cause);
                    self->stop();
                }
            })) {
            throw std::runtime_error("Native worker stopping");
        }
    }
    asio::awaitable<void> readChunked(std::span<std::byte> bytes, std::chrono::steady_clock::time_point deadline) {
        constexpr std::size_t kChunkBytes = 64 * 1024;
        while (!bytes.empty()) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                channel->recordCloseCause(NativeCloseCause::kReadTimeout);
                stop();
                throw std::runtime_error("Native read exceeded its deadline");
            }
            const auto step = std::min(kChunkBytes, bytes.size());
            const auto stall = std::chrono::duration_cast<std::chrono::milliseconds>(std::min(deadline, now + std::chrono::seconds(15)) - now);
            arm(readDeadline, NativeCloseCause::kReadTimeout, std::max(std::chrono::milliseconds(1), stall));
            co_await stream->read(bytes.first(step));
            readDeadline.cancel();
            bytes = bytes.subspan(step);
        }
    }
    asio::awaitable<void> writeChunked(std::span<const std::byte> bytes, std::chrono::steady_clock::time_point deadline) {
        constexpr std::size_t kChunkBytes = 64 * 1024;
        while (!bytes.empty()) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                channel->recordCloseCause(NativeCloseCause::kWriteTimeout);
                stop();
                throw std::runtime_error("Native write exceeded its deadline");
            }
            const auto step = std::min(kChunkBytes, bytes.size());
            const auto stall = std::chrono::duration_cast<std::chrono::milliseconds>(std::min(deadline, now + std::chrono::seconds(15)) - now);
            arm(writeDeadline, NativeCloseCause::kWriteTimeout, std::max(std::chrono::milliseconds(1), stall));
            co_await stream->write(bytes.first(step));
            writeDeadline.cancel();
            bytes = bytes.subspan(step);
        }
    }
    asio::awaitable<std::shared_ptr<NativePayload>> readRecord() {
        for (;;) {
            protocol::StreamHeader header{};
            co_await stream->read(header);
            const auto decoded = protocol::decodeStreamHeader(header, maximum);
            if (!decoded) {
                throw std::runtime_error("Native record exceeds limit");
            }
            if (decoded->keepalive) {
                continue;
            }
            auto payload = std::make_shared<NativePayload>(decoded->bodyBytes, budget);
            co_await readChunked(std::as_writable_bytes(std::span(payload->bytes)), std::chrono::steady_clock::now() + std::chrono::seconds(60));
            if (decoded->padded) {
                const auto payloadSize = protocol::validatePaddedStreamPayloadSize(std::as_bytes(std::span(payload->bytes)), maximum);
                if (!payloadSize) {
                    throw std::runtime_error("Invalid native padded record");
                }
                payload->bytes.erase(0, protocol::kStreamPadLengthBytes);
                payload->bytes.resize(*payloadSize);
            }
            co_return payload;
        }
    }
    asio::awaitable<void> writeRecord(std::string_view bytes) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        const std::size_t pad = (sessionChannel && stream->isQuic()) ? protocol::quicDropWindowPadBytes(bytes.size()) : 0;
        if (pad > 0) {
            auto padded = protocol::encodePaddedStreamRecord(bytes, pad, maximum);
            if (!padded) {
                throw std::runtime_error("Native padded write exceeds limit");
            }
            co_await writeChunked(std::as_bytes(std::span(*padded)), deadline);
            co_return;
        }
        const auto header = protocol::encodeStreamHeader(bytes.size(), maximum);
        if (!header) {
            throw std::runtime_error("Native write exceeds limit");
        }
        constexpr std::size_t kChunkBytes = 64 * 1024;
        if (header->size() + bytes.size() <= kChunkBytes) {
            arm(writeDeadline, NativeCloseCause::kWriteTimeout, std::chrono::seconds(15));
            co_await stream->writeRecord(*header, std::as_bytes(std::span(bytes)));
            writeDeadline.cancel();
            co_return;
        }
        arm(writeDeadline, NativeCloseCause::kWriteTimeout, std::chrono::seconds(15));
        co_await stream->write(*header);
        writeDeadline.cancel();
        co_await writeChunked(std::as_bytes(std::span(bytes)), deadline);
    }
    asio::awaitable<void> writeKeepalive() {
        arm(writeDeadline, NativeCloseCause::kWriteTimeout, std::chrono::seconds(15));
        co_await stream->write(protocol::kKeepaliveStreamHeader);
        writeDeadline.cancel();
    }
    asio::awaitable<void> read() {
        try {
            while (!stopped) {
                auto payload = co_await readRecord();
                if (!channel->incoming->push(NativeMessage(std::move(payload)))) {
                    throw std::runtime_error("Native receive queue closed");
                }
                const auto credit = co_await ruvia::as_awaitable(channel->readCredit.receive());
                if (!credit.has_value()) {
                    break;
                }
            }
        } catch (...) {
            if (!stopped) {
                channel->recordCloseCause(NativeCloseCause::kReadFailed);
            }
            stop();
            throw;
        }
        stop();
    }
    asio::awaitable<void> write() {
        try {
            while (!stopped) {
                auto result = sessionChannel
                                  ? co_await ruvia::as_awaitable(channel->outgoing.receive({.timeout_ = keepaliveInterval}))
                                  : co_await ruvia::as_awaitable(channel->outgoing.receive());
                if (sessionChannel && result.status() == ruvia::wait_status::timed_out) {
                    co_await writeKeepalive();
                    continue;
                }
                if (!result.has_value()) {
                    break;
                }
                auto bytes = std::move(result).take_value();
                co_await writeRecord(bytes);
                if (!channel->writeDone->push(true)) {
                    break;
                }
            }
        } catch (...) {
            if (!stopped) {
                channel->recordCloseCause(NativeCloseCause::kWriteFailed);
            }
            stop();
            throw;
        }
        stop();
    }
    static asio::awaitable<void> run(std::shared_ptr<NativePeer> self, std::uint64_t peerId) {
        bool handshaken = false;
        try {
            self->keepaliveInterval = std::chrono::milliseconds(12000 + static_cast<long long>((peerId * 997u) % 6001u));
            self->bind();
            self->arm(self->authDeadline, NativeCloseCause::kAuthorizationTimeout);
            co_await self->stream->handshake();
            handshaken = true;
            auto first = co_await self->readRecord();
            auto request = protocol::decodeNativeConnect(first->bytes);
            first.reset();
            const auto workers = ruvia::app().worker_refs();
            if (!request || workers.empty()) {
                throw std::runtime_error("Invalid native connect or missing workers");
            }
            const auto purpose = request->purpose();
            auto [reply, receiver] = workerReply<NativeAuthOutcome>(self->loop.worker());
            const auto authWorker = workers[peerId % workers.size()];
            const auto authPosted = authWorker.post([guard = std::move(reply), req = std::move(*request)](ruvia::web_worker_context& context) mutable -> ruvia::task<void> {
                WorkerRpcOutcome<NativeAuthOutcome> rpc;
                try {
                    auto& runtime = context.worker_state<ServerRuntime>();
                    NativeAuthOutcome outcome;
                    outcome.response.set_protocol_version(protocol::kVersion);
                    if (req.purpose() == wire::NativeConnect::ENROLLMENT) {
                        auto reg = co_await runtime.devices.registerDevice(ruvia::db(context), req.enrollment_code(), req.device_name());
                        req.Clear();
                        if (reg) {
                            outcome.response.set_accepted(true);
                            outcome.response.set_device_id(std::move(reg->deviceId));
                            outcome.response.set_credential(std::move(reg->credential));
                        }
                    } else {
                        outcome.device = co_await runtime.devices.authenticate(ruvia::db(context), req.credential());
                        req.Clear();
                        if (outcome.device) {
                            outcome.response.set_accepted(true);
                            outcome.response.set_device_id(outcome.device->id);
                        }
                    }
                    rpc.value.emplace(std::move(outcome));
                } catch (...) {
                    rpc.failure = std::current_exception();
                }
                guard.answer(std::move(rpc));
                co_return;
            });
            if (!authPosted.accepted()) {
                throw std::runtime_error("Native authentication worker unavailable");
            }
            auto outcome = co_await ruvia::as_awaitable(awaitWorkerCall(receiver, {.timeout_ = std::chrono::seconds(10)}));
            if (outcome && !self->stopped) {
                co_await self->writeRecord(outcome->response.SerializeAsString());
            }
            // Enrollment returns a credential, not an authenticated channel.
            if (!outcome || self->stopped || !outcome->device) {
                self->stop();
                co_await self->stream->close();
                co_return;
            }
            // Keep CONTROL and AGENT_UPDATE plain-framed so 1.0.80 Agents can connect and self-update.
            self->sessionChannel = purpose != wire::NativeConnect::CONTROL && purpose != wire::NativeConnect::AGENT_UPDATE;
            self->maximum = purpose == wire::NativeConnect::CONTROL            ? protocol::kMaximumControlBytes
                            : purpose == wire::NativeConnect::FILE_TRANSFER    ? protocol::kMaximumFileTransferFrameBytes
                            : purpose == wire::NativeConnect::DESKTOP_SNAPSHOT ? protocol::kMaximumSnapshotBytes + 4096
                                                                               : protocol::kMaximumMessageBytes;
            self->authDeadline.cancel();
            self->releaseHandshakeSlot();
            const auto targetWorker = resolveWebWorker(outcome->device->id);
            auto posted = targetWorker.post([channel = self->channel, device = std::move(*outcome->device), purpose](ruvia::web_worker_context& context) mutable {
                return serveAuthenticated(context, std::move(device), purpose, std::move(channel));
            });
            if (!posted.accepted()) {
                throw std::runtime_error("Native business worker unavailable");
            }
            const auto initialized = co_await ruvia::as_awaitable(self->channel->initialized.receive({.timeout_ = std::chrono::seconds(10)}));
            if (!initialized.has_value() || self->stopped) {
                self->stop();
                co_await self->stream->close();
                co_return;
            }
            using namespace asio::experimental::awaitable_operators;
            co_await (self->read() && self->write());
        } catch (const std::exception&) {
            if (!self->stopped) {
                self->channel->recordCloseCause(handshaken ? NativeCloseCause::kRuntimeFailed : NativeCloseCause::kHandshakeFailed);
            }
        }
        self->releaseHandshakeSlot();
        self->stop();
        co_await self->stream->close();
    }
};
} // namespace
struct NativeServer::State : std::enable_shared_from_this<State> {
    // The accept worker creates TCP sockets on the selected peer worker's context.
    ruvia::worker_pool pool;
    ruvia::event_loop_ref acceptLoop = pool.loop(0);
    asio::ssl::context tls{asio::ssl::context::tls_server};
    asio::ip::tcp::acceptor acceptor{ruvia::asio_executor(acceptLoop)};
    std::unique_ptr<QuicListener> quic;
    std::shared_ptr<std::atomic<std::size_t>> budget = std::make_shared<std::atomic<std::size_t>>(0);
    std::shared_ptr<HandshakeTracker> handshaking = std::make_shared<HandshakeTracker>();
    std::map<std::uint64_t, std::shared_ptr<NativePeer>> peers;
    ruvia::event_loop_stop_registration stopping;
    std::uint64_t sequence = 0;
    std::optional<Mailbox<bool>> peersDone;
    bool started = false, draining = false;
    explicit State(const ServerConfig& config)
        : pool({.loop_count_ = config.workers, .queue_capacity_ = 256, .io_policy_ = ruvia::worker_io_policy::synchronized}) {
        if (SSL_CTX_set_min_proto_version(tls.native_handle(), TLS1_3_VERSION) != 1) {
            throw std::runtime_error("Native TLS 1.3 unavailable");
        }
        tls.use_certificate_chain_file(config.nativeCertificateFile.string());
        tls.use_private_key_file(config.nativeKeyFile.string(), asio::ssl::context::pem);
        SSL_CTX_set_alpn_select_cb(tls.native_handle(), [](SSL*, const unsigned char** output, unsigned char* size, const unsigned char* input, unsigned inputSize, void*) -> int {
            unsigned char* selected = nullptr;
            if (SSL_select_next_proto(&selected, size, protocol::kNativeAlpnWire.data(), static_cast<unsigned>(protocol::kNativeAlpnWire.size()), input, inputSize) != OPENSSL_NPN_NEGOTIATED) {
                return SSL_TLSEXT_ERR_ALERT_FATAL;
            }
            *output = selected;
            return SSL_TLSEXT_ERR_OK; }, nullptr);
        const asio::ip::tcp::endpoint endpoint(asio::ip::make_address(config.nativeAddress), config.nativePort);
        acceptor.open(endpoint.protocol());
        acceptor.set_option(asio::socket_base::reuse_address(true));
        acceptor.bind(endpoint);
        acceptor.listen(asio::socket_base::max_listen_connections);
    }
    void stopPeers() {
        draining = true;
        asio::error_code ignored;
        acceptor.close(ignored);
        for (auto& [id, peer] : peers) {
            if (peer->loop.worker().is_current()) {
                peer->stop();
            } else {
                (void)peer->loop.defer_cleanup([peer] { peer->stop(); });
            }
        }
    }
    void stop() {
        stopPeers();
        quic->stop();
    }
    void retire(std::uint64_t id) {
        peers.erase(id);
        if (draining && peers.empty() && peersDone) {
            (void)peersDone->push(true);
        }
    }
    void adopt(std::unique_ptr<NativeStream> stream, ruvia::event_loop_ref targetLoop) {
        auto peerIp = stream ? stream->remoteAddress() : std::string{};
        if (draining || !handshaking->tryAcquire(peerIp)) {
            if (stream) {
                stream->cancel();
            }
            return;
        }
        const auto id = ++sequence;
        auto peer = std::make_shared<NativePeer>(targetLoop, std::move(stream), budget, handshaking, std::move(peerIp));
        peers.emplace(id, peer);
        asio::co_spawn(ruvia::asio_executor(targetLoop), NativePeer::run(peer, id), [self = shared_from_this(), owner = acceptLoop, id](std::exception_ptr) {
            if (owner.worker().is_current()) {
                self->retire(id);
            } else {
                (void)owner.defer_cleanup([self, id] { self->retire(id); });
            }
        });
    }
    static ruvia::task<void> drain(std::shared_ptr<State> self) {
        self->stopPeers();
        // Keep UDP pumping until the last peer has flushed its QUIC close.
        if (!self->peers.empty()) {
            self->peersDone.emplace(self->acceptLoop.worker());
            (void)co_await self->peersDone->receive({.timeout_ = std::chrono::seconds(3)});
            self->peersDone.reset();
        }
        self->quic->stop();
    }
    static ruvia::task<void> accept(std::shared_ptr<State> self) {
        auto lastWarn = std::chrono::steady_clock::time_point{};
        while (self->acceptor.is_open()) {
            auto targetLoop = self->pool.next_loop();
            asio::ip::tcp::socket socket(ruvia::asio_executor(targetLoop));
            const auto accepted = co_await ruvia::async_asio(self->acceptLoop.worker(), [&](auto handler) {
                self->acceptor.async_accept(socket, std::move(handler));
            });
            if (const auto ec = accepted.code()) {
                if (!self->acceptor.is_open() || ec == asio::error::operation_aborted) {
                    break;
                }
                const auto now = std::chrono::steady_clock::now();
                if (now - lastWarn >= std::chrono::seconds(5)) {
                    lastWarn = now;
                    log::warn("Native TCP accept transient error: {}", ec.value());
                }
                if (co_await ruvia::sleep_for(self->acceptLoop.worker(), std::chrono::milliseconds(50)) != ruvia::sleep_status::elapsed) {
                    break;
                }
                continue;
            }
            try {
                self->adopt(makeTlsStream(std::move(socket), self->tls), std::move(targetLoop));
            } catch (const std::exception&) {
            }
        }
    }
};
NativeServer::NativeServer(const ServerConfig& config) : state_(std::make_shared<State>(config)) {
    state_->quic = std::make_unique<QuicListener>(state_->acceptLoop, config, [weak = std::weak_ptr<State>(state_)](std::unique_ptr<NativeStream> stream) {
        if (const auto state = weak.lock()) {
            state->adopt(std::move(stream), state->acceptLoop);
        }
    });
}
NativeServer::~NativeServer() { stop(); }
void NativeServer::start() {
    state_->stopping = state_->acceptLoop.on_stop([weak = std::weak_ptr<State>(state_)]() -> ruvia::task<void> {
        if (const auto state = weak.lock()) {
            state->stop();
        }
        co_return;
    });
    state_->pool.start();
    state_->started = true;
    if (!state_->acceptLoop.submit(State::accept(state_)).accepted()) {
        throw std::runtime_error("Cannot start native TCP listener");
    }
    asio::co_spawn(ruvia::asio_executor(state_->acceptLoop), state_->quic->run(), [](std::exception_ptr failure) {
        if (failure) {
            log::warn("Native UDP listener stopped; TLS/TCP remains available");
        }
    });
}
void NativeServer::stop() {
    if (state_ && state_->started) {
        // Called by the application lifecycle thread, never the native loop.
        // Stop admission and drain transport tasks before stopping their executor.
        state_->started = false;
        auto drained = state_->acceptLoop.submit(State::drain(state_));
        if (drained.accepted()) {
            try {
                std::move(drained).take_value().take_value();
            } catch (const std::exception&) {
                log::warn("Native drain failed; closing remaining transports");
            }
        }
        state_->pool.join();
    }
}
} // namespace ultraterimal::server

#include "quic.transport.h"

#include <algorithm>
#include <asio/experimental/awaitable_operators.hpp>
#include <asio/ip/address.hpp>
#include <asio/ip/udp.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <ruvia/asio_bridge.h>

#include "deadline.runtime.h"
#include "ultraterimal/protocol/stream.protocol.h"

namespace ultraterimal::agent {
namespace {
bool isQuicNetworkFallbackError(int sslError, unsigned long errCode) noexcept {
    if (sslError == SSL_ERROR_SYSCALL) {
        return true;
    }
    if (sslError == SSL_ERROR_SSL && ERR_GET_LIB(errCode) == ERR_LIB_SSL) {
        const int reason = ERR_GET_REASON(errCode);
        return reason == SSL_R_QUIC_NETWORK_ERROR;
    }
    return false;
}
} // namespace

struct QuicTransport::State : std::enable_shared_from_this<State> {
    using Clock = std::chrono::steady_clock;
    ConnectionConfig config;
    std::size_t maximum;
    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> context{nullptr, SSL_CTX_free};
    std::unique_ptr<SSL, decltype(&SSL_free)> connection{nullptr, SSL_free};
    asio::ip::udp::resolver resolver;
    asio::ip::udp::socket socket;
    asio::steady_timer eventTimer;
    asio::steady_timer readWaitTimer;
    asio::steady_timer writeWaitTimer;
    asio::steady_timer* readWaiter = nullptr;
    asio::steady_timer* writeWaiter = nullptr;
    std::string sendBuffer;
    Clock::time_point scheduledDeadline{Clock::time_point::min()};
    std::uint64_t eventGeneration = 0;
    std::atomic<std::uint64_t> payloadBytes{0};
    std::atomic<bool> orderlyClose{false};
    Clock::time_point connectedAt{};
    Clock::time_point endedAt{};
    bool started = false, connected = false, cancelled = false;
    bool reading = false, writing = false;
    bool eventArmed = false, scheduledWrite = false;

    State(ruvia::event_loop_ref loop, ConnectionConfig settings, std::size_t limit)
        : config(std::move(settings)), maximum(limit), resolver(ruvia::asio_executor(loop)), socket(ruvia::asio_executor(loop)), eventTimer(ruvia::asio_executor(loop)), readWaitTimer(ruvia::asio_executor(loop)), writeWaitTimer(ruvia::asio_executor(loop)) {
        if (config.host.empty() || config.host.find('\0') != std::string::npos || maximum == 0 || maximum > protocol::kMaximumMessageBytes || config.connectTimeout <= std::chrono::seconds::zero()) {
            throw std::invalid_argument("Invalid QUIC configuration");
        }
        context.reset(SSL_CTX_new(OSSL_QUIC_client_method()));
        if (!context) {
            throw std::runtime_error("QUIC unavailable in the linked OpenSSL");
        }
        SSL_CTX_set_verify(context.get(), SSL_VERIFY_PEER, nullptr);
        const int trusted = config.caFile.empty() ? SSL_CTX_set_default_verify_paths(context.get()) : SSL_CTX_load_verify_locations(context.get(), config.caFile.string().c_str(), nullptr);
        if (trusted != 1) {
            throw std::runtime_error("Cannot load QUIC trust store");
        }
    }
    void cancel() {
        if (connectedAt != Clock::time_point{} && endedAt == Clock::time_point{}) {
            endedAt = Clock::now();
        }
        if (!cancelled && connected && connection && socket.is_open()) {
            // Abort must reach connection closure even with unacknowledged
            // stream data. Orderly close() separately provides a drain deadline.
            (void)SSL_shutdown_ex(connection.get(), SSL_SHUTDOWN_FLAG_NO_BLOCK | SSL_SHUTDOWN_FLAG_RAPID | SSL_SHUTDOWN_FLAG_NO_STREAM_FLUSH, nullptr, 0);
            (void)SSL_handle_events(connection.get());
        }
        cancelled = true;
        connected = false;
        eventArmed = false;
        resolver.cancel();
        eventTimer.cancel();
        readWaitTimer.cancel();
        writeWaitTimer.cancel();
        if (readWaiter) {
            readWaiter->cancel();
        }
        if (writeWaiter) {
            writeWaiter->cancel();
        }
        asio::error_code ignored;
        socket.cancel(ignored);
        socket.close(ignored);
    }
    void wakeReadyWaiters() noexcept {
        if (!connection || (!readWaiter && !writeWaiter)) {
            return;
        }
        std::uint64_t interest = 0;
        if (readWaiter) {
            interest |= SSL_POLL_EVENT_RE | SSL_POLL_EVENT_EC | SSL_POLL_EVENT_ECD | SSL_POLL_EVENT_F;
        }
        if (writeWaiter) {
            interest |= SSL_POLL_EVENT_WE | SSL_POLL_EVENT_EC | SSL_POLL_EVENT_ECD | SSL_POLL_EVENT_F;
        }
        SSL_POLL_ITEM item{SSL_as_poll_descriptor(connection.get()), interest, 0};
        timeval zeroTimeout{0, 0};
        std::size_t readyCount = 0;
        if (SSL_poll(&item, 1, sizeof(item), &zeroTimeout, SSL_POLL_FLAG_NO_HANDLE_EVENTS, &readyCount) != 1) {
            if (readWaiter) {
                readWaiter->cancel();
            }
            if (writeWaiter) {
                writeWaiter->cancel();
            }
            return;
        }
        if (readyCount == 0) {
            return;
        }
        constexpr std::uint64_t kConnTerm = SSL_POLL_EVENT_EC | SSL_POLL_EVENT_ECD | SSL_POLL_EVENT_F;
        if (readWaiter && (item.revents & (SSL_POLL_EVENT_RE | kConnTerm))) {
            readWaiter->cancel();
        }
        if (writeWaiter && (item.revents & (SSL_POLL_EVENT_WE | kConnTerm))) {
            writeWaiter->cancel();
        }
    }
    void scheduleEvents() {
        if (!connected || cancelled) {
            return;
        }
        timeval timeout{};
        int infinite = 0;
        if (SSL_get_event_timeout(connection.get(), &timeout, &infinite) != 1) {
            throw std::runtime_error("Cannot read QUIC event deadline");
        }
        const auto now = Clock::now();
        const auto nextDeadline = infinite ? Clock::time_point::max() : now + std::chrono::seconds(timeout.tv_sec) + std::chrono::microseconds(timeout.tv_usec);
        const bool writeDesired = SSL_net_write_desired(connection.get()) != 0;
        if (eventArmed && writeDesired == scheduledWrite) {
            if (infinite && scheduledDeadline == Clock::time_point::max()) {
                return;
            }
            if (!infinite && scheduledDeadline != Clock::time_point::max() &&
                std::chrono::abs(nextDeadline - scheduledDeadline) <= std::chrono::milliseconds(1)) {
                return;
            }
        }
        const auto generation = ++eventGeneration;
        asio::error_code ignored;
        socket.cancel(ignored);
        eventTimer.cancel();
        scheduledDeadline = nextDeadline;
        scheduledWrite = writeDesired;
        eventArmed = true;
        eventTimer.expires_at(nextDeadline);
        const auto ready = [self = shared_from_this(), generation](const asio::error_code& error) {
            if (self->cancelled || generation != self->eventGeneration || error == asio::error::operation_aborted) {
                return;
            }
            self->eventArmed = false;
            if (error) {
                self->cancel();
                return;
            }
            ERR_clear_error();
            if (SSL_handle_events(self->connection.get()) != 1) {
                self->cancel();
                return;
            }
            self->wakeReadyWaiters();
            try {
                self->scheduleEvents();
            } catch (...) {
                self->cancel();
            }
        };
        socket.async_wait(writeDesired ? asio::ip::udp::socket::wait_write : asio::ip::udp::socket::wait_read, ready);
        eventTimer.async_wait(ready);
    }
    asio::awaitable<bool> wait(Clock::time_point deadline, bool write = false) {
        if (cancelled || Clock::now() >= deadline) {
            co_return false;
        }
        if (connected) {
            auto& timer = write ? writeWaitTimer : readWaitTimer;
            timer.expires_at(deadline);
            auto*& slot = write ? writeWaiter : readWaiter;
            slot = &timer;
            struct Registration {
                asio::steady_timer*& slot;
                ~Registration() { slot = nullptr; }
            } registration{slot};
            asio::error_code ignored;
            co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ignored));
            co_return !cancelled && Clock::now() < deadline;
        }
        timeval timeout{};
        int infinite = 0;
        if (SSL_get_event_timeout(connection.get(), &timeout, &infinite) != 1) {
            throw std::runtime_error("Cannot read QUIC event deadline");
        }
        auto wake = deadline;
        if (!infinite) {
            wake = std::min(wake, Clock::now() + std::chrono::seconds(timeout.tv_sec) + std::chrono::microseconds(timeout.tv_usec));
        }
        asio::steady_timer timer(socket.get_executor());
        timer.expires_at(wake);
        asio::error_code socketError, timerError;
        using namespace asio::experimental::awaitable_operators;
        const auto event = co_await (socket.async_wait(SSL_net_write_desired(connection.get()) ? asio::ip::udp::socket::wait_write : asio::ip::udp::socket::wait_read, asio::redirect_error(asio::use_awaitable, socketError)) || timer.async_wait(asio::redirect_error(asio::use_awaitable, timerError)));
        if (cancelled || (event.index() == 0 && socketError) || Clock::now() >= deadline) {
            co_return false;
        }
        ERR_clear_error();
        if (SSL_handle_events(connection.get()) != 1) {
            throw std::runtime_error("QUIC event processing failed");
        }
        co_return true;
    }
    static asio::awaitable<bool> connect(std::shared_ptr<State> self, std::chrono::milliseconds handshakeTimeout) {
        if (self->started || self->cancelled) {
            throw std::runtime_error("QUIC connection already used");
        }
        self->started = true;
        const auto connectLimit = std::chrono::duration_cast<std::chrono::milliseconds>(self->config.connectTimeout);
        const auto budget = std::max(std::chrono::milliseconds(1), std::min(handshakeTimeout, connectLimit));
        const auto deadline = Clock::now() + budget;
        ScopedDeadline connectDeadline;
        connectDeadline.armAt(deadline, [self] { self->cancel(); });
        try {
            asio::error_code error;
            const auto endpoints = co_await self->resolver.async_resolve(self->config.address.empty() ? self->config.host : self->config.address, self->config.port, asio::redirect_error(asio::use_awaitable, error));
            if (error || self->cancelled || endpoints.empty()) {
                self->cancel();
                co_return false;
            }
            // Prefer IPv4 endpoints first, falling back to IPv6 when IPv4 fails to open/connect.
            std::vector<asio::ip::udp::endpoint> ordered;
            for (const auto& entry : endpoints) {
                if (entry.endpoint().address().is_v4()) {
                    ordered.push_back(entry.endpoint());
                }
            }
            for (const auto& entry : endpoints) {
                if (!entry.endpoint().address().is_v4()) {
                    ordered.push_back(entry.endpoint());
                }
            }
            asio::ip::udp::endpoint endpoint;
            bool socketReady = false;
            for (const auto& candidate : ordered) {
                asio::error_code ec;
                self->socket.close(ec);
                ec.clear();
                self->socket.open(candidate.protocol(), ec);
                if (ec) {
                    continue;
                }
                {
                    asio::error_code bufferError;
                    self->socket.set_option(asio::socket_base::send_buffer_size(2 * 1024 * 1024), bufferError);
                    self->socket.set_option(asio::socket_base::receive_buffer_size(2 * 1024 * 1024), bufferError);
                }
                self->socket.connect(candidate, ec);
                if (ec) {
                    continue;
                }
                self->socket.non_blocking(true, ec);
                if (ec) {
                    continue;
                }
                endpoint = candidate;
                socketReady = true;
                break;
            }
            if (!socketReady) {
                self->cancel();
                co_return false;
            }
            const auto descriptor = self->socket.native_handle();
            if (descriptor > static_cast<decltype(descriptor)>(std::numeric_limits<int>::max())) {
                throw std::runtime_error("QUIC socket descriptor overflow");
            }
            self->connection.reset(SSL_new(self->context.get()));
            if (!self->connection) {
                throw std::runtime_error("QUIC connection allocation failed");
            }
            auto* bio = BIO_new_dgram(static_cast<int>(descriptor), BIO_NOCLOSE);
            if (!bio) {
                throw std::runtime_error("QUIC socket allocation failed");
            }
            SSL_set_bio(self->connection.get(), bio, bio);
            std::unique_ptr<BIO_ADDR, decltype(&BIO_ADDR_free)> address(BIO_ADDR_new(), BIO_ADDR_free);
            const auto v4 = endpoint.address().is_v4();
            const auto ipv4 = v4 ? endpoint.address().to_v4().to_bytes() : asio::ip::address_v4::bytes_type{};
            const auto ipv6 = v4 ? asio::ip::address_v6::bytes_type{} : endpoint.address().to_v6().to_bytes();
            if (!address || BIO_ADDR_rawmake(address.get(), v4 ? AF_INET : AF_INET6, v4 ? ipv4.data() : ipv6.data(), v4 ? ipv4.size() : ipv6.size(), htons(endpoint.port())) != 1 || SSL_set1_initial_peer_addr(self->connection.get(), address.get()) != 1 || SSL_set_blocking_mode(self->connection.get(), 0) != 1) {
                throw std::runtime_error("QUIC endpoint configuration failed");
            }
            asio::error_code ipEc;
            (void)asio::ip::make_address(self->config.host, ipEc);
            if (!ipEc) {
                if (X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(self->connection.get()), self->config.host.c_str()) != 1) {
                    throw std::runtime_error("QUIC IP verification configuration failed");
                }
            } else if (SSL_set1_host(self->connection.get(), self->config.host.c_str()) != 1 || SSL_set_tlsext_host_name(self->connection.get(), self->config.host.c_str()) != 1) {
                throw std::runtime_error("QUIC host verification configuration failed");
            }
            if (SSL_set_alpn_protos(self->connection.get(), protocol::kNativeAlpnWire.data(), static_cast<unsigned>(protocol::kNativeAlpnWire.size())) != 0) {
                throw std::runtime_error("QUIC ALPN configuration failed");
            }
            (void)SSL_set_feature_request_uint(self->connection.get(), SSL_VALUE_QUIC_IDLE_TIMEOUT, 90000);
            ERR_clear_error();
            for (;;) {
                if (self->cancelled || Clock::now() >= deadline) {
                    self->cancel();
                    co_return false;
                }
                ERR_clear_error();
                const int result = SSL_connect(self->connection.get());
                if (result == 1) {
                    break;
                }
                const int reason = SSL_get_error(self->connection.get(), result);
                const unsigned long errCode = ERR_peek_error();
                if (SSL_get_verify_result(self->connection.get()) != X509_V_OK) {
                    throw std::runtime_error("QUIC certificate verification failed");
                }
                if (reason != SSL_ERROR_WANT_READ && reason != SSL_ERROR_WANT_WRITE) {
                    if (isQuicNetworkFallbackError(reason, errCode)) {
                        self->cancel();
                        co_return false;
                    }
                    throw std::runtime_error("QUIC handshake rejected");
                }
                if (!(co_await self->wait(deadline))) {
                    self->cancel();
                    co_return false;
                }
            }
            connectDeadline.disarm();
            const unsigned char* selectedAlpn = nullptr;
            unsigned length = 0;
            SSL_get0_alpn_selected(self->connection.get(), &selectedAlpn, &length);
            if (length != sizeof(protocol::kNativeAlpn) - 1 || std::string_view(reinterpret_cast<const char*>(selectedAlpn), length) != protocol::kNativeAlpn) {
                throw std::runtime_error("QUIC ALPN mismatch");
            }
            if (SSL_set_event_handling_mode(self->connection.get(), SSL_VALUE_EVENT_HANDLING_MODE_EXPLICIT) != 1) {
                throw std::runtime_error("Cannot enable explicit QUIC event handling");
            }
            self->connectedAt = Clock::now();
            self->connected = true;
            self->scheduleEvents();
            co_return true;
        } catch (...) {
            self->cancel();
            throw;
        }
    }
    asio::awaitable<void> transfer(char* data, std::size_t size, bool write, Clock::time_point deadline, bool flushEvents = true) {
        auto idleDeadline = deadline == Clock::time_point::max() ? deadline : std::min(deadline, Clock::now() + std::chrono::seconds(15));
        while (size) {
            if (!connected || cancelled) {
                throw std::runtime_error("QUIC connection closed");
            }
            if (Clock::now() >= deadline) {
                throw std::runtime_error("QUIC record transfer exceeded its deadline");
            }
            ERR_clear_error();
            std::size_t transferred = 0;
            const int result = write ? SSL_write_ex(connection.get(), data, size, &transferred) : SSL_read_ex(connection.get(), data, size, &transferred);
            const int reason = result == 1 ? SSL_ERROR_NONE : SSL_get_error(connection.get(), result);
            if (result == 1 && transferred > 0) {
                data += transferred;
                size -= transferred;
                idleDeadline = std::min(deadline, Clock::now() + std::chrono::seconds(15));
                continue;
            }
            if (reason != SSL_ERROR_WANT_READ && reason != SSL_ERROR_WANT_WRITE) {
                throw std::runtime_error("QUIC stream closed or timed out");
            }
            ERR_clear_error();
            if (SSL_handle_events(connection.get()) != 1) {
                throw std::runtime_error("QUIC event processing failed");
            }
            wakeReadyWaiters();
            scheduleEvents();
            // Re-check once after explicit SSL_handle_events before sleeping on wait().
            ERR_clear_error();
            transferred = 0;
            const int retry = write ? SSL_write_ex(connection.get(), data, size, &transferred) : SSL_read_ex(connection.get(), data, size, &transferred);
            if (retry == 1 && transferred > 0) {
                data += transferred;
                size -= transferred;
                idleDeadline = std::min(deadline, Clock::now() + std::chrono::seconds(15));
                continue;
            }
            const int retryReason = retry == 1 ? SSL_ERROR_NONE : SSL_get_error(connection.get(), retry);
            if ((retryReason != SSL_ERROR_WANT_READ && retryReason != SSL_ERROR_WANT_WRITE) || !(co_await wait(idleDeadline, write))) {
                throw std::runtime_error("QUIC stream closed or timed out");
            }
        }
        if (flushEvents) {
            ERR_clear_error();
            if (SSL_handle_events(connection.get()) != 1) {
                throw std::runtime_error("QUIC event processing failed");
            }
            wakeReadyWaiters();
            scheduleEvents();
        }
    }
    static asio::awaitable<void> close(std::shared_ptr<State> self) {
        if (self->connected && !self->cancelled) {
            if (self->reading || self->writing) {
                throw std::logic_error("QUIC close requires completed application I/O");
            }
            // Keep the socket and protocol event pump alive during closing so
            // OpenSSL can retransmit CONNECTION_CLOSE. Cancellation remains
            // immediate; orderly close has a bounded lifetime even if offline.
            self->orderlyClose.store(true, std::memory_order_relaxed);
            if (self->endedAt == Clock::time_point{}) {
                self->endedAt = Clock::now();
            }
            const auto deadline = Clock::now() + std::chrono::seconds(2);
            while (!self->cancelled && Clock::now() < deadline) {
                ERR_clear_error();
                const int result = SSL_shutdown_ex(self->connection.get(), SSL_SHUTDOWN_FLAG_NO_BLOCK, nullptr, 0);
                if (result == 1) {
                    break;
                }
                if (result < 0) {
                    const int reason = SSL_get_error(self->connection.get(), result);
                    if (reason != SSL_ERROR_WANT_READ && reason != SSL_ERROR_WANT_WRITE) {
                        break;
                    }
                }
                ERR_clear_error();
                (void)SSL_handle_events(self->connection.get());
                self->scheduleEvents();
                if (!(co_await self->wait(deadline))) {
                    break;
                }
            }
        }
        self->cancel();
    }
    static asio::awaitable<void> send(std::shared_ptr<State> self, std::string bytes) {
        const auto header = protocol::encodeStreamHeader(bytes.size(), self->maximum);
        if (!self->connected || self->writing || !header) {
            throw std::runtime_error("Invalid QUIC write state or size");
        }
        self->writing = true;
        try {
            // A record may take longer than the idle-stall window on a lossy
            // path. Keep the operation bounded, but let steady retransmission
            // progress continue for the same assembly budget as downloads.
            const auto deadline = Clock::now() + std::chrono::seconds(60);
            const std::size_t payloadSize = bytes.size();
            const std::size_t pad = protocol::quicDropWindowPadBytes(payloadSize);
            if (pad > 0) {
                auto padded = protocol::encodePaddedStreamRecord(bytes, pad, self->maximum);
                if (!padded) {
                    throw std::runtime_error("Invalid QUIC padded write size");
                }
                co_await self->transfer(padded->data(), padded->size(), true, deadline);
            } else {
                constexpr std::size_t kCoalesceThreshold = 16 * 1024;
                if (payloadSize <= kCoalesceThreshold) {
                    self->sendBuffer.clear();
                    self->sendBuffer.reserve(header->size() + payloadSize);
                    self->sendBuffer.append(reinterpret_cast<const char*>(header->data()), header->size());
                    self->sendBuffer.append(bytes);
                    co_await self->transfer(self->sendBuffer.data(), self->sendBuffer.size(), true, deadline);
                } else {
                    auto headerBytes = *header;
                    co_await self->transfer(reinterpret_cast<char*>(headerBytes.data()), headerBytes.size(), true, deadline, false);
                    co_await self->transfer(bytes.data(), bytes.size(), true, deadline, true);
                }
            }
            self->payloadBytes.fetch_add(payloadSize, std::memory_order_relaxed);
            self->writing = false;
        } catch (...) {
            self->writing = false;
            self->cancel();
            throw;
        }
    }
    static asio::awaitable<void> sendFramed(std::shared_ptr<State> self, std::string framedBytes) {
        if (!self->connected || self->writing || framedBytes.size() <= protocol::kStreamHeaderBytes || framedBytes.size() > protocol::kStreamHeaderBytes + self->maximum) {
            throw std::runtime_error("Invalid QUIC framed write state or size");
        }
        self->writing = true;
        try {
            const auto deadline = Clock::now() + std::chrono::seconds(60);
            const std::size_t payloadSize = framedBytes.size() - protocol::kStreamHeaderBytes;
            const std::size_t pad = protocol::quicDropWindowPadBytes(payloadSize);
            if (pad > 0) {
                auto padded = protocol::encodePaddedStreamRecord(std::string_view(framedBytes).substr(protocol::kStreamHeaderBytes), pad, self->maximum);
                if (!padded) {
                    throw std::runtime_error("Invalid QUIC padded write size");
                }
                co_await self->transfer(padded->data(), padded->size(), true, deadline);
            } else {
                co_await self->transfer(framedBytes.data(), framedBytes.size(), true, deadline);
            }
            self->payloadBytes.fetch_add(payloadSize, std::memory_order_relaxed);
            self->writing = false;
        } catch (...) {
            self->writing = false;
            self->cancel();
            throw;
        }
    }
    static asio::awaitable<std::string> receive(std::shared_ptr<State> self) {
        if (!self->connected || self->reading) {
            throw std::runtime_error("Invalid QUIC read state");
        }
        self->reading = true;
        try {
            for (;;) {
                protocol::StreamHeader header{};
                co_await self->transfer(reinterpret_cast<char*>(header.data()), header.size(), false, Clock::time_point::max(), false);
                const auto decoded = protocol::decodeStreamHeader(header, self->maximum);
                if (!decoded) {
                    throw std::runtime_error("Invalid QUIC record length");
                }
                if (decoded->keepalive) {
                    continue;
                }
                std::string bytes(decoded->bodyBytes, '\0');
                // A lossy link may still make steady progress on a large record.
                // Bound stalls separately from total assembly time and byte limits.
                co_await self->transfer(bytes.data(), bytes.size(), false, Clock::now() + std::chrono::seconds(60));
                if (decoded->padded) {
                    const auto payloadSize = protocol::validatePaddedStreamPayloadSize(std::as_bytes(std::span(bytes)), self->maximum);
                    if (!payloadSize) {
                        throw std::runtime_error("Invalid QUIC padded record");
                    }
                    bytes.erase(0, protocol::kStreamPadLengthBytes);
                    bytes.resize(*payloadSize);
                }
                self->payloadBytes.fetch_add(bytes.size(), std::memory_order_relaxed);
                self->reading = false;
                co_return bytes;
            }
        } catch (...) {
            self->reading = false;
            self->cancel();
            throw;
        }
    }
};
QuicTransport::QuicTransport(ruvia::event_loop_ref loop, const ConnectionConfig& config, std::size_t maximum) : state_(std::make_shared<State>(loop, config, maximum)) {}
QuicTransport::~QuicTransport() { state_->cancel(); }
asio::awaitable<bool> QuicTransport::connect(std::chrono::milliseconds handshakeTimeout) { return State::connect(state_, handshakeTimeout); }
asio::awaitable<void> QuicTransport::send(std::string bytes) { return State::send(state_, std::move(bytes)); }
asio::awaitable<void> QuicTransport::sendFramed(std::string framedBytes) { return State::sendFramed(state_, std::move(framedBytes)); }
asio::awaitable<std::string> QuicTransport::receive() { return State::receive(state_); }
asio::awaitable<void> QuicTransport::close() { return State::close(state_); }
std::uint64_t QuicTransport::transferredPayloadBytes() const noexcept { return state_->payloadBytes.load(std::memory_order_relaxed); }
std::chrono::steady_clock::duration QuicTransport::connectedDuration() const noexcept {
    if (state_->connectedAt == State::Clock::time_point{}) {
        return State::Clock::duration::zero();
    }
    const auto end = state_->endedAt != State::Clock::time_point{} ? state_->endedAt : State::Clock::now();
    return end >= state_->connectedAt ? end - state_->connectedAt : State::Clock::duration::zero();
}
bool QuicTransport::orderlyClosed() const noexcept { return state_->orderlyClose.load(std::memory_order_relaxed); }
void QuicTransport::cancel() { state_->cancel(); }
} // namespace ultraterimal::agent

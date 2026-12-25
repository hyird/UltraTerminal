#include "quic.transport.h"

#include <algorithm>
#include <array>
#include <asio/experimental/awaitable_operators.hpp>
#include <asio/ip/udp.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <chrono>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <ruvia/asio_bridge.h>

#include "ultraterimal/protocol/stream.protocol.h"

namespace ultraterimal::server {
struct QuicListener::State : std::enable_shared_from_this<State> {
    ruvia::event_loop_ref loop;
    asio::ip::udp::socket socket;
    asio::steady_timer timer;
    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> context{nullptr, SSL_CTX_free};
    std::unique_ptr<SSL, decltype(&SSL_free)> listener{nullptr, SSL_free};
    std::function<void(std::unique_ptr<NativeStream>)> accepted;
    struct Waiter {
        SSL* connection = nullptr;
        asio::steady_timer* timer = nullptr;
        std::uint64_t events = 0;
    };
    std::vector<Waiter> waiters;
    std::vector<SSL*> connections;
    bool stopped = false;

    State(ruvia::event_loop_ref owner, const ServerConfig& config, std::function<void(std::unique_ptr<NativeStream>)> accept)
        : loop(owner), socket(ruvia::asio_executor(owner)), timer(ruvia::asio_executor(owner)), accepted(std::move(accept)) {
        context.reset(SSL_CTX_new(OSSL_QUIC_server_method()));
        if (!context || SSL_CTX_use_certificate_chain_file(context.get(), config.nativeCertificateFile.string().c_str()) != 1 || SSL_CTX_use_PrivateKey_file(context.get(), config.nativeKeyFile.string().c_str(), SSL_FILETYPE_PEM) != 1 || SSL_CTX_check_private_key(context.get()) != 1) {
            throw std::runtime_error("Native QUIC server identity unavailable");
        }
        SSL_CTX_set_alpn_select_cb(context.get(), [](SSL*, const unsigned char** output, unsigned char* length, const unsigned char* input, unsigned inputLength, void*) -> int {
            unsigned char* selected = nullptr;
            if (SSL_select_next_proto(&selected, length, protocol::kNativeAlpnWire.data(), static_cast<unsigned>(protocol::kNativeAlpnWire.size()), input, inputLength) != OPENSSL_NPN_NEGOTIATED) {
                return SSL_TLSEXT_ERR_ALERT_FATAL;
            }
            *output = selected;
            return SSL_TLSEXT_ERR_OK; }, nullptr);
        const asio::ip::udp::endpoint endpoint(asio::ip::make_address(config.nativeAddress), config.nativePort);
        socket.open(endpoint.protocol());
        {
            asio::error_code bufferError;
            socket.set_option(asio::socket_base::send_buffer_size(4 * 1024 * 1024), bufferError);
            if (bufferError) {
                bufferError.clear();
                socket.set_option(asio::socket_base::send_buffer_size(2 * 1024 * 1024), bufferError);
            }
            bufferError.clear();
            socket.set_option(asio::socket_base::receive_buffer_size(4 * 1024 * 1024), bufferError);
            if (bufferError) {
                bufferError.clear();
                socket.set_option(asio::socket_base::receive_buffer_size(2 * 1024 * 1024), bufferError);
            }
        }
        socket.bind(endpoint);
        socket.non_blocking(true);
        auto descriptor = socket.native_handle();
        if (descriptor > static_cast<decltype(descriptor)>(std::numeric_limits<int>::max())) {
            throw std::runtime_error("QUIC socket descriptor overflow");
        }
        listener.reset(SSL_new_listener(context.get(), 0));
        if (!listener || SSL_set_fd(listener.get(), static_cast<int>(descriptor)) != 1 || SSL_set_blocking_mode(listener.get(), 0) != 1 || SSL_listen(listener.get()) != 1) {
            throw std::runtime_error("Native QUIC listen failed");
        }
    }
    void addConnection(SSL* connection) {
        if (std::find(connections.begin(), connections.end(), connection) == connections.end()) {
            connections.push_back(connection);
        }
    }
    void removeConnection(SSL* connection) {
        const auto it = std::find(connections.begin(), connections.end(), connection);
        if (it != connections.end()) {
            *it = connections.back();
            connections.pop_back();
        }
    }
    void wakeReadyWaiters() {
        if (waiters.empty()) {
            return;
        }
        std::vector<SSL_POLL_ITEM> items;
        std::vector<std::size_t> pollIndices;
        items.reserve(waiters.size());
        pollIndices.reserve(waiters.size());
        for (std::size_t i = 0; i < waiters.size(); ++i) {
            if (waiters[i].events == 0) {
                waiters[i].timer->cancel();
                continue;
            }
            SSL_POLL_ITEM item{};
            item.desc = SSL_as_poll_descriptor(waiters[i].connection);
            item.events = waiters[i].events;
            items.push_back(item);
            pollIndices.push_back(i);
        }
        if (items.empty()) {
            return;
        }
        static constexpr timeval kZeroTimeout{0, 0};
        std::size_t readyCount = 0;
        if (SSL_poll(items.data(), items.size(), sizeof(SSL_POLL_ITEM), &kZeroTimeout, SSL_POLL_FLAG_NO_HANDLE_EVENTS, &readyCount) != 1) {
            for (const auto idx : pollIndices) {
                waiters[idx].timer->cancel();
            }
            return;
        }
        if (readyCount == 0) {
            return;
        }
        // Snapshot waiter timers by index while canceling because cancellations only post onto the same loop.
        for (std::size_t k = 0; k < items.size(); ++k) {
            if (items[k].revents != 0) {
                waiters[pollIndices[k]].timer->cancel();
            }
        }
    }
    void wake() {
        for (const auto& entry : waiters) {
            entry.timer->cancel();
        }
    }
    void stop() {
        stopped = true;
        timer.cancel();
        asio::error_code ignored;
        socket.cancel(ignored);
        socket.close(ignored);
        wake();
    }
    class Stream final : public NativeStream {
      public:
        Stream(std::shared_ptr<State> owner, std::unique_ptr<SSL, decltype(&SSL_free)> connection)
            : owner_(std::move(owner)), connection_(std::move(connection)), readWake_(ruvia::asio_executor(owner_->loop)), writeWake_(ruvia::asio_executor(owner_->loop)) {
            // Only the listener pump advances network state and then wakes all
            // pending operations. An implicit tick inside one stream's I/O can
            // consume events belonging to another sleeping operation.
            if (SSL_set_blocking_mode(connection_.get(), 0) != 1 ||
                SSL_set_event_handling_mode(connection_.get(), SSL_VALUE_EVENT_HANDLING_MODE_EXPLICIT) != 1) {
                throw std::runtime_error("Cannot configure nonblocking QUIC stream");
            }
            (void)SSL_set_feature_request_uint(connection_.get(), SSL_VALUE_QUIC_IDLE_TIMEOUT, 90000);
            ERR_clear_error();
            std::unique_ptr<BIO_ADDR, decltype(&BIO_ADDR_free)> addr(BIO_ADDR_new(), BIO_ADDR_free);
            if (addr) {
                bool gotPeer = false;
#if OPENSSL_VERSION_NUMBER >= 0x40000000L
                gotPeer = SSL_get_peer_addr(connection_.get(), addr.get()) == 1;
#endif
                if (!gotPeer) {
                    if (BIO* rbio = SSL_get_rbio(connection_.get())) {
                        gotPeer = BIO_dgram_get_peer(rbio, addr.get()) > 0;
                    }
                }
                if (gotPeer) {
                    if (char* host = BIO_ADDR_hostname_string(addr.get(), 1)) {
                        peerAddress_.assign(host);
                        OPENSSL_free(host);
                    }
                }
            }
            owner_->addConnection(connection_.get());
        }
        std::string remoteAddress() const override { return peerAddress_; }
        bool isQuic() const noexcept override { return true; }
        ~Stream() override {
            abortConnection();
            owner_->removeConnection(connection_.get());
            owner_->timer.cancel();
        }
        static constexpr std::uint64_t kAlwaysWake = 0;
        static constexpr std::uint64_t kReadEvents =
            SSL_POLL_EVENT_RE | SSL_POLL_EVENT_ISB | SSL_POLL_EVENT_ISU | SSL_POLL_EVENT_EC | SSL_POLL_EVENT_ECD | SSL_POLL_EVENT_F;
        static constexpr std::uint64_t kWriteEvents =
            SSL_POLL_EVENT_WE | SSL_POLL_EVENT_OSB | SSL_POLL_EVENT_OSU | SSL_POLL_EVENT_EC | SSL_POLL_EVENT_ECD | SSL_POLL_EVENT_F;
        asio::awaitable<void> handshake() override {
            while (!SSL_is_init_finished(connection_.get())) {
                requireOpen();
                ERR_clear_error();
                const int result = SSL_do_handshake(connection_.get());
                if (result != 1) {
                    requireRetry(result);
                    co_await wait(readWake_, kAlwaysWake);
                }
            }
            const unsigned char* selected = nullptr;
            unsigned length = 0;
            SSL_get0_alpn_selected(connection_.get(), &selected, &length);
            if (length != sizeof(protocol::kNativeAlpn) - 1 || std::string_view(reinterpret_cast<const char*>(selected), length) != protocol::kNativeAlpn) {
                throw std::runtime_error("Native QUIC ALPN required");
            }
            co_return;
        }
        asio::awaitable<void> read(std::span<std::byte> bytes) override {
            while (!bytes.empty()) {
                requireOpen();
                ERR_clear_error();
                std::size_t received = 0;
                const int result = SSL_read_ex(connection_.get(), bytes.data(), bytes.size(), &received);
                if (result == 1 && received) {
                    bytes = bytes.subspan(received);
                    owner_->timer.cancel();
                } else {
                    requireRetry(result);
                    co_await wait(readWake_, kReadEvents);
                }
            }
        }
        asio::awaitable<void> write(std::span<const std::byte> bytes) override {
            bool attempted = false;
            while (!bytes.empty()) {
                requireOpen();
                ERR_clear_error();
                std::size_t sent = 0;
                const int result = SSL_write_ex(connection_.get(), bytes.data(), bytes.size(), &sent);
                if (!attempted || (result == 1 && sent)) {
                    owner_->timer.cancel();
                }
                attempted = true;
                if (result == 1 && sent) {
                    bytes = bytes.subspan(sent);
                } else {
                    requireRetry(result);
                    co_await wait(writeWake_, kWriteEvents);
                }
            }
        }
        asio::awaitable<void> writeRecord(std::span<const std::byte> header, std::span<const std::byte> payload) override {
            if (header.size() + payload.size() <= writeBuffer_.size()) {
                std::memcpy(writeBuffer_.data(), header.data(), header.size());
                if (!payload.empty()) {
                    std::memcpy(writeBuffer_.data() + header.size(), payload.data(), payload.size());
                }
                co_await write(std::span<const std::byte>(writeBuffer_.data(), header.size() + payload.size()));
                co_return;
            }
            co_await write(header);
            co_await write(payload);
        }
        void cancel() override {
            if (closed_) {
                return;
            }
            closed_ = true;
            readWake_.cancel();
            writeWake_.cancel();
            owner_->timer.cancel();
        }
        asio::awaitable<void> close() override {
            cancel();
            // Keep the connection in the listener pump while OpenSSL flushes
            // admitted responses and retransmits its close notification.
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            int previousShutdown = -1;
            while (!owner_->stopped && std::chrono::steady_clock::now() < deadline) {
                ERR_clear_error();
                const int result = SSL_shutdown_ex(connection_.get(), SSL_SHUTDOWN_FLAG_NO_BLOCK, nullptr, 0);
                if (result == 1) {
                    co_return;
                }
                if (result < 0) {
                    const auto reason = SSL_get_error(connection_.get(), result);
                    if (reason != SSL_ERROR_WANT_READ && reason != SSL_ERROR_WANT_WRITE) {
                        break;
                    }
                }
                const int shutdown = SSL_get_shutdown(connection_.get());
                if (shutdown != previousShutdown) {
                    previousShutdown = shutdown;
                    owner_->timer.cancel();
                }
                co_await wait(readWake_, kAlwaysWake, deadline);
            }
            abortConnection();
        }

      private:
        void abortConnection() {
            if (owner_->stopped) {
                return;
            }
            (void)SSL_shutdown_ex(connection_.get(), SSL_SHUTDOWN_FLAG_NO_BLOCK | SSL_SHUTDOWN_FLAG_RAPID | SSL_SHUTDOWN_FLAG_NO_STREAM_FLUSH, nullptr, 0);
            (void)SSL_handle_events(connection_.get());
            // This tick can process other connections on the shared socket.
            owner_->wakeReadyWaiters();
        }
        void requireOpen() const {
            if (closed_ || owner_->stopped) {
                throw std::runtime_error("Native QUIC stream closed");
            }
        }
        void requireRetry(int result) {
            const int reason = SSL_get_error(connection_.get(), result);
            if (reason != SSL_ERROR_WANT_READ && reason != SSL_ERROR_WANT_WRITE) {
                throw std::runtime_error("Native QUIC stream failed");
            }
        }
        asio::awaitable<void> wait(asio::steady_timer& timer, std::uint64_t events) {
            requireOpen();
            co_await wait(timer, events, std::chrono::steady_clock::time_point::max());
            requireOpen();
        }
        asio::awaitable<void> wait(asio::steady_timer& timer, std::uint64_t events, std::chrono::steady_clock::time_point deadline) {
            timer.expires_at(deadline);
            owner_->waiters.push_back({connection_.get(), &timer, events});
            struct Registration {
                State& owner;
                asio::steady_timer* timer;
                ~Registration() {
                    auto& list = owner.waiters;
                    for (std::size_t i = 0; i < list.size(); ++i) {
                        if (list[i].timer == timer) {
                            list[i] = list.back();
                            list.pop_back();
                            break;
                        }
                    }
                }
            } registration{*owner_, &timer};
            asio::error_code ignored;
            co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ignored));
        }
        std::shared_ptr<State> owner_;
        std::unique_ptr<SSL, decltype(&SSL_free)> connection_;
        asio::steady_timer readWake_, writeWake_;
        std::array<std::byte, 4096> writeBuffer_{};
        std::string peerAddress_;
        bool closed_ = false;
    };
    static asio::awaitable<void> run(std::shared_ptr<State> self) {
        try {
            while (!self->stopped) {
                ERR_clear_error();
                if (SSL_handle_events(self->listener.get()) != 1) {
                    throw std::runtime_error("Native QUIC listener failed");
                }
                while (auto* rawConnection = SSL_accept_connection(self->listener.get(), SSL_ACCEPT_CONNECTION_NO_BLOCK)) {
                    std::unique_ptr<SSL, decltype(&SSL_free)> connection(rawConnection, SSL_free);
                    try {
                        self->accepted(std::make_unique<Stream>(self, std::move(connection)));
                    } catch (const std::exception&) {
                    }
                }
                for (auto* connection : self->connections) {
                    (void)SSL_handle_events(connection);
                }
                self->wakeReadyWaiters();
                auto deadline = std::chrono::steady_clock::time_point::max();
                bool writeDesired = false;
                const auto inspect = [&](SSL* connection) {
                    timeval timeout{};
                    int infinite = 0;
                    if (SSL_get_event_timeout(connection, &timeout, &infinite) == 1 && !infinite) {
                        deadline = std::min(deadline, std::chrono::steady_clock::now() + std::chrono::seconds(timeout.tv_sec) + std::chrono::microseconds(timeout.tv_usec));
                    }
                    writeDesired = writeDesired || SSL_net_write_desired(connection);
                };
                inspect(self->listener.get());
                for (auto* connection : self->connections) {
                    inspect(connection);
                }
                self->timer.expires_at(deadline);
                asio::error_code socketError, timerError;
                using namespace asio::experimental::awaitable_operators;
                const auto event = co_await (self->socket.async_wait(writeDesired ? asio::ip::udp::socket::wait_write : asio::ip::udp::socket::wait_read, asio::redirect_error(asio::use_awaitable, socketError)) || self->timer.async_wait(asio::redirect_error(asio::use_awaitable, timerError)));
                if (event.index() == 0 && socketError && !self->stopped && socketError != asio::error::operation_aborted) {
                    asio::steady_timer backoff(self->socket.get_executor());
                    backoff.expires_after(std::chrono::milliseconds(20));
                    asio::error_code ignored;
                    co_await backoff.async_wait(asio::redirect_error(asio::use_awaitable, ignored));
                }
            }
        } catch (...) {
            self->stop();
            throw;
        }
    }
};
QuicListener::QuicListener(ruvia::event_loop_ref loop, const ServerConfig& config, std::function<void(std::unique_ptr<NativeStream>)> accept) : state_(std::make_shared<State>(loop, config, std::move(accept))) {}
QuicListener::~QuicListener() { stop(); }
asio::awaitable<void> QuicListener::run() { return State::run(state_); }
void QuicListener::stop() { state_->stop(); }
} // namespace ultraterimal::server

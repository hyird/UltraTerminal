#include "tls.transport.h"

#include <algorithm>
#include <array>
#include <asio/connect.hpp>
#include <asio/ip/address.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/redirect_error.hpp>
#include <asio/ssl.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <atomic>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <utility>

#include <openssl/ssl.h>
#include <ruvia/asio_bridge.h>

#ifdef __linux__
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#elif defined(_WIN32)
#include <mstcpip.h>
#endif

#include "deadline.runtime.h"
#include "ultraterimal/protocol/stream.protocol.h"

namespace ultraterimal::agent {
namespace {
void configureTcpSocket(asio::ip::tcp::socket& socket) noexcept {
    asio::error_code optionError;
    socket.set_option(asio::ip::tcp::no_delay(true), optionError);
    socket.set_option(asio::socket_base::keep_alive(true), optionError);
    const auto handle = socket.native_handle();
#ifdef __linux__
    constexpr char kBbr[] = "bbr";
    (void)::setsockopt(handle, IPPROTO_TCP, TCP_CONGESTION, kBbr, sizeof(kBbr) - 1);
    const int keepIdle = 20;
    const int keepInterval = 10;
    const int keepCount = 3;
    (void)::setsockopt(handle, IPPROTO_TCP, TCP_KEEPIDLE, &keepIdle, sizeof(keepIdle));
    (void)::setsockopt(handle, IPPROTO_TCP, TCP_KEEPINTVL, &keepInterval, sizeof(keepInterval));
    (void)::setsockopt(handle, IPPROTO_TCP, TCP_KEEPCNT, &keepCount, sizeof(keepCount));
#elif defined(_WIN32)
    tcp_keepalive keepAlive{};
    keepAlive.onoff = 1;
    keepAlive.keepalivetime = 20000;
    keepAlive.keepaliveinterval = 10000;
    DWORD returned = 0;
    (void)::WSAIoctl(handle, SIO_KEEPALIVE_VALS, &keepAlive, sizeof(keepAlive), nullptr, 0, &returned, nullptr, nullptr);
#else
    (void)handle;
#endif
}
} // namespace
struct TlsTransport::State : std::enable_shared_from_this<State> {
    static constexpr std::size_t kCoalesceThreshold = 16384;
    ConnectionConfig config;
    std::size_t maximum;
    asio::ssl::context context{asio::ssl::context::tls_client};
    asio::ip::tcp::resolver resolver;
    asio::ssl::stream<asio::ip::tcp::socket> stream;
    ScopedDeadline connectDeadline;
    ScopedDeadline writeDeadline;
    ScopedDeadline readDeadline;
    std::array<char, protocol::kStreamHeaderBytes + kCoalesceThreshold> sendBuffer{};
    bool started = false;
    bool connected = false;
    bool cancelled = false;
    bool reading = false;
    bool writing = false;

    State(ruvia::event_loop_ref loop, ConnectionConfig settings, std::size_t limit)
        : config(std::move(settings)), maximum(limit), resolver(ruvia::asio_executor(loop)), stream(ruvia::asio_executor(loop), context) {
        unsigned port = 0;
        const auto parsed = std::from_chars(config.port.data(), config.port.data() + config.port.size(), port);
        if (config.host.empty() || config.host.find('\0') != std::string::npos || parsed.ec != std::errc{} || parsed.ptr != config.port.data() + config.port.size() || !port || port > 65535 || config.connectTimeout <= std::chrono::seconds::zero() || maximum == 0 || maximum > protocol::kMaximumMessageBytes) {
            throw std::invalid_argument("Invalid native TLS configuration");
        }
        if (SSL_set_min_proto_version(stream.native_handle(), TLS1_3_VERSION) != 1) {
            throw std::runtime_error("Cannot require TLS 1.3");
        }
        // The context trust store is shared with its SSL instance.
        if (config.caFile.empty()) {
            context.set_default_verify_paths();
        } else {
            context.load_verify_file(config.caFile.string());
        }
        stream.set_verify_mode(asio::ssl::verify_peer);
        stream.set_verify_callback(asio::ssl::host_name_verification(config.host));
        asio::error_code ipEc;
        (void)asio::ip::make_address(config.host, ipEc);
        if (ipEc && SSL_set_tlsext_host_name(stream.native_handle(), config.host.c_str()) != 1) {
            throw std::runtime_error("Cannot set native TLS server name");
        }
        if (SSL_set_alpn_protos(stream.native_handle(), protocol::kNativeAlpnWire.data(), static_cast<unsigned>(protocol::kNativeAlpnWire.size())) != 0) {
            throw std::runtime_error("Cannot set native TLS ALPN");
        }
    }
    void cancel() {
        cancelled = true;
        connected = false;
        resolver.cancel();
        connectDeadline.disarm();
        writeDeadline.disarm();
        readDeadline.disarm();
        asio::error_code ignored;
        stream.lowest_layer().cancel(ignored);
        stream.lowest_layer().close(ignored);
    }
    static asio::awaitable<void> connect(std::shared_ptr<State> self) {
        if (self->started || self->cancelled) {
            throw std::runtime_error("Native TLS connection already used");
        }
        self->started = true;
        self->connectDeadline.arm(self->config.connectTimeout, [self] { self->cancel(); });
        try {
            const auto endpoints = co_await self->resolver.async_resolve(self->config.address.empty() ? self->config.host : self->config.address, self->config.port, asio::use_awaitable);
            co_await asio::async_connect(
                self->stream.next_layer(),
                endpoints,
                [self](const asio::error_code&, const asio::ip::tcp::endpoint&) { return !self->cancelled; },
                asio::use_awaitable);
            if (self->cancelled) {
                throw std::runtime_error("Native TLS connect cancelled");
            }
            configureTcpSocket(self->stream.next_layer());
            co_await self->stream.async_handshake(asio::ssl::stream_base::client, asio::use_awaitable);
            const unsigned char* selected = nullptr;
            unsigned length = 0;
            SSL_get0_alpn_selected(self->stream.native_handle(), &selected, &length);
            if (length != sizeof(protocol::kNativeAlpn) - 1 || std::string_view(reinterpret_cast<const char*>(selected), length) != protocol::kNativeAlpn) {
                throw std::runtime_error("Native TLS ALPN mismatch");
            }
            if (self->cancelled) {
                throw std::runtime_error("Native TLS connect cancelled");
            }
            self->connected = true;
            self->connectDeadline.disarm();
        } catch (...) {
            self->cancel();
            throw;
        }
    }
    static asio::awaitable<void> writeBuffers(std::shared_ptr<State> self, std::array<asio::const_buffer, 2> remaining, std::size_t bufferCount) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        std::size_t index = 0;
        while (index < bufferCount) {
            if (remaining[index].size() == 0) {
                ++index;
                continue;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                throw asio::system_error(asio::error::operation_aborted);
            }
            self->writeDeadline.armAt(std::min(deadline, now + std::chrono::seconds(15)), [self] { self->cancel(); });
            const auto written = co_await self->stream.async_write_some(
                std::span<const asio::const_buffer>(remaining.data() + index, bufferCount - index),
                asio::use_awaitable);
            self->writeDeadline.disarm();
            if (written == 0) {
                throw asio::system_error(asio::error::eof);
            }
            std::size_t advance = written;
            while (index < bufferCount && advance > 0) {
                if (advance >= remaining[index].size()) {
                    advance -= remaining[index].size();
                    ++index;
                } else {
                    remaining[index] += advance;
                    advance = 0;
                }
            }
        }
    }
    static asio::awaitable<void> send(std::shared_ptr<State> self, std::string bytes) {
        const auto header = protocol::encodeStreamHeader(bytes.size(), self->maximum);
        if (!self->connected || self->writing || !header) {
            throw std::runtime_error("Invalid native TLS write state or size");
        }
        self->writing = true;
        try {
            std::array<asio::const_buffer, 2> remaining{};
            std::size_t bufferCount = 0;
            if (bytes.size() <= kCoalesceThreshold) {
                std::memcpy(self->sendBuffer.data(), header->data(), header->size());
                std::memcpy(self->sendBuffer.data() + header->size(), bytes.data(), bytes.size());
                remaining[0] = asio::buffer(self->sendBuffer.data(), header->size() + bytes.size());
                bufferCount = 1;
            } else {
                remaining[0] = asio::buffer(*header);
                remaining[1] = asio::buffer(bytes);
                bufferCount = 2;
            }
            co_await writeBuffers(self, remaining, bufferCount);
            self->writing = false;
        } catch (...) {
            self->writing = false;
            self->cancel();
            throw;
        }
    }
    static asio::awaitable<void> sendFramed(std::shared_ptr<State> self, std::string framedBytes) {
        if (!self->connected || self->writing || framedBytes.size() <= protocol::kStreamHeaderBytes || framedBytes.size() > protocol::kStreamHeaderBytes + self->maximum) {
            throw std::runtime_error("Invalid native TLS framed write state or size");
        }
        self->writing = true;
        try {
            std::array<asio::const_buffer, 2> remaining{asio::buffer(framedBytes), asio::const_buffer{}};
            co_await writeBuffers(self, remaining, 1);
            self->writing = false;
        } catch (...) {
            self->writing = false;
            self->cancel();
            throw;
        }
    }
    static asio::awaitable<void> readPart(std::shared_ptr<State> self, asio::mutable_buffer buffer, bool waitForRecord) {
        const auto deadline = waitForRecord ? std::chrono::steady_clock::time_point::max() : std::chrono::steady_clock::now() + std::chrono::seconds(60);
        std::size_t received = 0;
        while (received < buffer.size()) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                throw asio::system_error(asio::error::operation_aborted);
            }
            // An idle channel has no record deadline until its first header byte.
            if (!waitForRecord || received != 0) {
                self->readDeadline.armAt(std::min(deadline, now + std::chrono::seconds(15)), [self] { self->cancel(); });
            }
            const auto count = co_await self->stream.async_read_some(buffer + received, asio::use_awaitable);
            self->readDeadline.disarm();
            if (count == 0) {
                throw asio::system_error(asio::error::eof);
            }
            received += count;
        }
    }
    static asio::awaitable<std::string> receive(std::shared_ptr<State> self) {
        if (!self->connected || self->reading) {
            throw std::runtime_error("Invalid native TLS read state");
        }
        self->reading = true;
        try {
            for (;;) {
                protocol::StreamHeader header{};
                co_await readPart(self, asio::buffer(header), true);
                const auto decoded = protocol::decodeStreamHeader(header, self->maximum);
                if (!decoded) {
                    throw std::runtime_error("Invalid native TLS record length");
                }
                if (decoded->keepalive) {
                    continue;
                }
                std::string bytes(decoded->bodyBytes, '\0');
                co_await readPart(self, asio::buffer(bytes), false);
                if (decoded->padded) {
                    const auto payloadSize = protocol::validatePaddedStreamPayloadSize(std::as_bytes(std::span(bytes)), self->maximum);
                    if (!payloadSize) {
                        throw std::runtime_error("Invalid native TLS padded record");
                    }
                    bytes.erase(0, protocol::kStreamPadLengthBytes);
                    bytes.resize(*payloadSize);
                }
                self->reading = false;
                co_return bytes;
            }
        } catch (...) {
            self->reading = false;
            self->cancel();
            throw;
        }
    }
    static asio::awaitable<void> close(std::shared_ptr<State> self) {
        if (self->cancelled) {
            co_return;
        }
        // The owner must stop its reader/writer before orderly TLS shutdown.
        if (!self->connected || self->reading || self->writing) {
            self->cancel();
            co_return;
        }
        self->connected = false;
        self->connectDeadline.arm(self->config.connectTimeout, [self] { self->cancel(); });
        asio::error_code ec;
        co_await self->stream.async_shutdown(asio::redirect_error(asio::use_awaitable, ec));
        self->cancel();
        if (ec && ec != asio::ssl::error::stream_truncated && ec != asio::error::eof &&
            ec != asio::error::connection_reset && ec != asio::error::broken_pipe) {
            throw asio::system_error(ec);
        }
    }
};
TlsTransport::TlsTransport(ruvia::event_loop_ref loop, const ConnectionConfig& config, std::size_t maximum) : state_(std::make_shared<State>(loop, config, maximum)) {}
TlsTransport::~TlsTransport() { state_->cancel(); }
asio::awaitable<void> TlsTransport::connect() { return State::connect(state_); }
asio::awaitable<void> TlsTransport::send(std::string bytes) { return State::send(state_, std::move(bytes)); }
asio::awaitable<void> TlsTransport::sendFramed(std::string framedBytes) { return State::sendFramed(state_, std::move(framedBytes)); }
asio::awaitable<std::string> TlsTransport::receive() { return State::receive(state_); }
asio::awaitable<void> TlsTransport::close() { return State::close(state_); }
void TlsTransport::cancel() { state_->cancel(); }
} // namespace ultraterimal::agent

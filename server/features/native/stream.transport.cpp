#include "stream.transport.h"

#include <array>
#include <asio/read.hpp>
#include <asio/ssl/stream.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <cstring>
#include <stdexcept>

#include <openssl/ssl.h>

#ifdef __linux__
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#endif

#include "ultraterimal/protocol/stream.protocol.h"

namespace ultraterimal::server {
namespace {
void configureTcpSocket(asio::ip::tcp::socket& socket) noexcept {
    asio::error_code optionError;
    socket.set_option(asio::ip::tcp::no_delay(true), optionError);
    socket.set_option(asio::socket_base::keep_alive(true), optionError);
#ifdef __linux__
    const auto handle = socket.native_handle();
    constexpr char kBbr[] = "bbr";
    (void)::setsockopt(handle, IPPROTO_TCP, TCP_CONGESTION, kBbr, sizeof(kBbr) - 1);
    const int keepIdle = 20;
    const int keepInterval = 10;
    const int keepCount = 3;
    (void)::setsockopt(handle, IPPROTO_TCP, TCP_KEEPIDLE, &keepIdle, sizeof(keepIdle));
    (void)::setsockopt(handle, IPPROTO_TCP, TCP_KEEPINTVL, &keepInterval, sizeof(keepInterval));
    (void)::setsockopt(handle, IPPROTO_TCP, TCP_KEEPCNT, &keepCount, sizeof(keepCount));
#endif
}
class TlsStream final : public NativeStream {
  public:
    TlsStream(asio::ip::tcp::socket socket, asio::ssl::context& context) : socket_(std::move(socket), context) {
        asio::error_code ignored;
        const auto endpoint = socket_.next_layer().remote_endpoint(ignored);
        if (!ignored) {
            peerAddress_ = endpoint.address().to_string();
        }
    }
    std::string remoteAddress() const override { return peerAddress_; }
    asio::awaitable<void> handshake() override {
        configureTcpSocket(socket_.next_layer());
        co_await socket_.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
        const unsigned char* selected = nullptr;
        unsigned length = 0;
        SSL_get0_alpn_selected(socket_.native_handle(), &selected, &length);
        if (length != sizeof(protocol::kNativeAlpn) - 1 || std::string_view(reinterpret_cast<const char*>(selected), length) != protocol::kNativeAlpn) {
            throw std::runtime_error("Native TLS ALPN required");
        }
    }
    asio::awaitable<void> read(std::span<std::byte> bytes) override {
        co_await asio::async_read(socket_, asio::buffer(bytes.data(), bytes.size()), asio::use_awaitable);
    }
    asio::awaitable<void> write(std::span<const std::byte> bytes) override {
        co_await asio::async_write(socket_, asio::buffer(bytes.data(), bytes.size()), asio::use_awaitable);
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
        const std::array<asio::const_buffer, 2> buffers{
            asio::buffer(header.data(), header.size()),
            asio::buffer(payload.data(), payload.size()),
        };
        co_await asio::async_write(socket_, buffers, asio::use_awaitable);
    }
    void cancel() override {
        asio::error_code ignored;
        socket_.lowest_layer().cancel(ignored);
        socket_.lowest_layer().close(ignored);
    }
    asio::awaitable<void> close() override { co_return; }

  private:
    asio::ssl::stream<asio::ip::tcp::socket> socket_;
    std::array<std::byte, 16384> writeBuffer_{};
    std::string peerAddress_;
};
} // namespace
std::unique_ptr<NativeStream> makeTlsStream(asio::ip::tcp::socket socket, asio::ssl::context& context) { return std::make_unique<TlsStream>(std::move(socket), context); }
} // namespace ultraterimal::server

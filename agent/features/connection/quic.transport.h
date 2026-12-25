#pragma once

#include <asio/awaitable.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include <ruvia/event_loop_ref.h>

#include "connection.config.h"
#include "ultraterimal/protocol/message.protocol.h"

namespace ultraterimal::agent {
class QuicTransport {
  public:
    QuicTransport(ruvia::event_loop_ref loop, const ConnectionConfig& config, std::size_t maximumMessageBytes = protocol::kMaximumMessageBytes);
    ~QuicTransport();
    QuicTransport(const QuicTransport&) = delete;
    QuicTransport& operator=(const QuicTransport&) = delete;
    // False permits TLS fallback after an unavailable UDP path. Authentication
    // and protocol failures throw and must never trigger a silent downgrade.
    asio::awaitable<bool> connect(std::chrono::milliseconds handshakeTimeout = std::chrono::milliseconds(2500));
    asio::awaitable<void> send(std::string bytes);
    asio::awaitable<void> sendFramed(std::string framedBytes);
    asio::awaitable<std::string> receive();
    // Orderly shutdown after application I/O ends; bounded to two seconds.
    asio::awaitable<void> close();
    std::uint64_t transferredPayloadBytes() const noexcept;
    std::chrono::steady_clock::duration connectedDuration() const noexcept;
    bool orderlyClosed() const noexcept;
    void cancel();

  private:
    struct State;
    std::shared_ptr<State> state_;
};
} // namespace ultraterimal::agent

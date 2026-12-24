#pragma once
#include <cstdint>
#include <deque>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include <ruvia/task.h>
#include <ruvia/worker_signal.h>

#include "ultraterimal/protocol/message.protocol.h"

namespace ultraterimal::agent {
inline std::string encodeControl(const wire::Envelope& message) {
    auto bytes = protocol::encodeMessage(message);
    if (!bytes || bytes->size() > protocol::kMaximumControlBytes) {
        throw std::runtime_error("Cannot encode control message");
    }
    return std::move(*bytes);
}

// Connection-local: there is no way to reopen a closed delivery target.
class ControlSendQueue {
  public:
    explicit ControlSendQueue(const ruvia::worker_ref& worker) : writeReady_(worker) {}
    bool empty() const noexcept { return outbound_.empty(); }
    bool closed() const noexcept { return closed_; }
    void close() {
        closed_ = true;
        outbound_.clear();
        writeReady_.notify();
    }
    void enqueue(wire::Envelope message) {
        if (closed_) {
            return;
        }
        if (sequence_ == std::numeric_limits<std::uint64_t>::max()) {
            throw std::runtime_error("Control sequence exhausted");
        }
        message.set_protocol_version(protocol::kVersion);
        message.set_sequence(++sequence_);
        auto bytes = encodeControl(message);
        if (outbound_.size() >= 64 || queuedBytes_ + bytes.size() > 1024 * 1024) {
            throw std::runtime_error("Control send queue exhausted");
        }
        outbound_.push_back(std::move(bytes));
        queuedBytes_ += outbound_.back().size();
        if (outbound_.size() == 1) {
            writeReady_.notify();
        }
    }
    ruvia::task<std::optional<std::string>> next() {
        while (!closed_ && outbound_.empty()) {
            co_await writeReady_.wait();
        }
        if (closed_) {
            co_return std::nullopt;
        }
        auto bytes = std::move(outbound_.front());
        outbound_.pop_front();
        queuedBytes_ -= bytes.size();
        co_return bytes;
    }

  private:
    ruvia::worker_signal writeReady_;
    std::deque<std::string> outbound_;
    std::size_t queuedBytes_ = 0;
    std::uint64_t sequence_ = 1; // The handshake used sequence 1.
    bool closed_ = false;
};
} // namespace ultraterimal::agent

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <ruvia/task.h>

#include "common/mailbox.h"
#include "ultraterimal/protocol/native.protocol.h"

namespace ultraterimal::server {
inline constexpr std::size_t kNativeHandshakesPerIp = 8;
enum class NativeCloseCause { kUnknown,
                              kAuthorizationTimeout,
                              kReadTimeout,
                              kWriteTimeout,
                              kReadFailed,
                              kWriteFailed,
                              kHandshakeFailed,
                              kRuntimeFailed,
                              kServerAbort };
inline std::string_view nativeCloseCauseName(NativeCloseCause cause) {
    switch (cause) {
    case NativeCloseCause::kUnknown:
        return "unknown";
    case NativeCloseCause::kAuthorizationTimeout:
        return "authorization_timeout";
    case NativeCloseCause::kReadTimeout:
        return "read_timeout";
    case NativeCloseCause::kWriteTimeout:
        return "write_timeout";
    case NativeCloseCause::kReadFailed:
        return "read_failed";
    case NativeCloseCause::kWriteFailed:
        return "write_failed";
    case NativeCloseCause::kHandshakeFailed:
        return "handshake_failed";
    case NativeCloseCause::kRuntimeFailed:
        return "runtime_failed";
    case NativeCloseCause::kServerAbort:
        return "server_abort";
    }
    return "unknown";
}
struct NativePayload {
    std::string bytes;
    std::shared_ptr<std::atomic<std::size_t>> budget;
    std::size_t reservedSize = 0;
    NativePayload(std::size_t size, std::shared_ptr<std::atomic<std::size_t>> allocationBudget)
        : budget(std::move(allocationBudget)), reservedSize(size) {
        const auto previous = budget->fetch_add(size);
        if (previous + size > 256 * 1024 * 1024) {
            budget->fetch_sub(size);
            throw std::runtime_error("Native receive budget exceeded");
        }
        try {
            bytes.resize(size);
        } catch (...) {
            budget->fetch_sub(size);
            throw;
        }
    }
    ~NativePayload() { budget->fetch_sub(reservedSize, std::memory_order_acq_rel); }
    NativePayload(const NativePayload&) = delete;
    NativePayload& operator=(const NativePayload&) = delete;
};
class NativeMessage {
  public:
    explicit NativeMessage(std::shared_ptr<NativePayload> payload) : payload_(std::move(payload)) {}
    bool is_binary() const { return true; }
    std::string_view text() const { return payload_->bytes; }
    std::string takeBytes() { return std::move(payload_->bytes); }

  private:
    std::shared_ptr<NativePayload> payload_;
};
// The bounded channels are the only interface between the native Ruvia Worker
// and the Web/business Worker. Protocol handlers never touch native sockets.
class NativeChannel {
  public:
    explicit NativeChannel(ruvia::worker_ref networkWorker)
        : outgoing(networkWorker), readCredit(networkWorker), initialized(std::move(networkWorker)) {}
    void attach(ruvia::worker_ref businessWorker) {
        incoming.emplace(businessWorker);
        writeDone.emplace(std::move(businessWorker));
        attached.store(true);
        if (!initialized.push(true)) {
            incoming->close();
            writeDone->close();
            throw std::runtime_error("Native channel setup cancelled");
        }
    }
    ruvia::task<std::optional<NativeMessage>> read(std::optional<std::chrono::milliseconds> timeout = std::nullopt) {
        auto result = co_await incoming->receive({.timeout_ = timeout});
        if (!result.has_value()) {
            co_return std::nullopt;
        }
        // Preserve already-received messages even if the network side closed readCredit right after enqueueing.
        (void)readCredit.push(true);
        co_return std::move(result).take_value();
    }
    ruvia::task<void> binary(std::string bytes) {
        if (bytes.empty() || bytes.size() > protocol::kMaximumMessageBytes || !outgoing.push(std::move(bytes))) {
            throw std::runtime_error("Native write rejected");
        }
        auto result = co_await writeDone->receive();
        if (!result.has_value() || !result.value()) {
            throw std::runtime_error("Native write failed");
        }
    }
    void abort() { abortNetwork(); }
    void recordCloseCause(NativeCloseCause cause) {
        auto unknown = NativeCloseCause::kUnknown;
        (void)closeCause.compare_exchange_strong(unknown, cause);
    }
    void closeQueues() {
        outgoing.close();
        readCredit.close();
        initialized.close();
        if (attached.load()) {
            incoming->close();
            writeDone->close();
        }
    }
    std::function<void()> abortNetwork;
    std::atomic<NativeCloseCause> closeCause = NativeCloseCause::kUnknown;
    std::atomic<bool> attached = false;
    Mailbox<std::string> outgoing;
    Mailbox<bool> readCredit, initialized;
    std::optional<Mailbox<NativeMessage>> incoming;
    std::optional<Mailbox<bool>> writeDone;
};
} // namespace ultraterimal::server

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <stdexcept>
#include <utility>

#include <ruvia/task.h>
#include <ruvia/worker_ref.h>
#include <ruvia/worker_signal.h>

#include "ultraterimal/protocol/message.protocol.h"

namespace ultraterimal::agent {
// One owner-loop writer. Budget includes the active write; its immutable
// sidecar survives header/body mutation and is released only by this queue.
class DesktopSendQueue {
  public:
    using Clock = std::chrono::steady_clock;
    struct Entry {
        wire::Envelope message;
        Clock::time_point receivedAt, enqueuedAt;
        bool samplePipeline;
        std::uint32_t optimizationContract;
        Entry(Entry&& other) noexcept
            : message(std::move(other.message)), receivedAt(other.receivedAt), enqueuedAt(other.enqueuedAt), samplePipeline(other.samplePipeline), optimizationContract(other.optimizationContract), owner_(std::exchange(other.owner_, nullptr)), bytes_(other.bytes_) {}
        Entry& operator=(Entry&&) = delete;
        Entry(const Entry&) = delete;
        Entry& operator=(const Entry&) = delete;
        std::size_t accountedBytes() const { return bytes_; }

      private:
        friend class DesktopSendQueue;
        Entry(wire::Envelope value, DesktopSendQueue* owner, std::size_t bytes, bool sample, Clock::time_point received, std::uint32_t contract)
            : message(std::move(value)), receivedAt(received), enqueuedAt(Clock::now()), samplePipeline(sample), optimizationContract(contract), owner_(owner), bytes_(bytes) {}
        DesktopSendQueue* owner_;
        std::size_t bytes_;
    };
    DesktopSendQueue(ruvia::worker_ref worker, std::size_t capacity, std::size_t maximumBytes)
        : worker_(std::move(worker)), ready_(worker_), space_(worker_), capacity_(capacity), maximumBytes_(maximumBytes) {}
    // Best effort diagnostics never suspend a video writer for control space.
    bool trySend(wire::Envelope message, bool samplePipeline = false, std::uint32_t optimizationContract = 0) {
        const auto bytes = message.ByteSizeLong();
        return enqueueWithBytes(std::move(message), bytes, samplePipeline, Clock::now(), optimizationContract);
    }
    ruvia::task<bool> send(wire::Envelope message, bool samplePipeline = false, std::uint32_t optimizationContract = 0) {
        const auto receivedAt = Clock::now();
        const auto bytes = message.ByteSizeLong();
        if (bytes > maximumBytes_) {
            co_return false;
        }
        while (!closed_ && (count_ >= capacity_ || bytes > maximumBytes_ - bytes_)) {
            co_await space_.wait();
        }
        co_return enqueueWithBytes(std::move(message), bytes, samplePipeline, receivedAt, optimizationContract);
    }
    ruvia::task<std::optional<Entry>> receive() {
        while (!closed_ && queue_.empty()) {
            co_await ready_.wait();
        }
        if (closed_) {
            co_return std::nullopt;
        }
        auto entry = std::move(queue_.front());
        queue_.pop_front();
        co_return std::move(entry);
    }
    void complete(Entry& entry) {
        if (entry.owner_ != this) {
            throw std::logic_error("Desktop queue completion has wrong owner or was already released");
        }
        entry.owner_ = nullptr;
        --count_;
        bytes_ -= entry.bytes_;
        space_.notify();
    }
    std::size_t pendingBytes() const { return bytes_; }
    std::size_t pendingCount() const { return count_; }
    void close() {
        if (closed_) {
            return;
        }
        closed_ = true;
        for (const auto& entry : queue_) {
            --count_;
            bytes_ -= entry.bytes_;
        }
        queue_.clear();
        ready_.notify();
        space_.notify();
    }

  private:
    bool enqueueWithBytes(wire::Envelope message, std::size_t bytes, bool samplePipeline, Clock::time_point receivedAt, std::uint32_t optimizationContract) {
        if (closed_ || count_ >= capacity_ || bytes > maximumBytes_ - bytes_) {
            return false;
        }
        queue_.push_back(Entry(std::move(message), this, bytes, samplePipeline, receivedAt, optimizationContract));
        ++count_;
        bytes_ += bytes;
        if (queue_.size() == 1) {
            ready_.notify();
        }
        return true;
    }
    ruvia::worker_ref worker_;
    ruvia::worker_signal ready_, space_;
    std::deque<Entry> queue_;
    std::size_t capacity_, maximumBytes_, count_ = 0, bytes_ = 0;
    bool closed_ = false;
};
} // namespace ultraterimal::agent

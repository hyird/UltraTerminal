#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <google/protobuf/io/coded_stream.h>

#include "ultraterimal/protocol/file.protocol.h"

namespace ultraterimal::agent {
// The request owns the validated cursor for the duration of this directory scan.
class FileListPage {
  public:
    explicit FileListPage(const wire::FileListRequest& request, std::string normalized = {}, std::string parent = {})
        : after_(protocol::fileListCursorKey(request.after())) {
        result_.set_request_id(request.request_id());
        result_.set_success(true);
        result_.set_normalized_path(std::move(normalized));
        result_.set_parent_path(std::move(parent));
        // Reserve the longest possible continuation (type prefix, name, tag and length).
        bytes_ = result_.ByteSizeLong() + fieldBytes(2 + protocol::kMaximumFileListNameBytes);
    }

    template <typename Name>
    void add(Name&& name, bool directory, std::uint64_t size, std::int64_t modified) {
        const protocol::FileListKey key{directory, name};
        if (!(after_ < key) || (overBudget() && !(key < protocol::fileListKey(entries_.front())))) {
            return;
        }
        auto& entry = entries_.emplace_back();
        entry.set_name(std::string(std::forward<Name>(name)));
        entry.set_directory(directory);
        entry.set_size(size);
        entry.set_modified_unix_seconds(modified);
        bytes_ += fieldBytes(entry.ByteSizeLong());
        std::push_heap(entries_.begin(), entries_.end(), less);

        // Keep the smallest prefix plus its first non-fitting entry. A shorter name
        // later in the scan must never jump over that entry to fill a byte gap.
        while (overBudget()) {
            const auto largestBytes = fieldBytes(entries_.front().ByteSizeLong());
            if (entries_.size() - 1 <= protocol::kMaximumFileListEntries && bytes_ - largestBytes <= protocol::kMaximumFileListControlBytes) {
                break;
            }
            std::pop_heap(entries_.begin(), entries_.end(), less);
            entries_.pop_back();
            bytes_ -= largestBytes;
        }
    }

    wire::FileListResult finish() {
        const bool more = overBudget();
        std::sort_heap(entries_.begin(), entries_.end(), less);
        if (more) {
            entries_.pop_back();
            const auto& last = entries_.back();
            result_.set_next_cursor((last.directory() ? "d:" : "f:") + last.name());
        }
        result_.mutable_entries()->Reserve(static_cast<int>(entries_.size()));
        for (auto& entry : entries_) {
            *result_.add_entries() = std::move(entry);
        }
        return std::move(result_);
    }

  private:
    static bool less(const wire::FileEntry& left, const wire::FileEntry& right) noexcept {
        return protocol::fileListKey(left) < protocol::fileListKey(right);
    }
    static std::size_t fieldBytes(std::size_t payload) noexcept {
        // Both entries and next_cursor have a single-byte protobuf tag.
        return 1 + google::protobuf::io::CodedOutputStream::VarintSize32(static_cast<std::uint32_t>(payload)) + payload;
    }
    bool overBudget() const noexcept {
        return entries_.size() > protocol::kMaximumFileListEntries || bytes_ > protocol::kMaximumFileListControlBytes;
    }

    protocol::FileListKey after_;
    wire::FileListResult result_;
    std::size_t bytes_;
    std::vector<wire::FileEntry> entries_;
};
} // namespace ultraterimal::agent

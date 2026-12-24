#include <array>
#include <asio/co_spawn.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>

#include <ruvia/asio_bridge.h>
#include <ruvia/worker_pool.h>

#include "platform/file_list.protocol.h"
#include "platform/platform.transport.h"

namespace {
void require(bool condition, const char* reason) {
    if (!condition) {
        throw std::runtime_error(reason);
    }
}

void checkLargeDirectoryPages() {
    using namespace ultraterimal;
    // Reverse enumeration places the first directory beyond the former 8000-entry scan limit.
    constexpr std::size_t files = 8001;
    constexpr auto numberedDirs = protocol::kMaximumFileListEntries - 1;
    constexpr auto dirs = numberedDirs + 2;
    wire::FileListRequest request;
    request.set_request_id(1);
    std::size_t seen = 0;
    do {
        agent::FileListPage page(request, "/test", "/");
        for (std::size_t i = files; i > 0; --i) {
            page.add(std::to_string(10000 + i), false, i, 0);
        }
        page.add("a:\\dir", true, 0, 0);
        page.add("A:\\dir", true, 0, 0);
        for (std::size_t i = numberedDirs; i > 0; --i) {
            page.add(std::to_string(20000 + i), true, 0, 0);
        }
        const auto result = page.finish();
        require(result.success() && result.entries_size() > 0 && result.ByteSizeLong() <= protocol::kMaximumFileListControlBytes, "Invalid directory page");
        if (seen == 0) {
            require(result.next_cursor() == "d:A:\\dir", "Page did not break at the case-sensitive tie");
        }
        for (const auto& entry : result.entries()) {
            require(seen < dirs + files && entry.directory() == (seen < dirs), "Unexpected directory order or duplicate entry");
            if (seen < numberedDirs) {
                require(entry.name() == std::to_string(20001 + seen), "Directory skipped or repeated");
            } else if (seen < dirs) {
                require(entry.name() == (seen == numberedDirs ? "A:\\dir" : "a:\\dir"), "Case-distinct entry skipped or repeated");
            } else {
                const auto file = seen - dirs + 1;
                require(entry.name() == std::to_string(10000 + file) && entry.size() == file, "File skipped, repeated or mismatched");
            }
            ++seen;
        }
        request.set_after(result.next_cursor());
    } while (!request.after().empty());
    require(seen == dirs + files, "Listing ended before the last file");
}

void checkDirectoryBytePages(const std::filesystem::path& root) {
    using namespace ultraterimal;
    std::filesystem::create_directory(root);
    wire::FileListRequest request;
    request.set_request_id(2);
    request.set_path(root.string());
    const auto empty = agent::listPlatformFiles(request);
    require(empty.success() && !empty.entries_size() && empty.next_cursor().empty(), "Empty directory did not terminate");
    request.set_after("f:../escape");
    const auto invalid = agent::listPlatformFiles(request);
    require(!invalid.success() && invalid.error() == wire::FILE_ERROR_INVALID_PATH && invalid.next_cursor().empty(), "Invalid file cursor accepted");
    request.clear_after();
    const auto name = [](int index) { return std::to_string(1000 + index) + ":\\\\" + std::string(220, 'x'); };
    constexpr int count = 250;
    for (int i = count - 1; i >= 0; --i) {
        require(std::ofstream(root / name(i)).good(), "Could not create long listing entry");
    }
    const auto first = agent::listPlatformFiles(request);
    require(first.success() && first.entries_size() > 0 && first.entries_size() < count &&
                first.ByteSizeLong() <= protocol::kMaximumFileListControlBytes && first.next_cursor() == "f:" + name(first.entries_size() - 1),
            "Long-name listing did not return a usable continuation");
    for (int i = 0; i < first.entries_size(); ++i) {
        require(first.entries(i).name() == name(i), "Unexpected name before page boundary");
    }
    // Removing the boundary item must not invalidate a stateless continuation.
    std::filesystem::remove(root / name(first.entries_size() - 1));
    request.set_after(first.next_cursor());
    const auto last = agent::listPlatformFiles(request);
    require(last.success() && last.next_cursor().empty() && first.entries_size() + last.entries_size() == count, "Incomplete directory continuation");
    for (int i = 0; i < last.entries_size(); ++i) {
        require(last.entries(i).name() == name(first.entries_size() + i), "Unexpected name after page boundary");
    }
    std::filesystem::remove_all(root);
}

std::uint16_t readLe16(const std::string& data, std::size_t offset) {
    return static_cast<std::uint16_t>(static_cast<unsigned char>(data[offset])) |
           (static_cast<std::uint16_t>(static_cast<unsigned char>(data[offset + 1])) << 8);
}

std::uint32_t readLe32(const std::string& data, std::size_t offset) {
    return static_cast<std::uint32_t>(static_cast<unsigned char>(data[offset])) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(data[offset + 1])) << 8) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(data[offset + 2])) << 16) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(data[offset + 3])) << 24);
}

class FakeRestartPlatform final : public ultraterimal::agent::SystemRestartPlatform {
  public:
    bool eligible = true;
    std::unordered_set<std::string> seenOps;
    std::uint32_t initiateCode = 0;
    int initiateCount = 0;

    bool isEligible() noexcept override { return eligible; }
    bool persistOperation(std::string_view opId) override { return seenOps.emplace(opId).second; }
    std::uint32_t initiatePlannedRestart() noexcept override {
        ++initiateCount;
        return initiateCode;
    }
};
} // namespace

int main() {
    using namespace ultraterimal;
    const auto tempRoot = std::filesystem::temp_directory_path() / ("ultraterimal-linux-test-" + std::to_string(::getpid()));
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);
    std::filesystem::create_directories(tempRoot / "sub", ec);
    try {
        // 1. Credential save/load with 0600 permissions.
        const auto credPath = tempRoot / "device.bin";
        agent::saveCredential(credPath, "secret-token-value");
        require(agent::loadCredential(credPath) == "secret-token-value", "Credential roundtrip failed");
        struct stat st{};
        require(::stat(credPath.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600, "Credential mode is not 0600");

        // 2. Capability detection reflects SSH/PTY-only Linux agent.
        const auto caps = agent::detectCapabilities();
        require(caps.conpty && !caps.mediaFoundationPresent && caps.attachedDisplays == 0, "Capabilities mismatch");

        // 3. File list, stat, upload sink, and streaming ZIP64 archive (symlinks skipped).
        {
            std::ofstream out(tempRoot / "alpha.txt", std::ios::binary);
            out << "hello linux agent";
        }
        {
            std::ofstream out(tempRoot / "sub" / "nested.bin", std::ios::binary);
            out << "nested payload";
        }
        std::filesystem::create_directory_symlink(tempRoot, tempRoot / "loop_link", ec);

        wire::FileListRequest listReq;
        listReq.set_request_id(1);
        listReq.set_path("");
        const auto rootList = agent::listPlatformFiles(listReq);
        require(rootList.success() && rootList.normalized_path() == "/", "Empty path did not list /");

        listReq.set_path(tempRoot.string());
        const auto listed = agent::listPlatformFiles(listReq);
        require(listed.success() && listed.normalized_path() == tempRoot.lexically_normal().string(), "Directory list failed");
        require(listed.entries_size() >= 2, "Missing expected directory entries");
        checkLargeDirectoryPages();
        checkDirectoryBytePages(tempRoot / "pages");

        wire::FileStatRequest statReq;
        statReq.set_request_id(2);
        statReq.set_path((tempRoot / "alpha.txt").string());
        const auto statRes = agent::statPlatformFile(statReq);
        require(statRes.success() && statRes.exists() && !statRes.directory() && statRes.size() == 17, "Stat failed");

        auto upload = agent::FileUploadSink::open((tempRoot / "uploaded.txt").string(), false);
        require(upload.has_value(), "Upload open failed");
        require((*upload)->writeChunk("part-1-") == wire::FILE_ERROR_NONE, "Write chunk 1 failed");
        require((*upload)->writeChunk("part-2") == wire::FILE_ERROR_NONE, "Write chunk 2 failed");
        require((*upload)->commit() == wire::FILE_ERROR_NONE, "Upload commit failed");

        auto duplicate = agent::FileUploadSink::open((tempRoot / "uploaded.txt").string(), false);
        require(!duplicate.has_value() && duplicate.error() == wire::FILE_ERROR_ALREADY_EXISTS, "Duplicate non-overwrite upload was not rejected");

        // Long 240-byte filename upload must not hit NAME_MAX on its temporary file.
        const std::string longName(240, 'x');
        auto longUpload = agent::FileUploadSink::open((tempRoot / longName).string(), false);
        require(longUpload.has_value(), "Long filename upload open failed");
        require((*longUpload)->writeChunk("ok") == wire::FILE_ERROR_NONE, "Long filename upload write failed");
        require((*longUpload)->commit() == wire::FILE_ERROR_NONE, "Long filename upload commit failed");

        // Non-UTF-8 entry names are skipped cleanly during listing and ZIP creation.
        {
            const std::string nonUtf8Path = tempRoot.string() + "/bad\xFFname.txt";
            std::ofstream badOut(nonUtf8Path, std::ios::binary);
            badOut << "skip";
        }
        // Dangling symlink is reported consistently by statPlatformFile.
        std::filesystem::create_symlink(tempRoot / "nonexistent_target", tempRoot / "dangling_link", ec);
        {
            wire::FileStatRequest danglingReq;
            danglingReq.set_request_id(3);
            danglingReq.set_path((tempRoot / "dangling_link").string());
            const auto danglingRes = agent::statPlatformFile(danglingReq);
            require(danglingRes.success() && danglingRes.exists() && !danglingRes.directory(), "Dangling symlink stat mismatch");
        }
        {
            wire::FileListRequest utf8ListReq;
            utf8ListReq.set_request_id(4);
            utf8ListReq.set_path(tempRoot.string());
            const auto utf8List = agent::listPlatformFiles(utf8ListReq);
            require(utf8List.success(), "List with non-UTF-8 entry failed");
            for (const auto& entry : utf8List.entries()) {
                require(entry.name().find('\xFF') == std::string::npos, "Non-UTF-8 entry leaked into FileListResult");
            }
        }

        auto download = agent::FileDownloadStream::open(tempRoot.string());
        require(download.has_value() && (*download)->isArchiveZip(), "Directory download did not open ZIP stream");
        std::string zipBytes;
        while (true) {
            auto chunk = (*download)->readChunk(1024);
            require(chunk.has_value(), "ZIP stream readChunk failed");
            if (chunk->empty()) {
                break;
            }
            zipBytes += *chunk;
        }
        require(zipBytes.size() > 64 && readLe32(zipBytes, 0) == 0x04034b50, "ZIP local file header missing");
        require(zipBytes.find("nested.bin") != std::string::npos, "Nested file missing from ZIP");
        require(zipBytes.find("loop_link") == std::string::npos, "Symlink was not skipped during ZIP traversal");
        const auto eocdPos = zipBytes.rfind("\x50\x4b\x05\x06");
        require(eocdPos != std::string::npos && readLe16(zipBytes, eocdPos + 10) >= 3, "ZIP EOCD missing or invalid");

        // 4. Interactive PTY terminal spawn/write/read/resize/exit.
        {
            ruvia::worker_pool loopPool({.loop_count_ = 1, .queue_capacity_ = 16, .io_policy_ = ruvia::worker_io_policy::synchronized, .blocking_pool_ = nullptr});
            auto loop = loopPool.next_loop();
            loopPool.start();
            auto term = agent::PlatformTerminal::spawn(loop);
            term->resize(120, 40);
            std::string ptyOut;
            std::promise<void> done;
            auto doneFuture = done.get_future();
            asio::co_spawn(
                ruvia::asio_executor(loop),
                [&]() -> asio::awaitable<void> {
                    co_await term->write("echo LINUX_PTY_INTERACTIVE_OK; exit 0\n");
                    for (;;) {
                        auto chunk = co_await term->read();
                        if (chunk.empty()) {
                            break;
                        }
                        ptyOut += chunk;
                    }
                },
                [&](std::exception_ptr) { done.set_value(); });
            require(doneFuture.wait_for(std::chrono::seconds(10)) == std::future_status::ready, "PTY session timed out");
            require(term->waitExit() == 0, "PTY exit code was non-zero");
            term->close();
            loopPool.join();
            require(ptyOut.find("LINUX_PTY_INTERACTIVE_OK") != std::string::npos, "PTY interactive marker missing");
        }

        // 4b. Child PTY shell unblocks SIGINT/SIGTERM even when parent daemon blocks them.
        {
            sigset_t blocked{};
            sigemptyset(&blocked);
            sigaddset(&blocked, SIGINT);
            sigaddset(&blocked, SIGTERM);
            sigset_t previous{};
            require(::pthread_sigmask(SIG_BLOCK, &blocked, &previous) == 0, "pthread_sigmask failed");
            struct MaskGuard {
                sigset_t oldMask;
                ~MaskGuard() { (void)::pthread_sigmask(SIG_SETMASK, &oldMask, nullptr); }
            } guard{previous};

            ruvia::worker_pool loopPool({.loop_count_ = 1, .queue_capacity_ = 16, .io_policy_ = ruvia::worker_io_policy::synchronized, .blocking_pool_ = nullptr});
            auto loop = loopPool.next_loop();
            loopPool.start();
            auto term = agent::PlatformTerminal::spawn(loop);
            std::string ptyOut;
            std::promise<void> done;
            auto doneFuture = done.get_future();
            asio::co_spawn(
                ruvia::asio_executor(loop),
                [&]() -> asio::awaitable<void> {
                    co_await term->write("sleep 10 && printf 'AFTER_%s\\n' SLEEP\n");
                    asio::steady_timer timer(ruvia::asio_executor(loop));
                    timer.expires_after(std::chrono::milliseconds(200));
                    co_await timer.async_wait(asio::use_awaitable);
                    co_await term->write("\x03");
                    timer.expires_after(std::chrono::milliseconds(100));
                    co_await timer.async_wait(asio::use_awaitable);
                    co_await term->write("echo CTRL_C_WORKED; exit 0\n");
                    for (;;) {
                        auto chunk = co_await term->read();
                        if (chunk.empty()) {
                            break;
                        }
                        ptyOut += chunk;
                    }
                },
                [&](std::exception_ptr) { done.set_value(); });
            require(doneFuture.wait_for(std::chrono::seconds(8)) == std::future_status::ready, "PTY Ctrl+C test timed out");
            require(term->waitExit() == 0, "PTY Ctrl+C exit code was non-zero");
            term->close();
            loopPool.join();
            require(ptyOut.find("CTRL_C_WORKED") != std::string::npos, "Ctrl+C did not interrupt foreground command");
            require(ptyOut.find("AFTER_SLEEP") == std::string::npos, "sleep command was not interrupted by Ctrl+C");
        }

        // 5. System restart policy & state checks.
        {
            const std::string deviceId = "d-" + std::string(64, 'b');
            const auto now = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
            FakeRestartPlatform platform;
            wire::WindowsRestartRequest req;
            req.set_device_id(deviceId);
            req.set_operation_id(std::string(64, 'a'));
            req.set_expires_at_unix_seconds(now + 300);
            const auto ok = agent::handleSystemRestart(deviceId, req, platform, now);
            require(ok.status() == wire::WindowsRestartResult::ACCEPTED && platform.initiateCount == 1,
                    "Eligible Linux restart was not accepted");

            const auto duplicate = agent::handleSystemRestart(deviceId, req, platform, now);
            require(duplicate.status() == wire::WindowsRestartResult::UNKNOWN && platform.initiateCount == 1,
                    "Duplicate restart was not reported unknown");

            platform.eligible = false;
            req.set_operation_id(std::string(64, 'c'));
            req.set_expires_at_unix_seconds(now + 300);
            const auto denied = agent::handleSystemRestart(deviceId, req, platform, now);
            require(denied.status() == wire::WindowsRestartResult::FAILED && platform.initiateCount == 1,
                    "Non-root restart was not rejected");
        }

        std::filesystem::remove_all(tempRoot, ec);
        std::cout << "Linux platform tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::filesystem::remove_all(tempRoot, ec);
        std::cerr << error.what() << '\n';
        return 1;
    }
}

#include <algorithm>
#include <array>
#include <asio/buffer.hpp>
#include <asio/redirect_error.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/windows/stream_handle.hpp>
#include <asio/write.hpp>
#include <mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <windows.h>

#include <bcrypt.h>
#include <sddl.h>

#include "platform/platform.transport.h"
#include "platform/windows/handle.types.h"
#include "ultraterimal/protocol/message.protocol.h"

namespace ultraterimal::agent {
namespace {

void requireWin32(BOOL success, const char* operation) {
    if (!success) {
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), operation);
    }
}

void requireHresult(HRESULT result, const char* operation) {
    if (FAILED(result)) {
        throw std::system_error(static_cast<int>(result), std::system_category(), operation);
    }
}

std::wstring currentUserSidString() {
    HANDLE token = nullptr;
    requireWin32(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token), "OpenProcessToken");
    UniqueHandle tokenGuard(token);
    DWORD size = 0;
    (void)GetTokenInformation(tokenGuard.get(), TokenUser, nullptr, 0, &size);
    if (!size) {
        requireWin32(FALSE, "GetTokenInformation size");
    }
    std::vector<std::byte> buf(size);
    requireWin32(GetTokenInformation(tokenGuard.get(), TokenUser, buf.data(), size, &size), "GetTokenInformation");
    UniqueLocalMem<wchar_t> rawSid;
    requireWin32(ConvertSidToStringSidW(reinterpret_cast<const TOKEN_USER*>(buf.data())->User.Sid, rawSid.put()), "ConvertSidToStringSidW");
    return std::wstring(rawSid.get());
}

std::pair<UniqueHandle, UniqueHandle> createOverlappedPipePair(bool agentWritesToChild) {
    std::array<unsigned char, 16> random{};
    if (BCryptGenRandom(nullptr, random.data(), static_cast<ULONG>(random.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
        throw std::runtime_error("Cannot create ConPTY pipe identity");
    }
    std::wstring name = L"\\\\.\\pipe\\Ultraterimal-pty-";
    constexpr wchar_t kDigits[] = L"0123456789abcdef";
    for (const auto byte : random) {
        name.push_back(kDigits[byte >> 4]);
        name.push_back(kDigits[byte & 15]);
    }
    const std::wstring sddl = L"D:P(A;;GA;;;" + currentUserSidString() + L")";
    PSECURITY_DESCRIPTOR rawSd = nullptr;
    requireWin32(ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &rawSd, nullptr), "ConvertStringSecurityDescriptorToSecurityDescriptorW");
    struct SdGuard {
        PSECURITY_DESCRIPTOR value;
        ~SdGuard() {
            if (value) {
                LocalFree(value);
            }
        }
    } sdGuard{rawSd};
    SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), rawSd, FALSE};
    const DWORD serverMode = (agentWritesToChild ? PIPE_ACCESS_OUTBOUND : PIPE_ACCESS_INBOUND) | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE;
    UniqueHandle server(CreateNamedPipeW(name.c_str(), serverMode, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536, 65536, 0, &sa));
    if (!server) {
        requireWin32(FALSE, "CreateNamedPipeW");
    }
    const DWORD clientAccess = agentWritesToChild ? GENERIC_READ : GENERIC_WRITE;
    UniqueHandle client(CreateFileW(name.c_str(), clientAccess, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr));
    if (!client) {
        requireWin32(FALSE, "CreateFileW pipe");
    }
    return {std::move(server), std::move(client)};
}

class ScopedPseudoConsole {
  public:
    using CloseFn = decltype(&ClosePseudoConsole);
    ScopedPseudoConsole() = default;
    ~ScopedPseudoConsole() { reset(); }
    ScopedPseudoConsole(const ScopedPseudoConsole&) = delete;
    ScopedPseudoConsole& operator=(const ScopedPseudoConsole&) = delete;

    void reset(HPCON handle = nullptr, CloseFn closeFn = nullptr) noexcept {
        if (handle_ && closeFn_) {
            closeFn_(handle_);
        }
        handle_ = handle;
        closeFn_ = closeFn;
    }

    HPCON get() const noexcept { return handle_; }
    explicit operator bool() const noexcept { return handle_ != nullptr; }

  private:
    HPCON handle_ = nullptr;
    CloseFn closeFn_ = nullptr;
};

class WindowsTerminal final : public PlatformTerminal {
  public:
    explicit WindowsTerminal(ruvia::event_loop loop)
        : input_(loop.executor()), output_(loop.executor()) {
        const auto kernel = GetModuleHandleW(L"kernel32.dll");
        create_ = reinterpret_cast<decltype(&CreatePseudoConsole)>(GetProcAddress(kernel, "CreatePseudoConsole"));
        resize_ = reinterpret_cast<decltype(&ResizePseudoConsole)>(GetProcAddress(kernel, "ResizePseudoConsole"));
        close_ = reinterpret_cast<decltype(&ClosePseudoConsole)>(GetProcAddress(kernel, "ClosePseudoConsole"));
        if (!create_ || !resize_ || !close_) {
            throw std::runtime_error("ConPTY is unavailable");
        }

        auto [agentWrite, conptyRead] = createOverlappedPipePair(true);
        auto [agentRead, conptyWrite] = createOverlappedPipePair(false);

        HPCON rawConsole = nullptr;
        requireHresult(create_({80, 25}, conptyRead.get(), conptyWrite.get(), 0, &rawConsole), "CreatePseudoConsole");
        console_.reset(rawConsole, close_);
        conptyRead.reset();
        conptyWrite.reset();

        SIZE_T attrSize = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
        std::vector<std::byte> attrStorage(attrSize);
        auto* attrList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrStorage.data());
        requireWin32(InitializeProcThreadAttributeList(attrList, 1, 0, &attrSize), "InitializeProcThreadAttributeList");
        struct AttrGuard {
            LPPROC_THREAD_ATTRIBUTE_LIST list;
            ~AttrGuard() { DeleteProcThreadAttributeList(list); }
        } attrGuard{attrList};
        requireWin32(UpdateProcThreadAttribute(attrList, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, console_.get(), sizeof(HPCON), nullptr, nullptr), "UpdateProcThreadAttribute");

        job_.reset(CreateJobObjectW(nullptr, nullptr));
        if (!job_) {
            requireWin32(FALSE, "CreateJobObjectW");
        }
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        requireWin32(SetInformationJobObject(job_.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits)), "SetInformationJobObject");

        std::array<wchar_t, MAX_PATH> sysDir{};
        const auto len = GetSystemDirectoryW(sysDir.data(), static_cast<UINT>(sysDir.size()));
        if (!len || len >= sysDir.size()) {
            throw std::runtime_error("Cannot resolve Windows system directory");
        }
        const std::wstring exe = std::wstring(sysDir.data(), len) + L"\\cmd.exe";
        std::wstring cmd = L"\"" + exe + L"\"";
        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup.lpAttributeList = attrList;
        PROCESS_INFORMATION proc{};
        requireWin32(CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                                    EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED, nullptr, sysDir.data(), &startup.StartupInfo, &proc),
                     "CreateProcessW");
        process_.reset(proc.hProcess);
        UniqueHandle thread(proc.hThread);
        if (!AssignProcessToJobObject(job_.get(), process_.get())) {
            const auto err = GetLastError();
            TerminateProcess(process_.get(), err);
            throw std::system_error(static_cast<int>(err), std::system_category(), "AssignProcessToJobObject");
        }
        if (ResumeThread(thread.get()) == static_cast<DWORD>(-1)) {
            requireWin32(FALSE, "ResumeThread");
        }

        output_.assign(agentWrite.get());
        agentWrite.release();
        input_.assign(agentRead.get());
        agentRead.release();
    }

    ~WindowsTerminal() override { close(); }

    asio::awaitable<std::string> read() override {
        asio::error_code ec;
        const auto count = co_await input_.async_read_some(asio::buffer(readBuffer_), asio::redirect_error(asio::use_awaitable, ec));
        if (ec || count == 0) {
            co_return std::string{};
        }
        co_return std::string(readBuffer_.data(), count);
    }

    asio::awaitable<void> write(std::string bytes) override {
        if (bytes.empty()) {
            co_return;
        }
        co_await asio::async_write(output_, asio::buffer(bytes), asio::use_awaitable);
    }

    void resize(std::uint32_t columns, std::uint32_t rows) override {
        std::lock_guard lock(mutex_);
        if (console_ && !closed_) {
            const SHORT c = static_cast<SHORT>(std::clamp<std::uint32_t>(columns, 1, protocol::kMaximumTerminalColumns));
            const SHORT r = static_cast<SHORT>(std::clamp<std::uint32_t>(rows, 1, protocol::kMaximumTerminalRows));
            (void)resize_(console_.get(), {c, r});
        }
    }

    std::uint32_t waitExit() override {
        UniqueHandle dupProcess;
        {
            std::lock_guard lock(mutex_);
            if (!process_) {
                return exitCode_;
            }
            HANDLE rawDup = nullptr;
            if (!DuplicateHandle(GetCurrentProcess(), process_.get(), GetCurrentProcess(), &rawDup, SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, 0)) {
                return exitCode_;
            }
            dupProcess.reset(rawDup);
        }
        (void)WaitForSingleObject(dupProcess.get(), 2000);
        DWORD code = 0;
        if (GetExitCodeProcess(dupProcess.get(), &code) && code != STILL_ACTIVE) {
            std::lock_guard lock(mutex_);
            exitCode_ = code;
            return code;
        }
        return 0;
    }

    void close() noexcept override {
        std::lock_guard lock(mutex_);
        if (closed_) {
            return;
        }
        closed_ = true;
        asio::error_code ignored;
        input_.cancel(ignored);
        input_.close(ignored);
        output_.cancel(ignored);
        output_.close(ignored);
        console_.reset();
        if (job_) {
            TerminateJobObject(job_.get(), 0);
            job_.reset();
        }
        if (process_) {
            process_.reset();
        }
    }

  private:
    std::mutex mutex_;
    asio::windows::stream_handle input_;
    asio::windows::stream_handle output_;
    std::array<char, 16384> readBuffer_{};
    ScopedPseudoConsole console_;
    UniqueHandle job_;
    UniqueHandle process_;
    decltype(&CreatePseudoConsole) create_ = nullptr;
    decltype(&ResizePseudoConsole) resize_ = nullptr;
    decltype(&ClosePseudoConsole) close_ = nullptr;
    std::uint32_t exitCode_ = 0;
    bool closed_ = false;
};
} // namespace

std::unique_ptr<PlatformTerminal> PlatformTerminal::spawn(ruvia::event_loop loop) {
    return std::make_unique<WindowsTerminal>(std::move(loop));
}
} // namespace ultraterimal::agent

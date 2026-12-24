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
#include <winpty.h>

#include <windows.h>

#include <bcrypt.h>
#include <ruvia/asio_bridge.h>
#include <sddl.h>

#include "platform/platform.transport.h"
#include "platform/windows/handle.types.h"
#include "platform/windows/win32_platform.transport.h"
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

struct SystemCmdPaths {
    std::wstring systemDir;
    std::wstring executable;
    std::wstring commandLine;
};

SystemCmdPaths resolveCmdPaths() {
    std::array<wchar_t, MAX_PATH> sysDir{};
    const auto len = GetSystemDirectoryW(sysDir.data(), static_cast<UINT>(sysDir.size()));
    if (!len || len >= sysDir.size()) {
        throw std::runtime_error("Cannot resolve Windows system directory");
    }
    SystemCmdPaths paths;
    paths.systemDir.assign(sysDir.data(), len);
    paths.executable = paths.systemDir + L"\\cmd.exe";
    paths.commandLine = L"\"" + paths.executable + L"\"";
    return paths;
}

std::uint32_t waitChildProcessExit(std::mutex& mutex, const UniqueHandle& process, std::uint32_t& exitCode) {
    UniqueHandle dupProcess;
    {
        std::lock_guard lock(mutex);
        if (!process) {
            return exitCode;
        }
        HANDLE rawDup = nullptr;
        if (!DuplicateHandle(GetCurrentProcess(), process.get(), GetCurrentProcess(), &rawDup, SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, 0)) {
            return exitCode;
        }
        dupProcess.reset(rawDup);
    }
    (void)WaitForSingleObject(dupProcess.get(), 2000);
    DWORD code = 0;
    if (GetExitCodeProcess(dupProcess.get(), &code) && code != STILL_ACTIVE) {
        std::lock_guard lock(mutex);
        exitCode = code;
        return code;
    }
    return 0;
}

class WinptyError {
  public:
    ~WinptyError() { reset(); }
    winpty_error_ptr_t* put() noexcept {
        reset();
        return &err_;
    }
    void reset() noexcept {
        if (err_) {
            winpty_error_free(err_);
            err_ = nullptr;
        }
    }
    std::string message(const char* fallback) const {
        if (!err_) {
            return fallback;
        }
        const LPCWSTR wide = winpty_error_msg(err_);
        if (!wide || !*wide) {
            return fallback;
        }
        const int needed = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
        if (needed <= 1) {
            return fallback;
        }
        std::string utf8(static_cast<std::size_t>(needed - 1), '\0');
        if (WideCharToMultiByte(CP_UTF8, 0, wide, -1, utf8.data(), needed, nullptr, nullptr) <= 0) {
            return fallback;
        }
        return utf8;
    }

  private:
    winpty_error_ptr_t err_ = nullptr;
};

struct WinptyConfigDeleter {
    void operator()(winpty_config_t* cfg) const noexcept { winpty_config_free(cfg); }
};
struct WinptySpawnConfigDeleter {
    void operator()(winpty_spawn_config_t* cfg) const noexcept { winpty_spawn_config_free(cfg); }
};
struct WinptyHandleDeleter {
    void operator()(winpty_t* wp) const noexcept { winpty_free(wp); }
};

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
    explicit WindowsTerminal(ruvia::event_loop_ref loop)
        : input_(ruvia::asio_executor(loop)), output_(ruvia::asio_executor(loop)) {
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

        const auto paths = resolveCmdPaths();
        std::wstring cmd = paths.commandLine;
        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup.lpAttributeList = attrList;
        PROCESS_INFORMATION proc{};
        requireWin32(CreateProcessW(paths.executable.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                                    EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED, nullptr, paths.systemDir.c_str(), &startup.StartupInfo, &proc),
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

    std::uint32_t waitExit() override { return waitChildProcessExit(mutex_, process_, exitCode_); }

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

class WinptyTerminal final : public PlatformTerminal {
  public:
    explicit WinptyTerminal(ruvia::event_loop_ref loop)
        : input_(ruvia::asio_executor(loop)), output_(ruvia::asio_executor(loop)) {
        WinptyError error;
        std::unique_ptr<winpty_config_t, WinptyConfigDeleter> config(winpty_config_new(0, error.put()));
        if (!config) {
            throw std::runtime_error(error.message("Cannot create winpty config"));
        }
        winpty_config_set_initial_size(config.get(), 80, 25);

        winpty_.reset(winpty_open(config.get(), error.put()));
        if (!winpty_) {
            throw std::runtime_error(error.message("Cannot start winpty agent"));
        }

        UniqueHandle conout(CreateFileW(winpty_conout_name(winpty_.get()), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
        if (!conout) {
            requireWin32(FALSE, "CreateFileW winpty conout");
        }
        UniqueHandle conin(CreateFileW(winpty_conin_name(winpty_.get()), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
        if (!conin) {
            requireWin32(FALSE, "CreateFileW winpty conin");
        }

        const auto paths = resolveCmdPaths();
        std::unique_ptr<winpty_spawn_config_t, WinptySpawnConfigDeleter> spawnConfig(
            winpty_spawn_config_new(WINPTY_SPAWN_FLAG_AUTO_SHUTDOWN, paths.executable.c_str(), paths.commandLine.c_str(), paths.systemDir.c_str(), nullptr, error.put()));
        if (!spawnConfig) {
            throw std::runtime_error(error.message("Cannot create winpty spawn config"));
        }

        HANDLE rawProcess = nullptr;
        DWORD createError = 0;
        if (!winpty_spawn(winpty_.get(), spawnConfig.get(), &rawProcess, nullptr, &createError, error.put())) {
            if (createError != 0) {
                throw std::system_error(static_cast<int>(createError), std::system_category(), "winpty_spawn");
            }
            throw std::runtime_error(error.message("winpty_spawn failed"));
        }
        process_.reset(rawProcess);

        input_.assign(conout.get());
        conout.release();
        output_.assign(conin.get());
        conin.release();
    }

    ~WinptyTerminal() override { close(); }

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
        if (winpty_ && !closed_) {
            const int c = static_cast<int>(std::clamp<std::uint32_t>(columns, 1, protocol::kMaximumTerminalColumns));
            const int r = static_cast<int>(std::clamp<std::uint32_t>(rows, 1, protocol::kMaximumTerminalRows));
            (void)winpty_set_size(winpty_.get(), c, r, nullptr);
        }
    }

    std::uint32_t waitExit() override { return waitChildProcessExit(mutex_, process_, exitCode_); }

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
        winpty_.reset();
        process_.reset();
    }

  private:
    std::mutex mutex_;
    asio::windows::stream_handle input_;
    asio::windows::stream_handle output_;
    std::array<char, 16384> readBuffer_{};
    std::unique_ptr<winpty_t, WinptyHandleDeleter> winpty_;
    UniqueHandle process_;
    std::uint32_t exitCode_ = 0;
    bool closed_ = false;
};
} // namespace

std::unique_ptr<PlatformTerminal> PlatformTerminal::spawn(ruvia::event_loop_ref loop) {
    const auto kernel = GetModuleHandleW(L"kernel32.dll");
    if (kernel && GetProcAddress(kernel, "CreatePseudoConsole") && GetProcAddress(kernel, "ResizePseudoConsole") && GetProcAddress(kernel, "ClosePseudoConsole")) {
        return std::make_unique<WindowsTerminal>(std::move(loop));
    }
    return std::make_unique<WinptyTerminal>(std::move(loop));
}
} // namespace ultraterimal::agent

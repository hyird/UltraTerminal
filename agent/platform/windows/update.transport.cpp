#include "update.transport.h"

#include <memory>
#include <stdexcept>

#include <windows.h>

#include <msi.h>

#include "config/version.config.h"
#include "handle.types.h"
#include "platform/update_package.transport.h"
#include "service.runtime.h"
#include "system_restart.transport.h"

namespace ultraterimal::agent {
bool launchAgentUpdate(const std::filesystem::path& executable, const wire::AgentUpdate& update) {
    if (!nativeSystemRestartPlatform().isSessionZeroLocalSystem() || !protocol::validHexToken64(update.operation_id()) || !protocol::newerUpdate(update, kAgentVersion)) {
        return false;
    }
    const auto root = executable.parent_path();
    const auto helper = root / L".update" / L"updater.exe";
    // Never open an existing helper (possibly a link) for writing.
    std::filesystem::remove(helper);
    std::filesystem::copy_file(executable, helper);
    std::wstring command = L"\"" + helper.native() + L"\" --apply-update";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(helper.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_BREAKAWAY_FROM_JOB, nullptr, root.c_str(), &startup, &process)) {
        return false;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

struct WindowsAgentUpdate::State {
    UniqueHandle mutex{CreateMutexW(nullptr, TRUE, L"Global\\UltraterimalAgentUpdate")};
    bool duplicate = GetLastError() == ERROR_ALREADY_EXISTS;
    std::filesystem::path directory = agentExecutablePath().parent_path();
    State() {
        if (!mutex || duplicate || !nativeSystemRestartPlatform().isSessionZeroLocalSystem() || directory.filename() != L".update") {
            throw std::runtime_error("Update process unavailable");
        }
    }
};
WindowsAgentUpdate::WindowsAgentUpdate() : state_(std::make_unique<State>()) {}
WindowsAgentUpdate::~WindowsAgentUpdate() = default;
const std::filesystem::path& WindowsAgentUpdate::directory() const { return state_->directory; }

std::uint32_t WindowsAgentUpdate::install(const wire::AgentUpdate& request) {
    const auto package = updatePackagePath(directory());
    // Pin the verified file against replacement through the MSI transaction.
    // Configuration, DPAPI material and SID-only files are not MSI components.
    UniqueHandle guard(CreateFileW(package.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!guard || !matchesUpdatePackage(package, request)) {
        return ERROR_INVALID_DATA;
    }
    MsiSetInternalUI(INSTALLUILEVEL_NONE, nullptr);
    const auto result = MsiInstallProductW(package.c_str(), L"REBOOT=ReallySuppress");
    try {
        // MSI may have removed the old service even on a rollback path.
        startService(true);
    } catch (const std::exception&) {
        if (result == ERROR_SUCCESS || result == ERROR_SUCCESS_REBOOT_REQUIRED) {
            return ERROR_SERVICE_NOT_ACTIVE;
        }
    }
    return result;
}
} // namespace ultraterimal::agent

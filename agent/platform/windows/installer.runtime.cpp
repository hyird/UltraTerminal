#include <array>
#include <filesystem>
#include <memory>
#include <shlobj.h>
#include <stdexcept>
#include <string>
#include <utility>

#include <windows.h>

#include <msi.h>
#include <msiquery.h>
#include <sddl.h>

#include "features/enrollment/enrollment.runtime.h"
#include "handle.types.h"
#include "installer.schema.h"
#include "service.runtime.h"

namespace ultraterimal::agent {
namespace {
std::string property(MSIHANDLE session, const char* name) {
    // Only ASCII gateway fields and the console's single-line command are accepted.
    std::array<char, 1025> buffer{};
    DWORD length = static_cast<DWORD>(buffer.size());
    if (MsiGetPropertyA(session, name, buffer.data(), &length) != ERROR_SUCCESS) {
        throw std::runtime_error("Cannot read installer property");
    }
    return {buffer.data(), length};
}

UINT installationError(MSIHANDLE session, const wchar_t* message) noexcept {
    PMSIHANDLE record = MsiCreateRecord(0);
    if (record && MsiRecordSetStringW(record, 0, message) == ERROR_SUCCESS) {
        MsiProcessMessage(session, INSTALLMESSAGE_ERROR, record);
    }
    return ERROR_INSTALL_FAILURE;
}

const wchar_t* validationMessage(InstallerError error) noexcept {
    switch (error) {
    case InstallerError::kHost:
        return L"请填写网关证书域名，不要包含 https://、端口或路径。";
    case InstallerError::kAddress:
        return L"请填写直连 IP 或域名，不要包含端口或路径。留空时使用证书域名连接。";
    case InstallerError::kPort:
        return L"端口必须是 1 到 65535 之间的整数。";
    case InstallerError::kCode:
        return L"请从“我的设备”复制待注册设备的完整 Windows 安装命令，或粘贴 64 位一次性注册码。";
    }
    return L"请检查安装参数。";
}

std::filesystem::path installDirectory() {
    // Never accept a filesystem path from the unelevated client.
    PWSTR folder = nullptr;
    const auto result = SHGetKnownFolderPath(FOLDERID_ProgramFilesX64, KF_FLAG_DEFAULT, nullptr, &folder);
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> owner(folder, CoTaskMemFree);
    if (FAILED(result)) {
        throw std::runtime_error("Cannot resolve Program Files");
    }
    return std::filesystem::path(folder) / L"Ultraterimal";
}

bool identityFileExists(const std::filesystem::path& file) {
    const auto attributes = GetFileAttributesW(file.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES) {
        if (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) {
            throw std::runtime_error("Invalid Agent identity file");
        }
        return true;
    }
    const auto error = GetLastError();
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) {
        return false;
    }
    // The UI runs before elevation. Protected identities must never appear unbound.
    if (error == ERROR_ACCESS_DENIED) {
        return true;
    }
    throw std::runtime_error("Cannot inspect Agent identity");
}

bool runningAsSystem() noexcept {
    // MSI can host a non-impersonating deferred action in the interactive
    // session. DPAPI isolation depends on its effective user, not its session ID.
    alignas(TOKEN_USER) std::array<BYTE, sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE> storage{};
    DWORD bytes = 0;
    return GetTokenInformation(GetCurrentThreadEffectiveToken(), TokenUser, storage.data(), static_cast<DWORD>(storage.size()), &bytes) &&
           IsWellKnownSid(reinterpret_cast<const TOKEN_USER*>(storage.data())->User.Sid, WinLocalSystemSid);
}

std::string computerName() {
    std::array<wchar_t, MAX_COMPUTERNAME_LENGTH + 1> name{};
    DWORD length = static_cast<DWORD>(name.size());
    if (!GetComputerNameW(name.data(), &length)) {
        throw std::runtime_error("Cannot read computer name");
    }
    std::array<char, MAX_COMPUTERNAME_LENGTH * 4> bytes{};
    const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, name.data(), static_cast<int>(length), bytes.data(), static_cast<int>(bytes.size()), nullptr, nullptr);
    if (size <= 0) {
        throw std::runtime_error("Invalid computer name");
    }
    return {bytes.data(), static_cast<std::size_t>(size)};
}

void registerDevice(const std::filesystem::path& root, InstallerSettings settings) {
    UniqueLocalMem<> descriptor;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)", SDDL_REVISION_1, descriptor.put(), nullptr) ||
        !SetFileSecurityW(root.c_str(), DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, descriptor.get())) {
        throw std::runtime_error("Cannot secure Agent directory");
    }
    // Reserve a new file before consuming the one-time code. Never overwrite or
    // delete an existing identity, including on a failed MSI retry.
    UniqueHandle file(CreateFileW((root / L"agent.json").c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!file) {
        throw std::runtime_error("Cannot create Agent configuration");
    }
    try {
        ConnectionConfig config;
        config.host = std::move(settings.host);
        config.address = std::move(settings.address);
        config.port = std::move(settings.port);
        config.caFile = root / L"ca.pem";
        config.credentialFile = root / L"agent.credential";
        const auto json = connectionConfigJson(enrollDevice(std::move(config), std::move(settings.code), computerName()));
        DWORD written = 0;
        if (!WriteFile(file.get(), json.data(), static_cast<DWORD>(json.size()), &written, nullptr) || written != json.size() || !FlushFileBuffers(file.get())) {
            throw std::runtime_error("Cannot save Agent configuration");
        }
    } catch (...) {
        FILE_DISPOSITION_INFO remove{TRUE};
        SetFileInformationByHandle(file.get(), FileDispositionInfo, &remove, sizeof(remove));
        throw;
    }
}
} // namespace

extern "C" __declspec(dllexport) UINT __stdcall DetectAgentIdentity(MSIHANDLE session) noexcept {
    try {
        const auto root = installDirectory();
        const bool existing = identityFileExists(root / L"agent.json") || identityFileExists(root / L"agent.credential");
        return MsiSetPropertyW(session, L"ExistingIdentity", existing ? L"1" : L"");
    } catch (...) {
        return installationError(session, L"Ultraterimal Agent：无法检查已有设备身份。请检查安装目录和权限。");
    }
}

extern "C" __declspec(dllexport) UINT __stdcall ValidateAgentSettings(MSIHANDLE session) noexcept {
    try {
        std::string data = "reuse";
        if (property(session, "ExistingIdentity").empty()) {
            InstallerSettings settings{property(session, "GatewayHost"), property(session, "GatewayAddress"), property(session, "GatewayPort"), std::string(installerCode(property(session, "EnrollmentInput")))};
            if (const auto valid = validateInstallerSettings(settings); !valid) {
                return MsiSetPropertyW(session, L"SettingsError", validationMessage(valid.error()));
            }
            data = settings.host + '|' + settings.address + '|' + settings.port + '|' + settings.code;
        }
        if (MsiSetPropertyW(session, L"EnrollmentInput", L"") != ERROR_SUCCESS || MsiSetPropertyA(session, "UTCONFIGURE", data.c_str()) != ERROR_SUCCESS) {
            return ERROR_INSTALL_FAILURE;
        }
        return MsiSetPropertyW(session, L"SettingsError", L"");
    } catch (...) {
        return MsiSetPropertyW(session, L"SettingsError", L"无法读取安装参数。请检查输入长度。");
    }
}

extern "C" __declspec(dllexport) UINT __stdcall ConfigureAgent(MSIHANDLE session) noexcept {
    const wchar_t* failure = L"Ultraterimal Agent：设备身份不完整或已更改。请检查安装目录中的配置和凭据，未覆盖已有身份。";
    try {
        if (!runningAsSystem()) {
            return installationError(session, L"Ultraterimal Agent：无法以系统账户注册设备。请使用管理员权限重新安装。");
        }
        const auto root = installDirectory();
        const auto attributes = GetFileAttributesW(root.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY) || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            return installationError(session, L"Ultraterimal Agent：安装目录不可用。");
        }
        const auto data = property(session, "CustomActionData");
        const bool reuse = data == "reuse";
        if (identityFileExists(root / L"agent.json") != reuse || identityFileExists(root / L"agent.credential") != reuse) {
            return installationError(session, failure);
        }
        if (reuse) {
            (void)loadConnectionConfig(root / L"agent.json");
        } else {
            auto settings = decodeInstallerSettings(data);
            if (!settings) {
                return installationError(session, L"Ultraterimal Agent：注册参数无效。请重新打开安装向导。");
            }
            failure = L"Ultraterimal Agent：注册失败。请检查网关地址、端口、证书和网络，并从控制台复制有效的一次性安装命令后重试。";
            registerDevice(root, std::move(*settings));
        }
        failure = L"Ultraterimal Agent：服务启动失败。设备身份已保留，请检查 Windows 服务日志后重新运行安装向导。";
        startService(true);
        return ERROR_SUCCESS;
    } catch (...) {
        // Do not expose exceptions, user input or connection data to the MSI log.
        return installationError(session, failure);
    }
}
} // namespace ultraterimal::agent

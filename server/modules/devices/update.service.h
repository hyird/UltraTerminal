#pragma once
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <ruvia/model_json.h>

#include "ultraterimal/protocol/update.protocol.h"

namespace ultraterimal::server {
RUVIA_MODEL(AgentReleaseManifest,
            RUVIA_REQUIRED_FIELD(file, ruvia::model_string),
            RUVIA_REQUIRED_FIELD(version, ruvia::model_string),
            RUVIA_REQUIRED_FIELD(sha256, ruvia::model_string));
struct AgentRelease {
    wire::AgentUpdate update;
    std::filesystem::path file;
};
inline std::optional<AgentRelease> agentRelease(const std::filesystem::path& releaseDir, std::string_view platform = "windows-x64") {
    if (releaseDir.empty()) {
        return {};
    }
    const bool isLinux = platform == "linux-x64";
    if (!isLinux && platform != "windows-x64") {
        return {};
    }
    try {
        std::ifstream stream(releaseDir / (isLinux ? "linux-agent.json" : "windows-agent.json"), std::ios::binary);
        std::string bytes(4097, '\0');
        stream.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        bytes.resize(static_cast<std::size_t>(stream.gcount()));
        if (bytes.empty() || bytes.size() > 4096) {
            return {};
        }
        auto manifest = ruvia::parse_json<AgentReleaseManifest>(bytes);
        if (!manifest) {
            return {};
        }
        auto name = manifest->get<"file">().view();
        if (name.starts_with("/assets/")) {
            name.remove_prefix(8);
        }
        const bool validName = isLinux ? (name.starts_with("ultraterimal-agent-linux-x64-") && !name.ends_with(".msi")) : name.ends_with(".msi");
        if (!validName || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.") != std::string::npos) {
            return {};
        }
        const auto canonicalRoot = std::filesystem::canonical(releaseDir);
        AgentRelease release;
        const auto direct = releaseDir / name;
        const auto nested = releaseDir / "assets" / name;
        if (std::filesystem::exists(direct)) {
            release.file = std::filesystem::canonical(direct);
            if (release.file.parent_path() != canonicalRoot) {
                return {};
            }
        } else {
            release.file = std::filesystem::canonical(nested);
            if (release.file.parent_path() != std::filesystem::canonical(releaseDir / "assets")) {
                return {};
            }
        }
        release.update.set_version(std::move(*manifest).take<"version">().take_string());
        release.update.set_sha256(std::move(*manifest).take<"sha256">().take_string());
        release.update.set_size(std::filesystem::file_size(release.file));
        if (!protocol::validUpdate(release.update)) {
            return {};
        }
        return release;
    } catch (const std::exception&) {
        return {};
    }
}
} // namespace ultraterimal::server

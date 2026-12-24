#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>

#ifndef _WIN32
#include <sys/stat.h>
#endif

#include "platform/update_package.transport.h"

namespace {
using namespace ultraterimal;
using agent::matchesUpdatePackage;
using agent::UpdatePackageWriter;

void require(bool ok, const char* message) {
    if (!ok) {
        throw std::runtime_error(message);
    }
}

struct Fixture {
    std::filesystem::path directory = std::filesystem::temp_directory_path() / ("ultraterimal-package-" + std::to_string(std::random_device{}()));
    std::filesystem::path path = agent::updatePackagePath(directory);
    wire::AgentUpdate update;

    Fixture() {
        require(std::filesystem::create_directory(directory), "Cannot create package fixture");
        update.set_operation_id(std::string(64, 'd'));
        update.set_version("2.0.1");
        update.set_size(3);
        update.set_sha256("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    }
    ~Fixture() {
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
    }
};

wire::AgentUpdateChunk chunk(std::uint64_t offset, std::string bytes) {
    wire::AgentUpdateChunk data;
    data.set_offset(offset);
    data.set_data(std::move(bytes));
    return data;
}

void exercisePublication() {
    Fixture f;
    require(!matchesUpdatePackage(f.path, f.update), "Missing package accepted");
    {
        UpdatePackageWriter interrupted(f.directory, f.update);
        interrupted.write(chunk(0, "ab"));
        require(!std::filesystem::exists(f.path), "Partial package became installable");
    }
    require(std::filesystem::is_empty(f.directory), "Abandoned update left an incomplete package");
    std::ofstream(f.path, std::ios::binary) << "old";
    for (const auto& bad : {chunk(0, "bc"), chunk(2, "bc"), chunk(1, ""), chunk(1, "b"), chunk(1, "bcd"), chunk(1, "bd")}) {
        bool rejected = false;
        try {
            UpdatePackageWriter writer(f.directory, f.update);
            writer.write(chunk(0, "a"));
            writer.write(bad);
            writer.commit();
        } catch (const std::runtime_error&) {
            rejected = true;
        }
        std::ifstream previous(f.path, std::ios::binary);
        std::string value;
        previous >> value;
        require(rejected && value == "old", "Invalid offset, length or hash replaced a previously staged package");
    }
    UpdatePackageWriter complete(f.directory, f.update);
    complete.write(chunk(0, "a"));
    complete.write(chunk(1, "bc"));
    complete.commit();
    require(matchesUpdatePackage(f.path, f.update), "Verified update was not atomically published");
    for (const char* invalid : {"abd", "ab", "abcd"}) {
        std::ofstream(f.path, std::ios::binary | std::ios::trunc) << invalid;
        require(!matchesUpdatePackage(f.path, f.update), "Installer trusted changed package contents");
    }
    std::filesystem::remove(f.path);
    require(!matchesUpdatePackage(f.directory, f.update), "Directory accepted as package");
#ifndef _WIN32
    const auto other = f.directory / "other";
    std::ofstream(other) << "abc";
    std::filesystem::create_symlink(other, f.path);
    require(!matchesUpdatePackage(f.path, f.update), "Installer followed a substituted symlink");
    std::filesystem::remove(f.path);
    require(::mkfifo(f.path.c_str(), 0600) == 0 && !matchesUpdatePackage(f.path, f.update), "Opened a non-regular package");
#endif
}
} // namespace

int main() {
    try {
        exercisePublication();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

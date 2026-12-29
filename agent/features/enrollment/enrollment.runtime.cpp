#include "enrollment.runtime.h"

#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <exception>
#include <stdexcept>
#include <utility>

#include <ruvia/asio_bridge.h>
#include <ruvia/blocking_pool.h>

#include "enrollment.transport.h"
#include "platform/platform.transport.h"
#include "ultraterimal/protocol/message.protocol.h"

namespace ultraterimal::agent {
ConnectionConfig enrollDeviceFromJson(ConnectionConfig config, std::string_view input) {
    if (input.size() > 4096) {
        throw std::runtime_error("Invalid enrollment input");
    }
    auto object = parseStringJsonObject(input);
    const auto code = object.find("code");
    const auto name = object.find("name");
    if (object.size() != 2 || code == object.end() || name == object.end()) {
        throw std::runtime_error("Enrollment requires code and name");
    }
    return enrollDevice(std::move(config), std::move(code->second), std::move(name->second));
}

ConnectionConfig enrollDevice(ConnectionConfig config, std::string code, std::string name) {
    if (!config.deviceId.empty() || !protocol::validHexToken64(code) || name.empty() || name.size() > 128 || name.find('\0') != std::string::npos) {
        throw std::runtime_error("Invalid enrollment code or device name");
    }
    std::error_code statusEc;
    const auto credStatus = std::filesystem::symlink_status(config.credentialFile, statusEc);
    if (!statusEc && std::filesystem::exists(credStatus)) {
        throw std::runtime_error("Device credential already exists; enrollment will not replace it");
    }
    if (!std::filesystem::is_directory(config.credentialFile.parent_path())) {
        throw std::runtime_error("Device credential directory does not exist");
    }
    asio::io_context io;
    ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = ruvia::blocking_pool_options{.thread_count_ = 1, .queue_capacity_ = 4}});
    EnrollmentIdentity identity;
    std::exception_ptr failure;
    asio::co_spawn(ruvia::asio_executor(attachment.loop()), exchangeEnrollment(attachment.loop(), config, std::move(code), std::move(name)), [&](std::exception_ptr error, EnrollmentIdentity value) {
        failure = error;
        identity = std::move(value);
        attachment.request_stop();
    });
    attachment.run();
    if (failure) {
        std::rethrow_exception(failure);
    }
    saveEnrolledCredential(config.credentialFile, identity.credential);
    config.deviceId = std::move(identity.deviceId);
    return config;
}
} // namespace ultraterimal::agent

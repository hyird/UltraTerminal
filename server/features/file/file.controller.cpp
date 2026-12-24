#include "features/file/file.controller.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <ruvia/model_json.h>
#include <ruvia/url_encoding.h>

#include "common/http.h"
#include "common/log.h"
#include "config/server.runtime.h"
#include "features/control/device_dispatch.runtime.h"
#include "features/file/file.runtime.h"
#include "middleware/authentication.h"
#include "ultraterimal/protocol/file.protocol.h"

namespace ultraterimal::server {
namespace {
RUVIA_MODEL(FileEntryResponse,
            RUVIA_REQUIRED_FIELD(name, ruvia::model_string),
            RUVIA_REQUIRED_FIELD(directory, bool),
            RUVIA_REQUIRED_FIELD(size, std::uint64_t),
            RUVIA_REQUIRED_FIELD(modified_unix_seconds, std::int64_t));

RUVIA_MODEL(FileListResponse,
            RUVIA_REQUIRED_FIELD(normalized_path, ruvia::model_string),
            RUVIA_REQUIRED_FIELD(parent_path, ruvia::model_string),
            RUVIA_OPTIONAL_FIELD(next_cursor, ruvia::model_string),
            RUVIA_REQUIRED_FIELD(entries, ruvia::model_array<FileEntryResponse>));

RUVIA_MODEL(FileStatResponse,
            RUVIA_REQUIRED_FIELD(exists, bool),
            RUVIA_REQUIRED_FIELD(directory, bool),
            RUVIA_REQUIRED_FIELD(size, std::uint64_t),
            RUVIA_REQUIRED_FIELD(name, ruvia::model_string));

RUVIA_MODEL(FileUploadResponse,
            RUVIA_REQUIRED_FIELD(filename, ruvia::model_string),
            RUVIA_REQUIRED_FIELD(bytes_transferred, std::uint64_t));

ruvia::http_status_code fileErrorStatus(wire::FileErrorCode error) {
    switch (error) {
    case wire::FILE_ERROR_INVALID_PATH:
    case wire::FILE_ERROR_IS_DIRECTORY:
    case wire::FILE_ERROR_NOT_DIRECTORY:
        return ruvia::http_status::bad_request;
    case wire::FILE_ERROR_NOT_FOUND:
        return ruvia::http_status::not_found;
    case wire::FILE_ERROR_PERMISSION_DENIED:
        return ruvia::http_status::forbidden;
    case wire::FILE_ERROR_FILE_LOCKED:
    case wire::FILE_ERROR_ALREADY_EXISTS:
        return ruvia::http_status::conflict;
    case wire::FILE_ERROR_LIMIT_EXCEEDED:
        return ruvia::http_status::content_too_large;
    case wire::FILE_ERROR_BUSY:
        return ruvia::http_status::too_many_requests;
    default:
        return ruvia::http_status::internal_server_error;
    }
}

std::string_view fileErrorMessage(wire::FileErrorCode error) {
    switch (error) {
    case wire::FILE_ERROR_INVALID_PATH:
        return "路径无效";
    case wire::FILE_ERROR_NOT_FOUND:
        return "文件或目录不存在";
    case wire::FILE_ERROR_PERMISSION_DENIED:
        return "无权访问目标文件或目录";
    case wire::FILE_ERROR_FILE_LOCKED:
        return "目标文件正在被其他程序占用";
    case wire::FILE_ERROR_ALREADY_EXISTS:
        return "目标文件已存在";
    case wire::FILE_ERROR_IS_DIRECTORY:
        return "目标路径是目录，无法覆盖为文件";
    case wire::FILE_ERROR_NOT_DIRECTORY:
        return "目标路径不是目录";
    case wire::FILE_ERROR_LIMIT_EXCEEDED:
        return "目录文件数或总大小超过打包上限";
    case wire::FILE_ERROR_BUSY:
        return "设备文件服务繁忙";
    case wire::FILE_ERROR_CANCELLED:
        return "文件传输已取消";
    default:
        return "文件读写失败";
    }
}

std::string safeAsciiFallbackName(std::string_view filename) {
    std::string out;
    out.reserve(filename.size());
    for (unsigned char c : filename) {
        if (c >= 0x20 && c < 0x7f && c != '"' && c != '\\' && c != ';') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('_');
        }
    }
    return out.empty() ? "download" : out;
}

ruvia::http_response fileOpenErrorResponse(ruvia::context& context, const FileSessionOpenResult& opened) {
    switch (opened.status) {
    case FileSessionOpenStatus::kDeviceBusy:
        return context.error_response({.status_ = ruvia::http_status::too_many_requests, .code_ = "transfer_busy", .message_ = "设备文件传输资源繁忙"});
    case FileSessionOpenStatus::kDispatchFailed:
        return context.error_response({.status_ = ruvia::http_status::service_unavailable, .code_ = "dispatch_failed", .message_ = "设备调度暂不可用"});
    case FileSessionOpenStatus::kDeviceUnavailable:
        return context.error_response({.status_ = ruvia::http_status::conflict, .code_ = "device_unavailable", .message_ = "设备离线或当前 Agent 版本不支持文件传输"});
    case FileSessionOpenStatus::kTimeout:
        return context.error_response({.status_ = ruvia::http_status::gateway_timeout, .code_ = "transfer_timeout", .message_ = "等待设备建立文件传输连接超时"});
    case FileSessionOpenStatus::kAborted:
        return context.error_response({.status_ = ruvia::http_status::bad_gateway, .code_ = "transfer_aborted", .message_ = "设备连接中断"});
    case FileSessionOpenStatus::kProtocolError:
        return context.error_response({.status_ = ruvia::http_status::bad_gateway, .code_ = "protocol_error", .message_ = "文件传输协议错误"});
    case FileSessionOpenStatus::kAgentError:
        return context.error_response({.status_ = fileErrorStatus(opened.agentError), .code_ = protocol::fileErrorCodeName(opened.agentError), .message_ = fileErrorMessage(opened.agentError)});
    case FileSessionOpenStatus::kOk:
        break;
    }
    return context.error_response({.status_ = ruvia::http_status::internal_server_error, .code_ = "transfer_failed", .message_ = "文件传输启动失败"});
}
} // namespace

ruvia::task<ruvia::http_response> FileController::list(ruvia::context& context) {
    const auto deviceId = std::string(context.request().query("device_id").value_or(""));
    const auto sessionId = std::string(context.request().query("session_id").value_or(""));
    wire::FileListRequest req;
    req.set_path(std::string(context.request().query("path").value_or("")));
    req.set_after(std::string(context.request().query("after").value_or("")));
    if (deviceId.empty() || deviceId.size() > 128 || sessionId.empty() || sessionId.size() > 128 || !protocol::validFilePathText(req.path(), true) || !protocol::validFileListCursor(req.after())) {
        co_return context.error_response({.status_ = ruvia::http_status::bad_request, .code_ = "invalid_request", .message_ = "Invalid device_id, session_id, path or after"});
    }
    auto& runtime = context.worker_state<ServerRuntime>();
    const auto& user = context.state().get<UserIdentity>();
    if (!(co_await runtime.sessions.authorizeDesktopFileTransfer(ruvia::db(context), user, deviceId, sessionId, false))) {
        co_return context.error_response({.status_ = ruvia::http_status::forbidden, .code_ = "forbidden", .message_ = "需要有效的远程桌面会话才能访问文件"});
    }

    const auto result = co_await requestDeviceFileList(context.worker(), runtime, deviceId, std::move(req));
    if (!result) {
        if (result.error() != DispatchError::kUnavailable) {
            co_return context.error_response({.status_ = ruvia::http_status::service_unavailable, .code_ = "dispatch_failed", .message_ = "设备调度或响应失败"});
        }
        co_return context.error_response({.status_ = ruvia::http_status::conflict, .code_ = "device_unavailable", .message_ = "设备离线或当前 Agent 版本不支持文件传输"});
    }
    if (!result->success()) {
        co_return context.error_response({.status_ = fileErrorStatus(result->error()), .code_ = protocol::fileErrorCodeName(result->error()), .message_ = fileErrorMessage(result->error())});
    }

    FileListResponse response;
    response.set<"normalized_path">(result->normalized_path());
    response.set<"parent_path">(result->parent_path());
    if (!result->next_cursor().empty()) {
        response.set<"next_cursor">(result->next_cursor());
    }
    auto& entries = response.ensure<"entries">();
    entries.reserve(static_cast<std::size_t>(result->entries_size()));
    for (const auto& item : result->entries()) {
        FileEntryResponse entry;
        entry.set<"name">(item.name());
        entry.set<"directory">(item.directory());
        entry.set<"size">(item.size());
        entry.set<"modified_unix_seconds">(item.modified_unix_seconds());
        entries.push_back(std::move(entry));
    }
    co_return jsonResponse(context, response);
}

ruvia::task<ruvia::http_response> FileController::stat(ruvia::context& context) {
    const auto deviceId = std::string(context.request().query("device_id").value_or(""));
    const auto sessionId = std::string(context.request().query("session_id").value_or(""));
    const auto path = std::string(context.request().query("path").value_or(""));
    if (deviceId.empty() || deviceId.size() > 128 || sessionId.empty() || sessionId.size() > 128 || !protocol::validFilePathText(path, false)) {
        co_return context.error_response({.status_ = ruvia::http_status::bad_request, .code_ = "invalid_request", .message_ = "Invalid device_id, session_id or path"});
    }
    auto& runtime = context.worker_state<ServerRuntime>();
    const auto& user = context.state().get<UserIdentity>();
    if (!(co_await runtime.sessions.authorizeDesktopFileTransfer(ruvia::db(context), user, deviceId, sessionId, false))) {
        co_return context.error_response({.status_ = ruvia::http_status::forbidden, .code_ = "forbidden", .message_ = "需要有效的远程桌面会话才能访问文件"});
    }

    wire::FileStatRequest req;
    req.set_path(path);
    const auto result = co_await requestDeviceFileStat(context.worker(), runtime, deviceId, std::move(req));
    if (!result) {
        if (result.error() != DispatchError::kUnavailable) {
            co_return context.error_response({.status_ = ruvia::http_status::service_unavailable, .code_ = "dispatch_failed", .message_ = "设备调度或响应失败"});
        }
        co_return context.error_response({.status_ = ruvia::http_status::conflict, .code_ = "device_unavailable", .message_ = "设备离线或当前 Agent 版本不支持文件传输"});
    }
    if (!result->success()) {
        co_return context.error_response({.status_ = fileErrorStatus(result->error()), .code_ = protocol::fileErrorCodeName(result->error()), .message_ = fileErrorMessage(result->error())});
    }

    FileStatResponse response;
    response.set<"exists">(result->exists());
    response.set<"directory">(result->directory());
    response.set<"size">(result->size());
    response.set<"name">(result->name());
    co_return jsonResponse(context, response);
}

ruvia::task<void> FileController::download(ruvia::context& context) {
    const auto deviceId = std::string(context.request().query("device_id").value_or(""));
    const auto sessionId = std::string(context.request().query("session_id").value_or(""));
    const auto path = std::string(context.request().query("path").value_or(""));
    if (deviceId.empty() || deviceId.size() > 128 || sessionId.empty() || sessionId.size() > 128 || !protocol::validFilePathText(path, false)) {
        context.respond(context.error_response({.status_ = ruvia::http_status::bad_request, .code_ = "invalid_request", .message_ = "Invalid device_id, session_id or path"}));
        co_return;
    }
    auto& runtime = context.worker_state<ServerRuntime>();
    const auto& user = context.state().get<UserIdentity>();
    if (!(co_await runtime.sessions.authorizeDesktopFileTransfer(ruvia::db(context), user, deviceId, sessionId, false))) {
        context.respond(context.error_response({.status_ = ruvia::http_status::forbidden, .code_ = "forbidden", .message_ = "需要有效的远程桌面会话才能下载文件"}));
        co_return;
    }

    auto opened = co_await openFileTransferSession(context.worker(), runtime, deviceId, wire::FileTransferStart::DOWNLOAD, path, false, context.stop_token(), std::chrono::seconds(30));
    if (opened.status != FileSessionOpenStatus::kOk) {
        context.respond(fileOpenErrorResponse(context, opened));
        co_return;
    }

    auto lease = std::move(opened.lease);
    const auto bridge = lease.bridge;
    const auto& meta = opened.meta;
    const std::string_view contentType = meta.archive_zip() ? "application/zip" : "application/octet-stream";
    std::string encodedName;
    std::string disposition = "attachment; filename=\"" + safeAsciiFallbackName(meta.filename()) + "\"; filename*=UTF-8''";
    disposition.append(ruvia::percent_encode_url_component(meta.filename(), encodedName));
    const std::string contentLength = (!meta.archive_zip() && meta.size() > 0) ? std::to_string(meta.size()) : std::string{};
    const std::array headers{
        ruvia::http_header_view{"Content-Type", contentType},
        ruvia::http_header_view{"Content-Disposition", disposition},
        ruvia::http_header_view{"Cache-Control", "no-store"},
        ruvia::http_header_view{"Content-Length", contentLength},
    };
    auto& writer = context.stream({.status_ = ruvia::http_status::ok, .headers_ = std::span(headers).first(contentLength.empty() ? 3 : 4)});
    const auto commitResult = co_await writer.commit();
    if (commitResult != ruvia::stream_commit_result::body) {
        co_return;
    }

    std::uint64_t received = 0;
    std::string finalChunk;
    while (!writer.aborted()) {
        auto nextRaw = co_await bridge->toHttp.receive({.timeout_ = std::chrono::seconds(60), .stop_token_ = context.stop_token()});
        if (!nextRaw.has_value()) {
            co_await runtime.sessions.auditFileTransfer(ruvia::db(context), user.id, deviceId, sessionId, "file.download", false, "transfer_aborted");
            throw std::runtime_error("file_download_interrupted");
        }
        auto frame = protocol::decodeFileTransferFrame(nextRaw.value());
        if (!frame) {
            throw std::runtime_error("file_download_protocol_error");
        }
        if (frame->has_chunk()) {
            const auto chunkBytes = frame->chunk().data().size();
            if (chunkBytes > (meta.archive_zip() ? std::numeric_limits<std::uint64_t>::max() : meta.size()) - received) {
                co_await runtime.sessions.auditFileTransfer(ruvia::db(context), user.id, deviceId, sessionId, "file.download", false, "size_mismatch");
                throw std::runtime_error("file_download_length_exceeded");
            }
            received += chunkBytes;
            // A Content-Length client considers the last byte a successful
            // download. Keep at most one chunk until the Agent confirms EOF.
            if (!meta.archive_zip() && received == meta.size()) {
                finalChunk = std::move(*frame->mutable_chunk()->mutable_data());
            } else {
                co_await writer.write(std::move(*frame->mutable_chunk()->mutable_data()));
            }
        } else if (frame->has_finish()) {
            if (!frame->finish().success()) {
                log::warn("file_download_failed device_id={} user_id={} error={}", deviceId, user.id, protocol::fileErrorCodeName(frame->finish().error()));
                co_await runtime.sessions.auditFileTransfer(ruvia::db(context), user.id, deviceId, sessionId, "file.download", false, std::string(protocol::fileErrorCodeName(frame->finish().error())));
                throw std::runtime_error("file_download_agent_error");
            }
            if (received != frame->finish().bytes_transferred() || (!meta.archive_zip() && received != meta.size())) {
                co_await runtime.sessions.auditFileTransfer(ruvia::db(context), user.id, deviceId, sessionId, "file.download", false, "size_mismatch");
                throw std::runtime_error("file_download_length_mismatch");
            }
            // Audit the verified device read before completing HTTP. A client
            // closing after the last byte cancels request-scoped DB operations.
            co_await runtime.sessions.auditFileTransfer(ruvia::db(context), user.id, deviceId, sessionId, "file.download", true, meta.archive_zip() ? "zip" : "file");
            if (!finalChunk.empty()) {
                co_await writer.write(std::move(finalChunk));
            }
            co_await writer.finish();
            log::info("file_download_completed device_id={} user_id={} zip={} bytes={}", deviceId, user.id, meta.archive_zip(), frame->finish().bytes_transferred());
            co_return;
        } else {
            throw std::runtime_error("file_download_unexpected_frame");
        }
    }
}

ruvia::task<ruvia::http_response> FileController::upload(ruvia::context& context) {
    const auto deviceId = std::string(context.request().query("device_id").value_or(""));
    const auto sessionId = std::string(context.request().query("session_id").value_or(""));
    const auto path = std::string(context.request().query("path").value_or(""));
    const bool overwrite = context.request().query("overwrite").value_or("0") == "1";
    if (deviceId.empty() || deviceId.size() > 128 || sessionId.empty() || sessionId.size() > 128 || !protocol::validFilePathText(path, false)) {
        co_await discardRejectedBody(context);
        co_return context.error_response({.status_ = ruvia::http_status::bad_request, .code_ = "invalid_request", .message_ = "Invalid device_id, session_id or path"});
    }
    auto& runtime = context.worker_state<ServerRuntime>();
    const auto& user = context.state().get<UserIdentity>();
    if (!(co_await runtime.sessions.authorizeDesktopFileTransfer(ruvia::db(context), user, deviceId, sessionId, true))) {
        co_await discardRejectedBody(context);
        co_return context.error_response({.status_ = ruvia::http_status::forbidden, .code_ = "forbidden", .message_ = "需要有效的可控制远程桌面会话才能上传文件"});
    }

    auto opened = co_await openFileTransferSession(context.worker(), runtime, deviceId, wire::FileTransferStart::UPLOAD, path, overwrite, context.stop_token(), std::chrono::seconds(15));
    if (opened.status != FileSessionOpenStatus::kOk) {
        co_await discardRejectedBody(context);
        co_return fileOpenErrorResponse(context, opened);
    }
    auto lease = std::move(opened.lease);
    const auto bridge = lease.bridge;
    const std::string filename = opened.meta.filename();

    auto& body = context.body_stream();
    std::uint64_t totalSent = 0;
    while (true) {
        auto piece = co_await body.read({.stop_token_ = context.stop_token()});
        if (!piece.has_value()) {
            break;
        }
        const auto bytes = *piece;
        if (bytes.size() > std::numeric_limits<std::uint64_t>::max() - totalSent) {
            co_await discardRejectedBody(context);
            co_return context.error_response({.status_ = ruvia::http_status::content_too_large, .code_ = "limit_exceeded", .message_ = "上传文件大小超过上限"});
        }
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            const std::size_t take = std::min(protocol::kFileTransferChunkBytes, bytes.size() - offset);
            wire::FileTransferFrame chunk;
            chunk.mutable_chunk()->set_data(reinterpret_cast<const char*>(bytes.data() + offset), take);
            const auto sent = co_await bridge->toAgent->send(chunk.SerializeAsString(), {.timeout_ = std::chrono::seconds(60), .stop_token_ = context.stop_token()});
            if (!sent) {
                co_await discardRejectedBody(context);
                // Agent may have sent an error finish frame before closing.
                auto errRaw = co_await bridge->toHttp.receive({.timeout_ = std::chrono::seconds(2), .stop_token_ = context.stop_token()});
                if (errRaw.has_value()) {
                    if (const auto errFrame = protocol::decodeFileTransferFrame(errRaw.value()); errFrame && errFrame->has_finish()) {
                        const auto err = errFrame->finish().error();
                        co_return context.error_response({.status_ = fileErrorStatus(err), .code_ = protocol::fileErrorCodeName(err), .message_ = fileErrorMessage(err)});
                    }
                }
                co_return context.error_response({.status_ = ruvia::http_status::bad_gateway, .code_ = "transfer_aborted", .message_ = "文件上传中断"});
            }
            offset += take;
            totalSent += take;
        }
    }

    wire::FileTransferFrame done;
    done.mutable_finish()->set_success(true);
    done.mutable_finish()->set_bytes_transferred(totalSent);
    if (!(co_await bridge->toAgent->send(done.SerializeAsString(), {.timeout_ = std::chrono::seconds(30), .stop_token_ = context.stop_token()}))) {
        co_return context.error_response({.status_ = ruvia::http_status::bad_gateway, .code_ = "transfer_aborted", .message_ = "文件上传确认失败"});
    }

    auto finalRaw = co_await bridge->toHttp.receive({.timeout_ = std::chrono::seconds(30), .stop_token_ = context.stop_token()});
    if (!finalRaw.has_value()) {
        co_return context.error_response({.status_ = ruvia::http_status::bad_gateway, .code_ = "transfer_aborted", .message_ = "等待设备落盘确认失败"});
    }
    const auto finalFrame = protocol::decodeFileTransferFrame(finalRaw.value());
    if (!finalFrame || !finalFrame->has_finish()) {
        co_return context.error_response({.status_ = ruvia::http_status::bad_gateway, .code_ = "protocol_error", .message_ = "文件传输协议错误"});
    }
    if (!finalFrame->finish().success()) {
        const auto err = finalFrame->finish().error();
        co_await runtime.sessions.auditFileTransfer(ruvia::db(context), user.id, deviceId, sessionId, "file.upload", false, std::string(protocol::fileErrorCodeName(err)));
        co_return context.error_response({.status_ = fileErrorStatus(err), .code_ = protocol::fileErrorCodeName(err), .message_ = fileErrorMessage(err)});
    }

    if (finalFrame->finish().bytes_transferred() != totalSent) {
        co_await runtime.sessions.auditFileTransfer(ruvia::db(context), user.id, deviceId, sessionId, "file.upload", false, "size_mismatch");
        co_return context.error_response({.status_ = ruvia::http_status::bad_gateway, .code_ = "protocol_error", .message_ = "设备确认的文件大小与上传大小不符"});
    }
    co_await runtime.sessions.auditFileTransfer(ruvia::db(context), user.id, deviceId, sessionId, "file.upload", true, overwrite ? "overwrite" : "create");
    log::info("file_upload_completed device_id={} user_id={} bytes={}", deviceId, user.id, finalFrame->finish().bytes_transferred());
    FileUploadResponse response;
    response.set<"filename">(filename);
    response.set<"bytes_transferred">(finalFrame->finish().bytes_transferred());
    co_return jsonResponse(context, response);
}
} // namespace ultraterimal::server

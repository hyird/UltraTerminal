#include "features/file/file.runtime.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

#include <ruvia/asio_bridge.h>
#include <ruvia/blocking_pool.h>

#include "features/connection/connection.transport.h"
#include "features/connection/deadline.runtime.h"
#include "platform/platform.transport.h"

namespace ultraterimal::agent {
namespace {
struct FileExchange {
    ruvia::worker_ref worker;
    ruvia::stop_token stop;
    std::shared_ptr<DeviceTransport> transport;
    ScopedDeadline deadline;
    std::uint64_t bytes = 0;

    void progress() {
        deadline.arm(std::chrono::seconds(60), [socket = transport] { socket->cancel(); });
    }

    template <typename Work>
    auto offload(Work work) {
        return ruvia::as_awaitable(ruvia::run_blocking_joined(worker, std::move(work), {.stop_token_ = stop}));
    }

    asio::awaitable<wire::FileErrorCode> download(std::string path) {
        auto opened = (co_await offload([path = std::move(path)] { return FileDownloadStream::open(path); })).take_value();
        if (!opened) {
            co_return opened.error();
        }
        std::shared_ptr<FileDownloadStream> stream(std::move(*opened));
        wire::FileTransferFrame meta;
        meta.mutable_meta()->set_filename(stream->filename());
        meta.mutable_meta()->set_size(stream->declaredSize());
        meta.mutable_meta()->set_archive_zip(stream->isArchiveZip());
        co_await transport->send(meta.SerializeAsString());
        while (true) {
            progress();
            auto chunk = (co_await offload([stream] { return stream->readChunk(protocol::kFileTransferChunkBytes); })).take_value();
            if (!chunk) {
                co_return chunk.error();
            }
            if (chunk->empty()) {
                co_return wire::FILE_ERROR_NONE;
            }
            wire::FileTransferFrame frame;
            frame.mutable_chunk()->set_data(std::move(*chunk));
            co_await transport->send(frame.SerializeAsString());
            bytes = stream->bytesProduced();
        }
    }

    asio::awaitable<wire::FileErrorCode> upload(std::string path, bool overwrite) {
        auto opened = (co_await offload([path = std::move(path), overwrite] { return FileUploadSink::open(path, overwrite); })).take_value();
        if (!opened) {
            co_return opened.error();
        }
        std::shared_ptr<FileUploadSink> sink(std::move(*opened));
        wire::FileTransferFrame ready;
        ready.mutable_meta()->set_filename(sink->filename());
        co_await transport->send(ready.SerializeAsString());
        while (true) {
            progress();
            auto parsed = protocol::decodeFileTransferFrame(co_await transport->receive());
            if (!parsed) {
                co_return wire::FILE_ERROR_IO_FAILED;
            }
            if (parsed->has_chunk()) {
                const auto error = (co_await offload([sink, data = std::move(*parsed->mutable_chunk()->mutable_data())] { return sink->writeChunk(data); })).take_value();
                bytes = sink->bytesWritten();
                if (error != wire::FILE_ERROR_NONE) {
                    co_return error;
                }
                continue;
            }
            if (!parsed->has_finish() || !parsed->finish().success()) {
                co_return wire::FILE_ERROR_CANCELLED;
            }
            if (parsed->finish().bytes_transferred() != bytes) {
                co_return wire::FILE_ERROR_IO_FAILED;
            }
            co_return (co_await offload([sink] { return sink->commit(); })).take_value();
        }
    }

    asio::awaitable<void> exchange(wire::FileTransferStart request) {
        wire::FileErrorCode error;
        try {
            if (request.direction() == wire::FileTransferStart::DOWNLOAD) {
                error = co_await download(std::move(*request.mutable_path()));
            } else {
                error = co_await upload(std::move(*request.mutable_path()), request.overwrite());
            }
        } catch (const ruvia::blocking_operation_rejected& refusal) {
            if (refusal.status() != ruvia::blocking_status::queue_full) {
                throw;
            }
            error = wire::FILE_ERROR_BUSY;
        }
        wire::FileTransferFrame reply;
        auto* finish = reply.mutable_finish();
        finish->set_success(error == wire::FILE_ERROR_NONE);
        finish->set_error(error);
        finish->set_bytes_transferred(bytes);
        co_await transport->send(reply.SerializeAsString());
        deadline.disarm();
        co_await transport->close();
    }
};
} // namespace

asio::awaitable<std::optional<wire::FileTransferRejected::Reason>> runFileTransfer(ruvia::event_loop_ref loop, ConnectionConfig config, wire::FileTransferStart request, ruvia::stop_token cancelToken) {
    auto load = ruvia::run_blocking_joined(loop.worker(), [file = config.credentialFile] { return loadCredential(file); }, {.stop_token_ = cancelToken});
    auto credential = co_await ruvia::as_awaitable(std::move(load));
    if (cancelToken.stop_requested()) {
        co_return std::nullopt;
    }
    if (credential.status() == ruvia::blocking_status::queue_full) {
        co_return wire::FileTransferRejected::BUSY;
    }
    auto secret = std::move(credential).take_value();
    FileExchange transfer{loop.worker(), cancelToken, std::make_shared<DeviceTransport>(loop, config, protocol::kMaximumFileTransferFrameBytes, wire::NativeConnect::FILE_TRANSFER), {}};
    auto cancelRegistration = cancelToken.register_callback([transport = transfer.transport, loop]() noexcept {
        if (loop.worker().is_current()) {
            transport->cancel();
        } else {
            (void)loop.defer_cleanup([transport] { transport->cancel(); });
        }
    });
    co_await transfer.transport->connect(std::move(secret));
    transfer.progress();
    wire::FileTransferFrame hello;
    hello.mutable_hello()->set_transfer_id(std::move(*request.mutable_transfer_id()));
    co_await transfer.transport->send(hello.SerializeAsString());

    // Before hello, exceptions reach the control owner as SETUP_FAILED. Once
    // hello is sent, only the dedicated stream can finish or abort the transfer.
    try {
        co_await transfer.exchange(std::move(request));
    } catch (...) {
        transfer.transport->cancel();
    }
    co_return std::nullopt;
}
} // namespace ultraterimal::agent

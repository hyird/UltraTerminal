#include <iostream>
#include <stdexcept>
#include <string>

#include "ultraterimal/protocol/automation.protocol.h"
#include "ultraterimal/protocol/desktop_failure.protocol.h"
#include "ultraterimal/protocol/desktop_session.protocol.h"
#include "ultraterimal/protocol/file.protocol.h"
#include "ultraterimal/protocol/platform.protocol.h"

namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}
} // namespace

int main() {
    using namespace ultraterimal;
    try {
        // File path & transfer frame contract
        require(protocol::validFilePathText("", true), "Empty path rejected when allowed");
        require(!protocol::validFilePathText("", false), "Empty path accepted when forbidden");
        require(!protocol::validFilePathText(std::string("a\0b", 3), false), "NUL path accepted");
        require(!protocol::validFilePathText(std::string(protocol::kMaximumFilePathBytes + 1, 'a'), false), "Oversized path accepted");
        require(protocol::fileErrorCodeName(wire::FILE_ERROR_LIMIT_EXCEEDED) == "limit_exceeded", "Unexpected error code name");
        for (const auto* cursor : {"", "d:C:\\", "f:back\\slash:tail", "d:目录", "f: "}) {
            require(protocol::validFileListCursor(cursor), "Valid directory cursor rejected");
        }
        for (const auto* cursor : {"d", "d:", "F:name", "x:name", "file:name", "f:/abs", "d:a/b", "f:.", "d:..", "f:\xFF", "d:\xC0\xAF", "f:\xED\xA0\x80"}) {
            require(!protocol::validFileListCursor(cursor), "Malformed directory cursor accepted");
        }
        require(!protocol::validFileListCursor(std::string("f:a\0b", 5)), "NUL in cursor accepted");
        require(!protocol::validFileListCursor("f:" + std::string(protocol::kMaximumFileListNameBytes + 1, 'x')), "Oversized cursor name accepted");

        wire::Envelope rejection;
        rejection.set_protocol_version(protocol::kVersion);
        rejection.set_sequence(1);
        const std::string transferId(64, 'a');
        rejection.mutable_file_transfer_rejected()->set_transfer_id(transferId);
        const auto encoded = protocol::encodeMessage(rejection);
        require(encoded.has_value(), "Valid transfer rejection refused");
        const auto decoded = protocol::decodeMessageForRelay(*encoded);
        require(decoded && decoded->message.file_transfer_rejected().transfer_id() == transferId && !decoded->omittedPayloadBytes, "Transfer rejection lost on relay");
        rejection.set_session_id("desktop");
        require(!protocol::encodeMessage(rejection), "Session-scoped transfer rejection accepted");
        rejection.clear_session_id();
        rejection.set_base_frame_id(1);
        require(!protocol::encodeMessage(rejection), "Transfer rejection accepted frame metadata");
        rejection.clear_base_frame_id();
        rejection.mutable_file_transfer_rejected()->set_reason(wire::FileTransferRejected::SETUP_FAILED);
        const auto failed = protocol::decodeMessage(rejection.SerializeAsString());
        require(failed && failed->file_transfer_rejected().reason() == wire::FileTransferRejected::SETUP_FAILED, "Setup failure became a busy refusal");
        rejection.mutable_file_transfer_rejected()->set_reason(static_cast<wire::FileTransferRejected::Reason>(99));
        require(!protocol::decodeMessage(rejection.SerializeAsString()), "Unknown transfer rejection accepted");
        rejection.mutable_file_transfer_rejected()->set_reason(wire::FileTransferRejected::BUSY);
        for (const auto& id : {std::string{}, std::string(63, 'a'), std::string(65, 'b'), std::string(64, 'C'), std::string(64, 'g')}) {
            rejection.mutable_file_transfer_rejected()->set_transfer_id(id);
            require(!protocol::decodeMessage(rejection.SerializeAsString()), "Malformed transfer rejection ID accepted");
        }

        wire::FileTransferFrame frame;
        require(!protocol::decodeFileTransferFrame(frame.SerializeAsString()), "Empty FileTransferFrame accepted");
        frame.mutable_hello()->set_transfer_id(std::string(64, 'a'));
        require(protocol::decodeFileTransferFrame(frame.SerializeAsString()).has_value(), "Valid FileTransferHello rejected");
        frame.mutable_hello()->set_transfer_id("bad");
        require(!protocol::decodeFileTransferFrame(frame.SerializeAsString()), "Invalid FileTransferHello id accepted");

        frame.Clear();
        frame.mutable_meta()->set_filename("report.txt");
        frame.mutable_meta()->set_size(123);
        require(protocol::decodeFileTransferFrame(frame.SerializeAsString()).has_value(), "Valid FileTransferMeta rejected");
        frame.mutable_meta()->set_filename(std::string("bad\0name", 8));
        require(!protocol::decodeFileTransferFrame(frame.SerializeAsString()), "NUL FileTransferMeta filename accepted");

        frame.Clear();
        frame.mutable_chunk()->set_data("");
        require(!protocol::decodeFileTransferFrame(frame.SerializeAsString()), "Empty FileTransferChunk accepted");
        frame.mutable_chunk()->set_data("abc");
        require(protocol::decodeFileTransferFrame(frame.SerializeAsString()).has_value(), "Valid FileTransferChunk rejected");
        frame.mutable_chunk()->set_data(std::string(protocol::kFileTransferChunkBytes + 1, 'x'));
        require(!protocol::decodeFileTransferFrame(frame.SerializeAsString()), "Oversized FileTransferChunk accepted");

        frame.Clear();
        frame.mutable_finish()->set_success(true);
        frame.mutable_finish()->set_error(wire::FILE_ERROR_IO_FAILED);
        require(!protocol::decodeFileTransferFrame(frame.SerializeAsString()), "Success FileTransferFinish with error accepted");
        frame.mutable_finish()->set_error(wire::FILE_ERROR_NONE);
        frame.mutable_finish()->set_bytes_transferred(123);
        require(protocol::decodeFileTransferFrame(frame.SerializeAsString()).has_value(), "Valid FileTransferFinish rejected");

        // Automation & desktop tool messages
        wire::DesktopToolMessage tool;
        tool.mutable_action_request()->set_request_id(1);
        tool.mutable_action_request()->set_action(wire::DesktopActionRequest::ACTION_HOTKEY);
        tool.mutable_action_request()->add_keys(0xA2);
        tool.mutable_action_request()->add_keys(0x43);
        require(protocol::decodeDesktopToolMessage(tool.SerializeAsString()).has_value(), "Valid hotkey tool message rejected");
        tool.mutable_action_request()->clear_keys();
        require(!protocol::decodeDesktopToolMessage(tool.SerializeAsString()), "Empty hotkey accepted");

        tool.Clear();
        tool.mutable_action_request()->set_request_id(2);
        tool.mutable_action_request()->set_action(wire::DesktopActionRequest::ACTION_SCROLL);
        tool.mutable_action_request()->set_wheel_delta(0);
        require(!protocol::decodeDesktopToolMessage(tool.SerializeAsString()), "Zero scroll delta accepted");
        tool.mutable_action_request()->set_wheel_delta(-120);
        require(protocol::decodeDesktopToolMessage(tool.SerializeAsString()).has_value(), "Valid scroll rejected");

        tool.Clear();
        tool.mutable_action_request()->set_request_id(3);
        tool.mutable_action_request()->set_action(wire::DesktopActionRequest::ACTION_TYPE_TEXT);
        require(!protocol::decodeDesktopToolMessage(tool.SerializeAsString()), "Empty type text accepted");
        tool.mutable_action_request()->set_text("hello");
        require(protocol::decodeDesktopToolMessage(tool.SerializeAsString()).has_value(), "Valid type text rejected");

        tool.Clear();
        tool.mutable_action_result()->set_request_id(1);
        tool.mutable_action_result()->set_success(true);
        tool.mutable_action_result()->set_error(wire::DESKTOP_TOOL_ERROR_FAILED);
        require(!protocol::decodeDesktopToolMessage(tool.SerializeAsString()), "Action result success with error accepted");
        tool.mutable_action_result()->set_error(wire::DESKTOP_TOOL_ERROR_NONE);
        require(protocol::decodeDesktopToolMessage(tool.SerializeAsString()).has_value(), "Valid action result rejected");

        // Platform normalization & DesktopSessionCapabilities & DesktopFailure exit codes
        require(protocol::normalizePlatform("") == "windows-x64", "Empty platform default mismatch");
        require(protocol::normalizePlatform("linux-x64") == "linux-x64", "Linux platform normalization mismatch");
        require(protocol::validPlatform("windows-x64") && protocol::validPlatform("linux-x64"), "Valid platform rejected");
        require(!protocol::validPlatform("unknown"), "Unknown platform accepted");

        wire::DesktopSessionCapabilities caps;
        caps.set_minimum_version(2);
        caps.set_maximum_version(1);
        require(!protocol::validDesktopSessionCapabilities(caps), "Inverted session version bounds accepted");
        caps.set_minimum_version(1);
        caps.set_maximum_version(2);
        require(protocol::validDesktopSessionCapabilities(caps), "Valid session capability bounds rejected");

        const auto code = protocol::desktopFailureExitCode(wire::DesktopFault::CAPTURE_ENCODE, wire::DesktopFault::CAPTURE_DEVICE_LOST);
        const auto parsed = protocol::desktopFailureFromExitCode(code, 2, 1234);
        require(parsed && parsed->stage() == wire::DesktopFault::CAPTURE_ENCODE &&
                    parsed->code() == wire::DesktopFault::CAPTURE_DEVICE_LOST &&
                    parsed->windows_session_id() == 2 && parsed->process_id() == 1234,
                "DesktopFailure exit code round trip failed");
        require(!protocol::desktopFailureFromExitCode(0, 2, 1234).has_value(), "Exit code 0 parsed as DesktopFailure");
        require(!protocol::desktopFailureFromExitCode(code, 0, 1234).has_value(), "Session 0 parsed as DesktopFailure");

        std::cout << "PASS: protocol file, automation, platform, session capabilities and failure exit codes\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

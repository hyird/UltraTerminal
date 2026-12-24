#include <cstring>
#include <iostream>
#include <stdexcept>

#include "ultraterimal/protocol/automation.protocol.h"
#include "ultraterimal/protocol/desktop_session.protocol.h"
#include "ultraterimal/protocol/file.protocol.h"
#include "ultraterimal/protocol/message.protocol.h"
#include "ultraterimal/protocol/stream.protocol.h"

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}
int main() {
    using namespace ultraterimal;
    try {
        wire::Envelope logs;
        logs.set_protocol_version(protocol::kVersion);
        logs.set_sequence(1);
        auto* batch = logs.mutable_agent_logs();
        batch->set_runtime_id("runtime-1");
        auto* entry = batch->add_entries();
        entry->set_sequence(1);
        entry->set_unix_milliseconds(1000);
        entry->set_event(wire::AgentLog::CONNECTED);
        require(protocol::encodeMessage(logs).has_value(), "Valid logs rejected");
        logs.set_session_id("session");
        require(!protocol::encodeMessage(logs), "Logs accepted on a session channel");
        logs.clear_session_id();
        batch->set_runtime_id("runtime\nforged_log");
        require(!protocol::encodeMessage(logs), "Log identity injection accepted");
        batch->set_runtime_id("runtime-1");
        entry->set_event(static_cast<wire::AgentLog::Event>(999));
        require(!protocol::encodeMessage(logs), "Unknown log event accepted");
        entry->set_event(wire::AgentLog::CONNECTED);
        const auto validEntry = *entry;
        entry->set_event(wire::AgentLog::DESKTOP_FAILED);
        entry->set_session_id("desktop-session");
        require(protocol::encodeMessage(logs).has_value(), "Legacy desktop failure without details rejected");
        auto* fault = entry->mutable_desktop_fault();
        fault->set_stage(wire::DesktopFault::CAPTURE_ENCODE);
        fault->set_code(wire::DesktopFault::DISPLAY_UNAVAILABLE);
        fault->set_windows_session_id(2);
        fault->set_process_id(123);
        const auto structured = protocol::encodeMessage(logs);
        require(structured.has_value(), "Structured desktop fault rejected");
        const auto restored = protocol::decodeMessage(*structured);
        require(restored && restored->agent_logs().entries(0).desktop_fault().code() == wire::DesktopFault::DISPLAY_UNAVAILABLE, "Fault did not survive wire round trip");
        fault->set_stage(static_cast<wire::DesktopFault::Stage>(999));
        require(!protocol::encodeMessage(logs), "Unknown fault stage accepted");
        fault->set_stage(wire::DesktopFault::CAPTURE_ENCODE);
        fault->set_code(static_cast<wire::DesktopFault::Code>(999));
        require(!protocol::encodeMessage(logs), "Unknown fault code accepted");
        fault->set_code(wire::DesktopFault::DISPLAY_UNAVAILABLE);
        fault->set_windows_session_id(0);
        require(!protocol::encodeMessage(logs), "Session zero accepted as desktop target");
        fault->set_windows_session_id(UINT32_MAX);
        require(!protocol::encodeMessage(logs), "Invalid Windows session accepted");
        fault->set_windows_session_id(2);
        entry->clear_session_id();
        require(!protocol::encodeMessage(logs), "Unbound desktop fault accepted");
        entry->set_session_id("desktop-session");
        entry->set_event(wire::AgentLog::CONNECTED);
        require(!protocol::encodeMessage(logs), "Desktop fault attached to unrelated event accepted");
        *entry = validEntry;
        *batch->add_entries() = validEntry;
        require(!protocol::encodeMessage(logs), "Unordered log entries accepted");
        for (int index = 1; index <= 16; ++index) {
            if (index > 1) {
                *batch->add_entries() = validEntry;
            }
            batch->mutable_entries(index)->set_sequence(index + 1);
        }
        require(!protocol::encodeMessage(logs), "Oversized log batch accepted");
        wire::Envelope hello;
        hello.set_protocol_version(1);
        hello.set_sequence(1);
        hello.mutable_hello()->set_device_id("test-device");
        hello.mutable_hello()->set_agent_version("0.1.0");
        const auto bytes = protocol::encodeMessage(hello);
        require(bytes.has_value(), "Valid hello rejected");
        auto decoded = protocol::decodeMessage(*bytes);
        require(decoded && decoded->hello().device_id() == "test-device", "Round trip failed");
        auto future = *bytes;
        future.append("\xa0\x06\x01", 3);
        require(protocol::decodeMessage(future).has_value(), "Unknown optional field broke compatibility");
        hello.mutable_hello()->mutable_capabilities()->set_desktop_input_contract(3);
        require(!protocol::encodeMessage(hello), "Unsupported input contract advertised");
        hello.mutable_hello()->mutable_capabilities()->set_desktop_input_contract(1);
        require(protocol::encodeMessage(hello).has_value(), "Legacy capability broke envelope compatibility");
        hello.mutable_hello()->mutable_capabilities()->set_desktop_input_contract(2);
        require(protocol::encodeMessage(hello).has_value(), "Negotiated input capability rejected");
        hello.set_protocol_version(2);
        require(!protocol::encodeMessage(hello), "Unsupported version accepted");
        require(!protocol::decodeMessage(std::string("\x52\xff\xff\xff\xff\x7f", 6)), "Invalid length accepted");
        require(!protocol::decodeMessage(std::string(protocol::kMaximumMessageBytes + 1, 'x')), "Oversized message accepted");
        wire::Envelope video;
        video.set_protocol_version(protocol::kVersion);
        video.set_sequence(1);
        video.set_session_id("session");
        video.set_channel_id("video");
        video.set_generation(1);
        video.set_frame_id(1);
        video.mutable_video_frame()->set_data("frame");
        auto videoBytes = protocol::encodeMessage(video);
        require(videoBytes.has_value(), "Legacy frame without encoding telemetry rejected");
        auto videoDecoded = protocol::decodeMessage(*videoBytes);
        require(videoDecoded && videoDecoded->video_frame().encode_microseconds() == 0 &&
                    !videoDecoded->video_frame().has_target_frames_per_second() && !videoDecoded->video_frame().has_target_bitrate(),
                "Legacy frame falsely reports unavailable encoder telemetry");
        video.mutable_video_frame()->set_target_frames_per_second(60);
        video.mutable_video_frame()->set_target_bitrate(8000000);
        video.mutable_video_frame()->set_encode_microseconds(12345);
        video.mutable_video_frame()->set_hardware_encoding(true);
        videoBytes = protocol::encodeMessage(video);
        require(videoBytes.has_value(), "Measured video frame rejected");
        videoDecoded = protocol::decodeMessage(*videoBytes);
        require(videoDecoded && videoDecoded->video_frame().encode_microseconds() == 12345 && videoDecoded->video_frame().hardware_encoding() &&
                    videoDecoded->video_frame().target_frames_per_second() == 60 && videoDecoded->video_frame().target_bitrate() == 8000000,
                "Video encoder snapshot telemetry lost in round trip");
        video.mutable_video_frame()->set_target_frames_per_second(5);
        require(protocol::encodeMessage(video).has_value(), "Adaptive minimum video target FPS rejected");
        video.mutable_video_frame()->set_target_frames_per_second(4);
        require(!protocol::encodeMessage(video), "Out-of-range video target FPS accepted");
        video.mutable_video_frame()->set_target_frames_per_second(60);
        video.mutable_video_frame()->set_target_bitrate(100000001);
        require(!protocol::encodeMessage(video), "Out-of-range video target bitrate accepted");
        wire::Envelope feedback;
        wire::Envelope flowReport;
        flowReport.set_protocol_version(protocol::kVersion);
        flowReport.set_sequence(2);
        flowReport.set_session_id("session");
        flowReport.set_channel_id("input");
        auto* flowSample = flowReport.mutable_desktop_pipeline_report()->add_samples();
        flowSample->set_generation(1);
        flowSample->set_frame_id(1);
        flowSample->set_source(wire::DesktopPipelineSample::DESKTOP_WORKER);
        auto* flow = flowSample->mutable_flow_sample();
        flow->set_frame_window(2);
        flow->set_byte_window(16384);
        flow->set_path_delay_microseconds(1000);
        flow->set_blocking_flags(4);
        flow->set_credit_wait_microseconds(200000);
        flow->set_input_events(17);
        const auto flowBytes = protocol::encodeMessage(flowReport);
        require(flowBytes.has_value(), "Bounded worker flow sampling rejected");
        const auto flowDecoded = protocol::decodeMessage(*flowBytes);
        require(flowDecoded && flowDecoded->desktop_pipeline_report().samples(0).flow_sample().input_events() == 17, "Flow sampling fields lost in round trip");
        flowSample->set_source(wire::DesktopPipelineSample::AGENT_RELAY);
        require(!protocol::encodeMessage(flowReport), "Relay accepted worker-owned flow sample");
        flowSample->set_source(wire::DesktopPipelineSample::DESKTOP_WORKER);
        flow->set_blocking_flags(16);
        require(!protocol::encodeMessage(flowReport), "Unknown flow blocking flags accepted");
        flow->set_blocking_flags(0);
        flow->set_owner_loop_late_microseconds(60000001);
        require(!protocol::encodeMessage(flowReport), "Unbounded owner loop duration accepted");
        feedback.set_protocol_version(protocol::kVersion);
        feedback.set_sequence(2);
        feedback.set_session_id("session");
        feedback.set_channel_id("input");
        auto* report = feedback.mutable_quality_feedback()->mutable_visible_frame_timing();
        report->set_sample_count(48);
        report->set_p95_microseconds(258000);
        report->set_p99_microseconds(300000);
        report->set_long_gap_count(5);
        report->set_observed_fps_milli(20000);
        const auto reportBytes = protocol::encodeMessage(feedback);
        require(reportBytes && protocol::decodeMessage(*reportBytes)->quality_feedback().visible_frame_timing().long_gap_count() == 5, "Render report lost on wire");
        report->set_sample_count(121);
        require(!protocol::encodeMessage(feedback), "Unbounded render window accepted");
        report->set_sample_count(48);
        report->set_long_gap_count(49);
        require(!protocol::encodeMessage(feedback), "Impossible render gap count accepted");
        report->set_long_gap_count(5);
        report->set_p99_microseconds(200000);
        require(!protocol::encodeMessage(feedback), "Reversed render quantiles accepted");
        report->set_p99_microseconds(60000001);
        require(!protocol::encodeMessage(feedback), "Unbounded render duration accepted");
        report->set_sample_count(19);
        report->set_p99_microseconds(300000);
        require(!protocol::encodeMessage(feedback), "Undersampled render quantiles accepted");
        report->clear_p95_microseconds();
        report->clear_p99_microseconds();
        require(!protocol::encodeMessage(feedback), "Missing render quantiles accepted");
        feedback.mutable_quality_feedback()->clear_visible_frame_timing();
        require(protocol::encodeMessage(feedback).has_value(), "Legacy feedback rejected");
        wire::Envelope resize;
        resize.set_protocol_version(1);
        resize.set_sequence(1);
        resize.set_session_id("session");
        resize.set_channel_id("ssh");
        resize.mutable_terminal_resize()->set_columns(80);
        resize.mutable_terminal_resize()->set_rows(25);
        require(protocol::validateMessage(resize).has_value(), "Valid resize rejected");
        resize.clear_channel_id();
        require(!protocol::validateMessage(resize), "Terminal resize without channel rejected failed");
        resize.set_channel_id("ssh");
        resize.mutable_terminal_resize()->set_columns(0);
        require(!protocol::validateMessage(resize), "Zero terminal size accepted");
        require(!protocol::purposeMatches(wire::SSH, wire::DESKTOP_INPUT), "Cross-protocol channel accepted");
        require(protocol::purposeMatches(wire::SSH, wire::SSH_STREAM), "SSH channel rejected");
        wire::Envelope open;
        open.set_protocol_version(1);
        open.set_sequence(1);
        open.set_session_id("session");
        auto* session = open.mutable_session_open();
        session->set_kind(wire::DESKTOP);
        require(!protocol::validateMessage(open), "Session without channel grants accepted");
        for (auto purpose : {wire::DESKTOP_INPUT, wire::DESKTOP_VIDEO}) {
            auto* grant = session->add_channels();
            grant->set_channel_id(purpose == wire::DESKTOP_INPUT ? "input" : "video");
            grant->set_purpose(purpose);
            grant->set_ticket("test-ticket");
        }
        require(protocol::validateMessage(open).has_value(), "Valid session grants rejected");
        session->set_write_control(true);
        require(!protocol::validateMessage(open), "Writable desktop without input contract accepted");
        session->set_desktop_input_contract(1);
        require(!protocol::validateMessage(open), "Legacy writable input contract accepted");
        session->set_desktop_input_contract(2);
        require(protocol::validateMessage(open).has_value(), "Negotiated desktop input contract rejected");
        session->set_write_control(false);
        require(!protocol::validateMessage(open), "Read-only desktop carrying a writable input contract accepted");
        session->set_desktop_input_contract(0);
        session->mutable_channels(1)->set_purpose(wire::DESKTOP_INPUT);
        require(!protocol::validateMessage(open), "Duplicate channel purpose accepted");
        session->mutable_channels(1)->set_purpose(wire::DESKTOP_VIDEO);
        session->mutable_channels(1)->set_channel_id("input");
        require(!protocol::validateMessage(open), "Duplicate channel identity accepted");
        session->mutable_channels(1)->set_channel_id("video");
        session->mutable_channels(1)->set_purpose(wire::SSH_STREAM);
        require(!protocol::validateMessage(open), "Cross-protocol session grant accepted");
        wire::Envelope ready;
        ready.set_protocol_version(1);
        ready.set_sequence(1);
        ready.set_session_id("session");
        ready.set_channel_id("input");
        ready.mutable_channel_ready()->set_purpose(wire::DESKTOP_INPUT);
        require(protocol::validateMessage(ready).has_value(), "Valid channel readiness rejected");
        ready.set_sequence(2);
        require(!protocol::validateMessage(ready), "Channel readiness with a data sequence accepted");
        ready.set_sequence(1);
        ready.mutable_channel_ready()->set_purpose(wire::SSH_STREAM);
        require(protocol::validateMessage(ready).has_value(), "SSH stream readiness rejected");
        ready.mutable_channel_ready()->set_continuous_frames(true);
        ready.mutable_channel_ready()->set_desktop_optimization_contract(2);
        require(!protocol::validateMessage(ready), "SSH stream readiness accepted desktop optimization");
        ready.mutable_channel_ready()->set_continuous_frames(false);
        ready.mutable_channel_ready()->set_desktop_optimization_contract(0);
        ready.mutable_channel_ready()->set_purpose(wire::CHANNEL_UNSPECIFIED);
        require(!protocol::validateMessage(ready), "Unspecified channel readiness accepted");
        wire::InputEvent input;
        require(!protocol::validateInputEvent(input), "Unspecified input accepted");
        input.set_kind(wire::InputEvent::POINTER_MOVE);
        input.set_x(16383);
        require(protocol::validateInputEvent(input).has_value(), "Valid pointer rejected");
        input.set_x(16384);
        require(!protocol::validateInputEvent(input), "Pointer bound accepted");
        input.set_x(-1);
        require(!protocol::validateInputEvent(input), "Negative pointer accepted");
        input.Clear();
        input.set_kind(wire::InputEvent::KEY);
        for (auto code : {0x41U, 0xa0U, 0xa1U, 0xa2U, 0xa3U, 0x87U, 0x10dU}) {
            input.set_code(code);
            require(protocol::validateInputEvent(input).has_value(), "Valid key rejected");
        }
        for (auto code : {0U, 1U, 0x10U, 0x11U, 0x12U, 0xe5U, 0xe7U, 0x100U, 0xffffffffU}) {
            input.set_code(code);
            require(!protocol::validateInputEvent(input), "Invalid key accepted");
        }
        input.Clear();
        input.set_kind(wire::InputEvent::WHEEL);
        require(!protocol::validateInputEvent(input), "Empty wheel event accepted");
        input.set_code(1);
        input.set_wheel_delta(-120);
        require(protocol::validateInputEvent(input).has_value(), "Horizontal wheel rejected");
        input.set_wheel_delta(12001);
        require(!protocol::validateInputEvent(input), "Excessive wheel delta accepted");
        input.Clear();
        input.set_kind(wire::InputEvent::BUTTON);
        input.set_code(4);
        require(protocol::validateInputEvent(input).has_value(), "Forward button rejected");
        input.set_code(5);
        require(!protocol::validateInputEvent(input), "Unknown button accepted");
        input.Clear();
        input.set_kind(wire::InputEvent::RELEASE_ALL);
        require(protocol::validateInputEvent(input).has_value(), "Release all rejected");
        input.set_pressed(true);
        require(!protocol::validateInputEvent(input), "Noncanonical release accepted");
        wire::Envelope login;
        login.set_protocol_version(protocol::kVersion);
        login.set_sequence(1);
        auto* account = login.mutable_windows_login_request();
        account->set_request_id(1);
        account->set_action(wire::WindowsLoginRequest::READ);
        require(protocol::encodeMessage(login).has_value(), "Windows settings read rejected");
        account->set_password("must-not-be-sent-on-read");
        require(!protocol::encodeMessage(login), "Read accepted a password payload");
        account->set_action(wire::WindowsLoginRequest::SAVE);
        account->set_username("account");
        require(protocol::encodeMessage(login).has_value(), "Windows settings save rejected");
        account->clear_password();
        require(protocol::encodeMessage(login).has_value(), "Partial credential update rejected");
        account->clear_username();
        require(protocol::encodeMessage(login).has_value(), "Empty credential update rejected");
        login.set_session_id("desktop");
        login.set_channel_id("input");
        require(!protocol::encodeMessage(login), "Windows credentials allowed on desktop channel");
        login.clear_session_id();
        login.clear_channel_id();
        account->set_password(std::string(1025, 'p'));
        require(!protocol::encodeMessage(login), "Unbounded password accepted");
        account->set_password(std::string("p\0w", 3));
        require(!protocol::encodeMessage(login), "Embedded NUL password accepted");
        const std::string operationId(64, 'a');
        const std::string deviceId = "d-" + std::string(64, 'b');
        wire::Envelope restart;
        restart.set_protocol_version(protocol::kVersion);
        restart.set_sequence(1);
        auto* restartRequest = restart.mutable_windows_restart_request();
        restartRequest->set_operation_id(operationId);
        restartRequest->set_device_id(deviceId);
        restartRequest->set_expires_at_unix_seconds(2000000000);
        auto restartBytes = protocol::encodeMessage(restart);
        require(restartBytes.has_value(), "Valid restart request rejected");
        auto restartDecoded = protocol::decodeMessage(*restartBytes);
        require(restartDecoded && restartDecoded->windows_restart_request().operation_id() == operationId &&
                    restartDecoded->windows_restart_request().device_id() == deviceId &&
                    restartDecoded->windows_restart_request().expires_at_unix_seconds() == 2000000000,
                "Restart request round trip failed");
        restart.set_session_id("session");
        require(!protocol::encodeMessage(restart), "Restart request allowed on a session");
        restart.clear_session_id();
        restart.set_channel_id("control");
        require(!protocol::encodeMessage(restart), "Restart request allowed on a channel");
        restart.clear_channel_id();
        restartRequest->clear_operation_id();
        require(!protocol::encodeMessage(restart), "Empty restart operation id accepted");
        restartRequest->set_operation_id(operationId);
        restart.mutable_windows_restart_result()->set_operation_id(operationId);
        restart.mutable_windows_restart_result()->set_status(wire::WindowsRestartResult::ACCEPTED);
        restartBytes = protocol::encodeMessage(restart);
        require(restartBytes.has_value(), "Valid restart result rejected");
        restartDecoded = protocol::decodeMessage(*restartBytes);
        require(restartDecoded && restartDecoded->windows_restart_result().status() == wire::WindowsRestartResult::ACCEPTED,
                "Restart result round trip failed");
        auto* restartResult = restart.mutable_windows_restart_result();
        restart.set_session_id("session");
        require(!protocol::encodeMessage(restart), "Restart result allowed on a session");
        restart.clear_session_id();
        restart.set_channel_id("control");
        require(!protocol::encodeMessage(restart), "Restart result allowed on a channel");
        restart.clear_channel_id();
        restartResult->set_status(wire::WindowsRestartResult::UNSPECIFIED);
        require(!protocol::encodeMessage(restart), "Unspecified restart status accepted");
        restartResult->set_status(static_cast<wire::WindowsRestartResult::Status>(99));
        require(!protocol::encodeMessage(restart), "Unknown restart status accepted");
        restartResult->set_operation_id(std::string(64, 'A'));
        restartResult->set_status(wire::WindowsRestartResult::FAILED);
        require(!protocol::encodeMessage(restart), "Non-lowercase operation id accepted");
        restart.Clear();
        restart.set_protocol_version(protocol::kVersion);
        restart.set_sequence(1);
        restartRequest = restart.mutable_windows_restart_request();
        restartRequest->set_operation_id(operationId);
        restartRequest->set_device_id(deviceId);
        restartRequest->set_expires_at_unix_seconds(2000000000);
        restartRequest->set_device_id("d-" + std::string(63, 'b') + "B");
        require(!protocol::encodeMessage(restart), "Malformed restart device id accepted");
        restartRequest->set_device_id(deviceId);
        restartRequest->set_expires_at_unix_seconds(0);
        require(!protocol::encodeMessage(restart), "Zero restart deadline accepted");
        restartRequest->set_expires_at_unix_seconds(2000000000);
        restart.set_generation(1);
        require(!protocol::encodeMessage(restart), "Restart request accepted frame metadata");
        wire::Envelope capabilities;
        capabilities.set_protocol_version(protocol::kVersion);
        capabilities.set_sequence(1);
        auto* helloCapabilities = capabilities.mutable_hello();
        helloCapabilities->set_device_id("test-device");
        helloCapabilities->set_agent_version("0.1.0");
        helloCapabilities->mutable_capabilities()->set_system_restart(true);
        helloCapabilities->mutable_capabilities()->set_boot_time_unix_seconds(123456789);
        auto capabilityBytes = protocol::encodeMessage(capabilities);
        require(capabilityBytes.has_value(), "Restart capabilities rejected");
        auto capabilityDecoded = protocol::decodeMessage(*capabilityBytes);
        require(capabilityDecoded && capabilityDecoded->hello().capabilities().system_restart() &&
                    capabilityDecoded->hello().capabilities().boot_time_unix_seconds() == 123456789,
                "Restart capabilities round trip failed");
        wire::Envelope fileList;
        fileList.set_protocol_version(protocol::kVersion);
        fileList.set_sequence(2);
        fileList.mutable_file_list_request()->set_request_id(1);
        fileList.mutable_file_list_request()->set_path("C:\\");
        fileList.mutable_file_list_request()->set_after("d:Pictures");
        auto fileListBytes = protocol::encodeMessage(fileList);
        require(fileListBytes.has_value(), "Device-level FileListRequest rejected");
        auto fileListDecoded = protocol::decodeMessage(*fileListBytes);
        require(fileListDecoded && fileListDecoded->has_file_list_request() && fileListDecoded->file_list_request().path() == "C:\\" &&
                    fileListDecoded->file_list_request().after() == "d:Pictures",
                "FileListRequest round trip failed");
        fileList.mutable_file_list_request()->set_after("f:../hidden");
        require(!protocol::decodeMessage(fileList.SerializeAsString()), "Path-like cursor accepted");
        fileList.mutable_file_list_request()->clear_after();
        require(protocol::validateMessage(fileList).has_value(), "Initial directory request rejected");
        fileList.set_session_id("session");
        require(!protocol::encodeMessage(fileList), "FileListRequest accepted session_id");
        fileList.clear_session_id();
        auto* page = fileList.mutable_file_list_result();
        page->set_request_id(1);
        page->set_success(true);
        require(protocol::validateMessage(fileList).has_value(), "Empty terminal page rejected");
        page->set_next_cursor("f:a");
        require(!protocol::validateMessage(fileList), "Empty page advertised a continuation");
        auto* folder = page->add_entries();
        folder->set_name("Z");
        folder->set_directory(true);
        page->add_entries()->set_name("A");
        page->add_entries()->set_name("a");
        const auto pageBytes = protocol::encodeMessage(fileList);
        require(pageBytes.has_value(), "Ordered case-distinct entries rejected");
        const auto pageDecoded = protocol::decodeMessageForRelay(*pageBytes);
        require(pageDecoded && pageDecoded->message.file_list_result().next_cursor() == "f:a", "Directory cursor lost in relay");
        for (const auto* cursor : {"f:A", "d:a", "f:b", "x:a"}) {
            page->set_next_cursor(cursor);
            require(!protocol::decodeMessage(fileList.SerializeAsString()), "Forged continuation accepted");
        }
        page->set_next_cursor("f:a");
        page->set_success(false);
        page->set_error(wire::FILE_ERROR_IO_FAILED);
        require(!protocol::validateMessage(fileList), "Failed listing carried a continuation");
        page->set_success(true);
        page->set_error(wire::FILE_ERROR_NONE);
        page->clear_next_cursor();
        for (const auto* name : {"A", "0", "../x", "a/b"}) {
            page->mutable_entries(2)->set_name(name);
            require(!protocol::validateMessage(fileList), "Duplicate, unordered or path-like entry accepted");
        }
        page->clear_entries();
        const std::string padding(protocol::kMaximumFileListNameBytes - 4, 'x');
        for (int i = 1000; i < 1110; ++i) {
            page->add_entries()->set_name(std::to_string(i) + padding);
        }
        require(!protocol::validateMessage(fileList), "Listing over the control byte budget accepted");

        wire::Envelope platformHello;
        platformHello.set_protocol_version(protocol::kVersion);
        platformHello.set_sequence(1);
        platformHello.mutable_hello()->set_device_id("linux-dev");
        platformHello.mutable_hello()->set_agent_version("0.2.0");
        platformHello.mutable_hello()->mutable_capabilities()->set_platform("linux-x64");
        platformHello.mutable_hello()->mutable_capabilities()->set_terminal(true);
        require(protocol::encodeMessage(platformHello).has_value(), "Linux hello rejected");
        platformHello.mutable_hello()->mutable_capabilities()->set_platform("macos-arm64");
        require(!protocol::encodeMessage(platformHello), "Unsupported platform accepted");

        wire::Envelope termData;
        termData.set_protocol_version(protocol::kVersion);
        termData.set_sequence(4);
        termData.set_session_id("session");
        termData.set_channel_id("ssh");
        termData.mutable_terminal_data()->set_data("ls -la\n");
        require(protocol::encodeMessage(termData).has_value(), "Valid terminal data rejected");
        termData.mutable_terminal_data()->set_data(std::string(64 * 1024 + 1, 'a'));
        require(!protocol::encodeMessage(termData), "Oversized terminal data accepted");

        wire::Envelope termExit;
        termExit.set_protocol_version(protocol::kVersion);
        termExit.set_sequence(5);
        termExit.set_session_id("session");
        termExit.set_channel_id("ssh");
        termExit.mutable_terminal_exit()->set_exit_code(0);
        require(protocol::encodeMessage(termExit).has_value(), "Valid terminal exit rejected");
        termExit.clear_channel_id();
        require(!protocol::encodeMessage(termExit), "Terminal exit without channel accepted");

        wire::Envelope execReq;
        execReq.set_protocol_version(protocol::kVersion);
        execReq.set_sequence(6);
        execReq.mutable_exec_command_request()->set_request_id(1);
        execReq.mutable_exec_command_request()->set_command("echo ok");
        execReq.mutable_exec_command_request()->set_timeout_ms(5000);
        require(protocol::encodeMessage(execReq).has_value(), "Valid ExecCommandRequest rejected");
        execReq.mutable_exec_command_request()->set_timeout_ms(50);
        require(!protocol::encodeMessage(execReq), "Sub-minimum ExecCommandRequest timeout accepted");
        execReq.mutable_exec_command_request()->set_timeout_ms(5000);
        execReq.set_session_id("sess");
        require(!protocol::encodeMessage(execReq), "ExecCommandRequest with session_id accepted");

        wire::Envelope execRes;
        execRes.set_protocol_version(protocol::kVersion);
        execRes.set_sequence(7);
        execRes.mutable_exec_command_result()->set_request_id(1);
        execRes.mutable_exec_command_result()->set_success(true);
        execRes.mutable_exec_command_result()->set_stdout_data("ok\n");
        require(protocol::encodeMessage(execRes).has_value(), "Valid ExecCommandResult rejected");
        execRes.mutable_exec_command_result()->set_stdout_data(std::string(protocol::kMaximumExecOutputBytes + 1, 'x'));
        require(!protocol::encodeMessage(execRes), "Oversized ExecCommandResult accepted");

        wire::Envelope snapStart;
        snapStart.set_protocol_version(protocol::kVersion);
        snapStart.set_sequence(8);
        snapStart.mutable_desktop_snapshot_start()->set_snapshot_id(std::string(64, 'a'));
        snapStart.mutable_desktop_snapshot_start()->set_max_width(1280);
        snapStart.mutable_desktop_snapshot_start()->set_max_height(720);
        require(protocol::encodeMessage(snapStart).has_value(), "Valid DesktopSnapshotStart rejected");
        snapStart.mutable_desktop_snapshot_start()->set_snapshot_id("bad");
        require(!protocol::encodeMessage(snapStart), "Malformed DesktopSnapshotStart id accepted");

        wire::DesktopSnapshotResult snapRes;
        snapRes.set_snapshot_id(std::string(64, 'b'));
        snapRes.set_success(true);
        snapRes.set_width(800);
        snapRes.set_height(600);
        snapRes.set_display_width(1920);
        snapRes.set_display_height(1080);
        snapRes.set_png_data("png");
        require(protocol::decodeDesktopSnapshotResult(snapRes.SerializeAsString()).has_value(), "Valid DesktopSnapshotResult rejected");
        snapRes.clear_png_data();
        require(!protocol::decodeDesktopSnapshotResult(snapRes.SerializeAsString()), "Successful DesktopSnapshotResult without png_data accepted");

        wire::Envelope actionReq;
        actionReq.set_protocol_version(protocol::kVersion);
        actionReq.set_sequence(9);
        actionReq.mutable_desktop_action_request()->set_request_id(1);
        actionReq.mutable_desktop_action_request()->set_action(wire::DesktopActionRequest::ACTION_CLICK);
        actionReq.mutable_desktop_action_request()->set_normalized(true);
        actionReq.mutable_desktop_action_request()->set_x(500);
        actionReq.mutable_desktop_action_request()->set_y(500);
        require(protocol::encodeMessage(actionReq).has_value(), "Valid DesktopActionRequest rejected");
        actionReq.mutable_desktop_action_request()->set_x(1001);
        require(!protocol::encodeMessage(actionReq), "Out-of-range normalized DesktopActionRequest coordinate accepted");

        require(protocol::validIdentifier("abc-DEF_01"), "Valid identifier rejected");
        require(!protocol::validIdentifier(""), "Empty identifier accepted");
        require(!protocol::validIdentifier("bad/id"), "Slash identifier accepted");
        require(protocol::validHexToken64(std::string(64, 'a')), "Valid hex token rejected");
        require(!protocol::validHexToken64(std::string(64, 'A')), "Uppercase hex token accepted");

        wire::Envelope probe;
        probe.set_protocol_version(protocol::kVersion);
        probe.set_session_id("session");
        probe.set_channel_id("input");
        probe.set_sequence(10);
        probe.mutable_desktop_probe()->set_nonce(2);
        probe.mutable_desktop_probe()->set_accepted_response_nonce(1);
        require(protocol::encodeMessage(probe).has_value(), "Valid DesktopProbe rejected");
        probe.set_generation(1);
        require(!protocol::encodeMessage(probe), "DesktopProbe with generation accepted");

        wire::Envelope refresh;
        refresh.set_protocol_version(protocol::kVersion);
        refresh.set_session_id("session");
        refresh.set_sequence(11);
        refresh.mutable_request_refresh();
        require(!protocol::encodeMessage(refresh), "RequestRefresh without channel_id accepted");
        refresh.set_channel_id("input");
        refresh.set_generation(2);
        require(protocol::encodeMessage(refresh).has_value(), "Valid RequestRefresh rejected");
        refresh.set_frame_id(1);
        require(!protocol::encodeMessage(refresh), "RequestRefresh with frame_id accepted");

        wire::DesktopToolMessage snap;
        snap.mutable_snapshot_result()->set_snapshot_id(std::string(64, 'a'));
        snap.mutable_snapshot_result()->set_success(true);
        snap.mutable_snapshot_result()->set_error(wire::DESKTOP_TOOL_ERROR_FAILED);
        snap.mutable_snapshot_result()->set_width(10);
        snap.mutable_snapshot_result()->set_height(10);
        snap.mutable_snapshot_result()->set_display_width(10);
        snap.mutable_snapshot_result()->set_display_height(10);
        snap.mutable_snapshot_result()->set_png_data("png");
        require(!protocol::validDesktopSnapshotResult(snap.snapshot_result()), "Snapshot success with non-NONE error accepted");

        const auto dxgiOffer = protocol::desktopSessionCapabilities(true, false);
        require((dxgiOffer.features() & protocol::kDesktopAudio) != 0, "Audio capability missing");
        require((dxgiOffer.features() & protocol::kDesktopCustomResolution) == 0, "Custom resolution unexpectedly set for DXGI fallback");
        const auto iddOffer = protocol::desktopSessionCapabilities(true, true);
        require((iddOffer.features() & protocol::kDesktopCustomResolution) != 0, "Custom resolution capability missing for IDD");

        video.mutable_video_frame()->set_data(std::string(8192, 'v'));
        video.mutable_video_frame()->set_target_bitrate(8000000);
        const auto encodedVideo = protocol::encodeMessage(video);
        require(encodedVideo.has_value(), "Relay test video encode failed");
        const auto relayVideo = protocol::decodeMessageForRelay(*encodedVideo);
        require(relayVideo && relayVideo->message.video_frame().data().empty() && relayVideo->omittedPayloadBytes == 8192 &&
                    relayVideo->message.video_frame().target_bitrate() == 8000000 && relayVideo->message.generation() == 1,
                "Relay video decode did not omit data while preserving metadata");
        hello.set_protocol_version(1);
        hello.mutable_hello()->mutable_capabilities()->set_desktop_input_contract(2);
        const auto validHelloBytes = protocol::encodeMessage(hello);
        require(validHelloBytes.has_value(), "Valid hello re-encode failed");
        const auto framedHello = protocol::encodeFramedMessageValidated(hello);
        require(framedHello && framedHello->size() == protocol::kStreamHeaderBytes + validHelloBytes->size(), "Framed encode size mismatch");
        std::array<std::byte, protocol::kStreamHeaderBytes> hdr{};
        std::memcpy(hdr.data(), framedHello->data(), hdr.size());
        const auto decodedHeader = protocol::decodeStreamHeader(hdr);
        require(decodedHeader && *decodedHeader == validHelloBytes->size() &&
                    std::string_view(*framedHello).substr(protocol::kStreamHeaderBytes) == *validHelloBytes,
                "Framed encode payload mismatch");
        wire::Envelope emptyCursor;
        emptyCursor.set_protocol_version(protocol::kVersion);
        emptyCursor.set_session_id("session");
        emptyCursor.set_channel_id("input");
        emptyCursor.set_sequence(3);
        emptyCursor.mutable_cursor_update()->set_visible(true);
        emptyCursor.mutable_cursor_update()->set_width(2);
        emptyCursor.mutable_cursor_update()->set_height(2);
        emptyCursor.mutable_cursor_update()->set_rgba(std::string(16, 'c'));
        const auto cursorBytes = protocol::encodeMessage(emptyCursor);
        require(cursorBytes.has_value(), "Relay cursor encode failed");
        const auto relayCursor = protocol::decodeMessageForRelay(*cursorBytes);
        require(relayCursor && relayCursor->message.cursor_update().rgba().empty() && relayCursor->omittedPayloadBytes == 16,
                "Relay cursor decode did not omit rgba while validating geometry");

        // AudioFrame relay decode omits payload while validating length.
        wire::Envelope audio;
        audio.set_protocol_version(protocol::kVersion);
        audio.set_session_id("session");
        audio.set_channel_id("input");
        audio.set_sequence(4);
        audio.mutable_audio_frame()->set_data(std::string(320, 'a'));
        audio.mutable_audio_frame()->set_timestamp_microseconds(20000);
        const auto audioBytes = protocol::encodeMessage(audio);
        require(audioBytes.has_value(), "Relay audio encode failed");
        const auto relayAudio = protocol::decodeMessageForRelay(*audioBytes);
        require(relayAudio && relayAudio->message.audio_frame().data().empty() && relayAudio->omittedPayloadBytes == 320 &&
                    relayAudio->message.audio_frame().timestamp_microseconds() == 20000,
                "Relay audio decode failed");

        // Non-media message fast path in decodeMessageForRelay.
        refresh.clear_frame_id();
        const auto refreshBytes = protocol::encodeMessage(refresh);
        require(refreshBytes.has_value(), "Valid RequestRefresh encode failed");
        const auto relayRefresh = protocol::decodeMessageForRelay(*refreshBytes);
        require(relayRefresh && relayRefresh->message.has_request_refresh() && relayRefresh->omittedPayloadBytes == 0,
                "Relay non-media decode failed");

        // Adversarial: 6-byte crafted length-delimited field declaring INT_MAX must fail immediately without huge allocation.
        const std::string dosField("\x12\xff\xff\xff\xff\x07", 6);
        const auto dosResult = protocol::decodeMessageForRelay(dosField);
        require(!dosResult && dosResult.error() == protocol::MessageError::kMalformed, "Crafted 2 GiB length accepted");

        // Adversarial: truncated VideoFrame submessage length (declared 1000 bytes, only 7 bytes present).
        std::string truncatedMedia;
        wire::Envelope headerOnly;
        headerOnly.set_protocol_version(protocol::kVersion);
        headerOnly.set_session_id("session");
        headerOnly.set_channel_id("video");
        headerOnly.set_sequence(1);
        headerOnly.set_generation(1);
        headerOnly.set_frame_id(1);
        truncatedMedia = headerOnly.SerializeAsString();
        truncatedMedia.append("\x9a\x01\xe8\x07\x0a\x05hello", 11);
        require(!protocol::decodeMessageForRelay(truncatedMedia), "Truncated VideoFrame submessage accepted");

        // Adversarial: media field followed by non-media body oneof must clear omittedPayloadBytes.
        wire::Envelope refreshTail;
        refreshTail.mutable_request_refresh();
        std::string overwrittenOneof = *cursorBytes;
        overwrittenOneof.append(refreshTail.SerializeAsString());
        const auto overwrittenResult = protocol::decodeMessageForRelay(overwrittenOneof);
        require(overwrittenResult && overwrittenResult->message.has_request_refresh() && overwrittenResult->omittedPayloadBytes == 0,
                "Stale omittedPayloadBytes survived oneof overwrite");

        // Adversarial: deep unknown-group nesting above kMaximumProtoRecursionDepth must be rejected.
        std::string deepGroups = *validHelloBytes;
        for (int depth = 0; depth < protocol::kMaximumProtoRecursionDepth + 2; ++depth) {
            deepGroups.push_back(static_cast<char>((50 << 3) | 3));
        }
        for (int depth = 0; depth < protocol::kMaximumProtoRecursionDepth + 2; ++depth) {
            deepGroups.push_back(static_cast<char>((50 << 3) | 4));
        }
        require(!protocol::decodeMessageForRelay(deepGroups), "Excessive group recursion accepted in relay decode");

        // Tightened field invariants: boot_time overflow, NUL in agent_version/codec, SSH read-only, ChannelOpen sequence.
        hello.mutable_hello()->mutable_capabilities()->set_boot_time_unix_seconds(static_cast<std::uint64_t>(INT64_MAX) + 1ULL);
        require(!protocol::encodeMessage(hello), "Signed-overflow boot_time_unix_seconds accepted");
        hello.mutable_hello()->mutable_capabilities()->set_boot_time_unix_seconds(1000);
        hello.mutable_hello()->set_agent_version(std::string("1.0\0bad", 7));
        require(!protocol::encodeMessage(hello), "Embedded NUL in agent_version accepted");
        hello.mutable_hello()->set_agent_version("1.0.0");

        wire::Envelope sshOpen;
        sshOpen.set_protocol_version(protocol::kVersion);
        sshOpen.set_sequence(1);
        sshOpen.set_session_id("session");
        sshOpen.mutable_session_open()->set_kind(wire::SSH);
        sshOpen.mutable_session_open()->set_write_control(false);
        auto* sshGrant = sshOpen.mutable_session_open()->add_channels();
        sshGrant->set_channel_id("ssh");
        sshGrant->set_purpose(wire::SSH_STREAM);
        sshGrant->set_ticket("ticket");
        require(!protocol::validateMessage(sshOpen), "Read-only SSH SessionOpen accepted");
        sshOpen.mutable_session_open()->set_write_control(true);
        require(protocol::validateMessage(sshOpen).has_value(), "Writable SSH SessionOpen rejected");

        wire::Envelope chanOpen;
        chanOpen.set_protocol_version(protocol::kVersion);
        chanOpen.set_sequence(2);
        chanOpen.set_session_id("session");
        chanOpen.set_channel_id("input");
        chanOpen.mutable_channel_open()->set_purpose(wire::DESKTOP_INPUT);
        chanOpen.mutable_channel_open()->set_ticket("ticket");
        require(!protocol::validateMessage(chanOpen), "ChannelOpen with sequence != 1 accepted");
        chanOpen.set_sequence(1);
        require(protocol::validateMessage(chanOpen).has_value(), "Valid ChannelOpen rejected");

        wire::Envelope badFileResult;
        badFileResult.set_protocol_version(protocol::kVersion);
        badFileResult.set_sequence(1);
        badFileResult.mutable_file_list_result()->set_request_id(1);
        badFileResult.mutable_file_list_result()->set_success(true);
        badFileResult.mutable_file_list_result()->set_error(wire::FILE_ERROR_IO_FAILED);
        require(!protocol::validateMessage(badFileResult), "FileListResult success with error accepted");

        std::cout << "Protocol bounds, compatibility and channel type checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

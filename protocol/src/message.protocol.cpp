#include "ultraterimal/protocol/message.protocol.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>

#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream_impl_lite.h>
#include <google/protobuf/wire_format_lite.h>

#include "ultraterimal/protocol/automation.protocol.h"
#include "ultraterimal/protocol/desktop_failure.protocol.h"
#include "ultraterimal/protocol/desktop_session.protocol.h"
#include "ultraterimal/protocol/file.protocol.h"
#include "ultraterimal/protocol/platform.protocol.h"
#include "ultraterimal/protocol/stream.protocol.h"
#include "ultraterimal/protocol/update.protocol.h"

namespace ultraterimal::protocol {
bool validIdentifier(std::string_view value) noexcept {
    return !value.empty() && value.size() <= 128 && std::all_of(value.begin(), value.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
    });
}
bool validHexToken64(std::string_view value) noexcept {
    return value.size() == 64 && std::all_of(value.begin(), value.end(), [](unsigned char c) {
               return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
           });
}
namespace {
bool identifier(std::string_view value) { return validIdentifier(value); }
bool restartOperationId(std::string_view value) { return validHexToken64(value); }
bool restartDeviceId(std::string_view value) {
    return value.size() == 66 && value.substr(0, 2) == "d-" && restartOperationId(value.substr(2));
}
bool dimensions(std::uint32_t width, std::uint32_t height) {
    return width > 0 && height > 0 && width <= 16384 && height <= 16384;
}
constexpr std::uint32_t kMaximumDurationMicroseconds = 60000000;
bool flowSample(const wire::DesktopFlowSample& sample) {
    return sample.frame_window() >= 1 && sample.frame_window() <= 128 && sample.byte_window() >= 16384 && sample.byte_window() <= 4 * 1024 * 1024 &&
           sample.pending_frames() <= 128 && sample.pending_bytes() <= 64 * 1024 * 1024 && sample.pressure_bytes() <= 64 * 1024 * 1024 &&
           sample.path_delay_microseconds() >= 1000 && sample.path_delay_microseconds() <= 2000000 && sample.oldest_frame_age_microseconds() <= 60000000 &&
           sample.delivery_bytes_per_second() <= 100000000 && sample.worker_dispatch_microseconds() <= 60000000 && sample.credit_wait_microseconds() <= 60000000 && sample.blocking_flags() <= 15 &&
           sample.input_apply_max_microseconds() <= 60000000 && sample.input_events() <= 1000000 && sample.owner_loop_late_microseconds() <= 60000000;
}
bool stageTiming(const wire::DesktopStageTiming& timing) {
    return timing.worker_queue_microseconds() <= kMaximumDurationMicroseconds &&
           timing.acquire_wait_microseconds() <= kMaximumDurationMicroseconds &&
           timing.source_age_microseconds() <= kMaximumDurationMicroseconds &&
           timing.pacing_credit_wait_microseconds() <= kMaximumDurationMicroseconds &&
           timing.gpu_sync_wait_microseconds() <= kMaximumDurationMicroseconds &&
           timing.prepare_cpu_microseconds() <= kMaximumDurationMicroseconds &&
           timing.video_encode_microseconds() <= kMaximumDurationMicroseconds;
}
bool browserTiming(const wire::DesktopBrowserTiming& timing) {
    return timing.receive_queue_microseconds() <= kMaximumDurationMicroseconds &&
           timing.decode_microseconds() <= kMaximumDurationMicroseconds &&
           timing.canvas_submit_microseconds() <= kMaximumDurationMicroseconds;
}
bool validUtf8(std::string_view value) noexcept {
    std::size_t index = 0;
    while (index < value.size()) {
        const auto lead = static_cast<unsigned char>(value[index]);
        if (lead == 0) {
            return false;
        }
        if (lead <= 0x7f) {
            ++index;
            continue;
        }
        std::size_t length = 0;
        std::uint32_t codepoint = 0;
        std::uint32_t minimum = 0;
        if ((lead & 0xe0) == 0xc0) {
            length = 2;
            codepoint = lead & 0x1f;
            minimum = 0x80;
        } else if ((lead & 0xf0) == 0xe0) {
            length = 3;
            codepoint = lead & 0x0f;
            minimum = 0x800;
        } else if ((lead & 0xf8) == 0xf0) {
            length = 4;
            codepoint = lead & 0x07;
            minimum = 0x10000;
        } else {
            return false;
        }
        if (index + length > value.size()) {
            return false;
        }
        for (std::size_t offset = 1; offset < length; ++offset) {
            const auto cont = static_cast<unsigned char>(value[index + offset]);
            if ((cont & 0xc0) != 0x80) {
                return false;
            }
            codepoint = (codepoint << 6) | (cont & 0x3f);
        }
        if (codepoint < minimum || codepoint > 0x10ffff || (codepoint >= 0xd800 && codepoint <= 0xdfff)) {
            return false;
        }
        index += length;
    }
    return true;
}
} // namespace
std::expected<void, MessageError> validateInputEvent(const wire::InputEvent& input) {
    bool valid = false;
    const bool noPosition = input.x() == 0 && input.y() == 0;
    const bool noText = input.text().empty();
    switch (input.kind()) {
    case wire::InputEvent::POINTER_MOVE:
        valid = input.x() >= 0 && input.y() >= 0 && input.x() < 16384 && input.y() < 16384 && !input.code() && !input.pressed() && !input.wheel_delta() && noText;
        break;
    case wire::InputEvent::BUTTON:
        valid = noPosition && input.code() <= 4 && !input.wheel_delta() && noText;
        break;
    case wire::InputEvent::KEY: {
        const auto code = input.code();
        valid = validVirtualKeyCode(code) && noPosition && !input.wheel_delta() && noText;
        break;
    }
    case wire::InputEvent::WHEEL:
        valid = noPosition && input.code() <= 1 && !input.pressed() && input.wheel_delta() != 0 && input.wheel_delta() >= -12000 && input.wheel_delta() <= 12000 && noText;
        break;
    case wire::InputEvent::RELEASE_ALL:
    case wire::InputEvent::SECURE_ATTENTION:
        valid = noPosition && !input.code() && !input.pressed() && !input.wheel_delta() && noText;
        break;
    case wire::InputEvent::TEXT:
        valid = noPosition && !input.code() && !input.pressed() && !input.wheel_delta() && !input.text().empty() && input.text().size() <= kMaximumInputTextBytes && validUtf8(input.text());
        break;
    default:
        break;
    }
    if (!valid) {
        return std::unexpected(MessageError::kInvalidField);
    }
    return {};
}
bool purposeMatches(wire::SessionKind kind, wire::ChannelPurpose purpose) noexcept {
    switch (kind) {
    case wire::DESKTOP:
        return purpose == wire::DESKTOP_INPUT || purpose == wire::DESKTOP_VIDEO;
    case wire::SSH:
        return purpose == wire::SSH_STREAM;
    default:
        return false;
    }
}
namespace {
std::expected<void, MessageError> validateEnvelopeFields(const wire::Envelope& m, std::optional<std::size_t> omittedPayloadBytes = std::nullopt) {
    if (m.protocol_version() != kVersion) {
        return std::unexpected(MessageError::kVersion);
    }
    if (m.body_case() == wire::Envelope::BODY_NOT_SET) {
        return std::unexpected(MessageError::kMissingBody);
    }
    if ((!m.session_id().empty() && !identifier(m.session_id())) || (!m.channel_id().empty() && !identifier(m.channel_id())) || m.sequence() == 0) {
        return std::unexpected(MessageError::kInvalidField);
    }
    const auto invalid = [] { return std::unexpected(MessageError::kInvalidField); };
    const auto noHeaderMeta = [&] {
        return m.session_id().empty() && m.channel_id().empty() && !m.generation() && !m.frame_id() && !m.base_frame_id();
    };
    const auto noFrameMeta = [&] {
        return !m.generation() && !m.frame_id() && !m.base_frame_id();
    };
    const auto sessionScoped = [&] {
        switch (m.body_case()) {
        case wire::Envelope::kHello:
        case wire::Envelope::kWelcome:
        case wire::Envelope::kHeartbeat:
        case wire::Envelope::kAgentLogs:
        case wire::Envelope::kAgentLogAck:
        case wire::Envelope::kAgentUpdate:
        case wire::Envelope::kWindowsLoginRequest:
        case wire::Envelope::kWindowsLoginResult:
        case wire::Envelope::kWindowsRestartRequest:
        case wire::Envelope::kWindowsRestartResult:
        case wire::Envelope::kFileListRequest:
        case wire::Envelope::kFileListResult:
        case wire::Envelope::kFileStatRequest:
        case wire::Envelope::kFileStatResult:
        case wire::Envelope::kFileTransferStart:
        case wire::Envelope::kExecCommandRequest:
        case wire::Envelope::kExecCommandResult:
        case wire::Envelope::kDesktopSnapshotStart:
        case wire::Envelope::kDesktopActionRequest:
        case wire::Envelope::kDesktopActionResult:
            return false;
        default:
            return true;
        }
    }();
    if (!sessionScoped && !noHeaderMeta()) {
        return invalid();
    }
    if (sessionScoped && !identifier(m.session_id())) {
        return invalid();
    }
    switch (m.body_case()) {
    case wire::Envelope::kHello:
        if (!identifier(m.hello().device_id()) || m.hello().agent_version().empty() || m.hello().agent_version().size() > 64 || m.hello().capabilities().desktop_input_contract() > 2 ||
            (!m.hello().capabilities().platform().empty() && !validPlatform(m.hello().capabilities().platform()))) {
            return invalid();
        }
        break;
    case wire::Envelope::kWelcome:
        if (m.welcome().heartbeat_seconds() < 1 || m.welcome().heartbeat_seconds() > 300) {
            return invalid();
        }
        break;
    case wire::Envelope::kAgentUpdate:
        if (!validUpdate(m.agent_update())) {
            return invalid();
        }
        break;
    case wire::Envelope::kAgentLogs: {
        const auto& batch = m.agent_logs();
        if (!identifier(batch.runtime_id()) || batch.entries_size() < 1 || batch.entries_size() > 16) {
            return invalid();
        }
        std::uint64_t previous = 0;
        for (const auto& entry : batch.entries()) {
            if (entry.sequence() <= previous || !entry.unix_milliseconds() || !wire::AgentLog_Event_IsValid(entry.event()) || entry.event() == wire::AgentLog::UNSPECIFIED ||
                (!entry.session_id().empty() && !identifier(entry.session_id()))) {
                return invalid();
            }
            if (entry.has_desktop_fault() && (entry.event() != wire::AgentLog::DESKTOP_FAILED || entry.session_id().empty() || !validDesktopFault(entry.desktop_fault()))) {
                return invalid();
            }
            previous = entry.sequence();
        }
        break;
    }
    case wire::Envelope::kAgentLogAck:
        if (!m.agent_log_ack().sequence()) {
            return invalid();
        }
        break;
    case wire::Envelope::kWindowsLoginRequest: {
        const auto& request = m.windows_login_request();
        const auto text = [](const std::string& value, std::size_t maximum) {
            return value.size() <= maximum && value.find('\0') == std::string::npos;
        };
        if (!request.request_id() ||
            !wire::WindowsLoginRequest_Action_IsValid(request.action()) || request.action() == wire::WindowsLoginRequest::UNSPECIFIED ||
            !text(request.username(), 512) || !text(request.domain(), 256) || !text(request.password(), 1024)) {
            return invalid();
        }
        if (request.action() != wire::WindowsLoginRequest::SAVE && (!request.username().empty() || !request.domain().empty() || !request.password().empty())) {
            return invalid();
        }
        break;
    }
    case wire::Envelope::kWindowsLoginResult: {
        const auto& result = m.windows_login_result();
        if (!result.request_id() ||
            result.username().size() > 512 || result.domain().size() > 256 ||
            result.username().find('\0') != std::string::npos || result.domain().find('\0') != std::string::npos ||
            (result.saved() && (!result.success() || result.username().empty())) ||
            (!result.saved() && (!result.username().empty() || !result.domain().empty()))) {
            return invalid();
        }
        break;
    }
    case wire::Envelope::kWindowsRestartRequest: {
        const auto& request = m.windows_restart_request();
        if (!restartOperationId(request.operation_id()) || !restartDeviceId(request.device_id()) ||
            !request.expires_at_unix_seconds()) {
            return invalid();
        }
        break;
    }
    case wire::Envelope::kWindowsRestartResult: {
        const auto& result = m.windows_restart_result();
        if (!restartOperationId(result.operation_id()) || !wire::WindowsRestartResult_Status_IsValid(result.status()) ||
            result.status() == wire::WindowsRestartResult::UNSPECIFIED) {
            return invalid();
        }
        break;
    }
    case wire::Envelope::kDesktopStart:
        if (!m.desktop_start().windows_session_id() || m.desktop_start().windows_session_id() == 0xffffffff || m.desktop_start().display_index() >= 64 ||
            (m.desktop_start().continuous_frames() && m.desktop_start().desktop_optimization_contract() != 2) ||
            (m.desktop_start().audio_enabled() && !m.desktop_start().desktop_audio()) ||
            (m.desktop_start().write_control() ? m.desktop_start().desktop_input_contract() != 2 : m.desktop_start().desktop_input_contract() != 0)) {
            return invalid();
        }
        [[fallthrough]];
    case wire::Envelope::kDesktopReady:
        if (m.sequence() != 1 || !m.channel_id().empty() || !noFrameMeta()) {
            return invalid();
        }
        break;
    case wire::Envelope::kSessionOpen:
        if (!wire::SessionKind_IsValid(m.session_open().kind()) || m.session_open().kind() == wire::SESSION_UNSPECIFIED || m.session_open().channels_size() != (m.session_open().kind() == wire::DESKTOP ? 2 : 1) ||
            ((m.session_open().kind() == wire::DESKTOP && m.session_open().write_control()) ? m.session_open().desktop_input_contract() != 2 : m.session_open().desktop_input_contract() != 0)) {
            return invalid();
        }
        for (int i = 0; i < m.session_open().channels_size(); ++i) {
            const auto& channel = m.session_open().channels(i);
            if (!identifier(channel.channel_id()) || !purposeMatches(m.session_open().kind(), channel.purpose()) || channel.ticket().empty() || channel.ticket().size() > 4096) {
                return invalid();
            }
            for (int j = 0; j < i; ++j) {
                const auto& previous = m.session_open().channels(j);
                if (previous.channel_id() == channel.channel_id() || previous.purpose() == channel.purpose()) {
                    return invalid();
                }
            }
        }
        break;
    case wire::Envelope::kChannelOpen:
        if (!identifier(m.channel_id()) || !noFrameMeta() ||
            !wire::ChannelPurpose_IsValid(m.channel_open().purpose()) || m.channel_open().purpose() == wire::CHANNEL_UNSPECIFIED ||
            m.channel_open().ticket().empty() || m.channel_open().ticket().size() > 4096) {
            return invalid();
        }
        break;
    case wire::Envelope::kDesktopProbe:
        if (!identifier(m.channel_id()) || !noFrameMeta() ||
            !m.desktop_probe().nonce() || m.desktop_probe().accepted_response_nonce() >= m.desktop_probe().nonce()) {
            return invalid();
        }
        break;
    case wire::Envelope::kRequestRefresh:
        if (!identifier(m.channel_id()) || m.frame_id() || m.base_frame_id()) {
            return invalid();
        }
        break;
    case wire::Envelope::kChannelReady:
        if (!identifier(m.channel_id()) || m.sequence() != 1 || !noFrameMeta() ||
            (m.channel_ready().continuous_frames() && m.channel_ready().desktop_optimization_contract() != 2)) {
            return invalid();
        }
        if (m.channel_ready().desktop_audio() && m.channel_ready().purpose() != wire::DESKTOP_INPUT) {
            return invalid();
        }
        if (m.channel_ready().purpose() == wire::SSH_STREAM) {
            if (m.channel_ready().desktop_optimization_contract() != 0 || m.channel_ready().continuous_frames()) {
                return invalid();
            }
        } else if (m.channel_ready().purpose() != wire::DESKTOP_INPUT && m.channel_ready().purpose() != wire::DESKTOP_VIDEO) {
            return invalid();
        }
        break;
    case wire::Envelope::kVideoConfig:
        if (m.video_config().has_session_capabilities() && !validDesktopSessionCapabilities(m.video_config().session_capabilities())) {
            return invalid();
        }
        if (m.video_config().display_modes_size() > 128 || (m.video_config().continuous_frames() && m.video_config().desktop_optimization_contract() != 2)) {
            return invalid();
        }
        for (const auto& mode : m.video_config().display_modes()) {
            if (mode.width() < 16 || mode.height() < 16 || mode.width() > 4096 || mode.height() > 2160 || mode.width() % 2 || mode.height() % 2) {
                return invalid();
            }
        }
        if (!m.generation() || !dimensions(m.video_config().width(), m.video_config().height()) ||
            static_cast<std::uint64_t>(m.video_config().width()) * m.video_config().height() > 33554432ULL ||
            m.video_config().codec().empty() || m.video_config().codec().size() > 128) {
            return invalid();
        }
        break;
    case wire::Envelope::kVideoFrame: {
        const auto& frame = m.video_frame();
        const std::size_t dataSize = omittedPayloadBytes.value_or(frame.data().size());
        if (!m.generation() || !m.frame_id() || dataSize == 0 || (frame.gpu_encoding() && !frame.hardware_encoding()) ||
            (frame.repeated() ? !m.base_frame_id() || m.base_frame_id() >= m.frame_id() : m.base_frame_id() != 0) ||
            !stageTiming(frame.stage_timing()) ||
            (frame.has_target_frames_per_second() != frame.has_target_bitrate()) ||
            (frame.has_target_frames_per_second() &&
             (frame.target_frames_per_second() < 5 || frame.target_frames_per_second() > 60 ||
              frame.target_bitrate() < 64000 || frame.target_bitrate() > 100000000))) {
            return invalid();
        }
        break;
    }
    case wire::Envelope::kQualityFeedback: {
        const auto& feedback = m.quality_feedback();
        if (feedback.maximum_pending_video_frames() > 128 ||
            !browserTiming(feedback.browser_timing()) || (feedback.has_browser_timing() && (!feedback.displayed_generation() || !feedback.displayed_frame()))) {
            return invalid();
        }
        if (feedback.has_visible_frame_timing()) {
            const auto& timing = feedback.visible_frame_timing();
            if (feedback.background() || timing.sample_count() < 20 || timing.sample_count() > 120 ||
                !timing.p95_microseconds() || timing.p95_microseconds() > 30000000 ||
                timing.p99_microseconds() < timing.p95_microseconds() || timing.p99_microseconds() > 30000000 ||
                timing.long_gap_count() > timing.sample_count() ||
                !timing.observed_fps_milli() || timing.observed_fps_milli() > 240000) {
                return invalid();
            }
        }
        break;
    }
    case wire::Envelope::kDesktopPipelineReport: {
        const auto& report = m.desktop_pipeline_report();
        if (!identifier(m.channel_id()) || !noFrameMeta() || report.samples_size() > 32 ||
            (!report.samples_size() && !report.dropped_samples())) {
            return invalid();
        }
        for (const auto& sample : report.samples()) {
            if (!sample.generation() || !sample.frame_id() ||
                (sample.source() != wire::DesktopPipelineSample::DESKTOP_WORKER && sample.source() != wire::DesktopPipelineSample::AGENT_RELAY) ||
                (sample.has_flow_sample() && (sample.source() != wire::DesktopPipelineSample::DESKTOP_WORKER || !flowSample(sample.flow_sample()))) ||
                sample.ipc_write_microseconds() > kMaximumDurationMicroseconds || sample.send_queue_wait_microseconds() > kMaximumDurationMicroseconds ||
                sample.native_write_microseconds() > kMaximumDurationMicroseconds) {
                return invalid();
            }
        }
        break;
    }
    case wire::Envelope::kDesktopVideoCapabilities:
        if (!noFrameMeta()) {
            return invalid();
        }
        break;
    case wire::Envelope::kInputEvent:
        if (!m.generation() || m.frame_id() || m.base_frame_id() || !validateInputEvent(m.input_event())) {
            return invalid();
        }
        break;
    case wire::Envelope::kDesktopResize:
        if (!m.desktop_resize().request_id() || m.desktop_resize().width() < 16 || m.desktop_resize().height() < 16 ||
            m.desktop_resize().width() > 4096 || m.desktop_resize().height() > 2160 ||
            m.desktop_resize().width() % 2 || m.desktop_resize().height() % 2 || !noFrameMeta()) {
            return invalid();
        }
        break;
    case wire::Envelope::kDesktopResizeResult:
        if (!m.desktop_resize_result().request_id() || !noFrameMeta()) {
            return invalid();
        }
        break;
    case wire::Envelope::kDesktopSecureAttentionResult:
        if (!noFrameMeta()) {
            return invalid();
        }
        break;
    case wire::Envelope::kCursorUpdate: {
        const auto& cursor = m.cursor_update();
        const std::size_t rgbaSize = omittedPayloadBytes.value_or(cursor.rgba().size());
        if (rgbaSize == 0) {
            if (cursor.width() || cursor.height() || cursor.hotspot_x() || cursor.hotspot_y()) {
                return invalid();
            }
        } else if (!dimensions(cursor.width(), cursor.height()) || cursor.width() > 1024 || cursor.height() > 1024 ||
                   cursor.hotspot_x() >= cursor.width() || cursor.hotspot_y() >= cursor.height() ||
                   rgbaSize != static_cast<std::uint64_t>(cursor.width()) * cursor.height() * 4) {
            return invalid();
        }
        break;
    }
    case wire::Envelope::kTerminalData:
        if (!identifier(m.channel_id()) || !noFrameMeta() || m.terminal_data().data().size() > 64 * 1024) {
            return invalid();
        }
        break;
    case wire::Envelope::kTerminalResize:
        if (!identifier(m.channel_id()) || !noFrameMeta() || !dimensions(m.terminal_resize().columns(), m.terminal_resize().rows()) ||
            m.terminal_resize().columns() > kMaximumTerminalColumns || m.terminal_resize().rows() > kMaximumTerminalRows) {
            return invalid();
        }
        break;
    case wire::Envelope::kTerminalExit:
        if (!identifier(m.channel_id()) || !noFrameMeta()) {
            return invalid();
        }
        break;
    case wire::Envelope::kSessionClose:
        if (m.session_close().reason().size() > 1024 || m.session_close().reason().find('\0') != std::string::npos || !noFrameMeta()) {
            return invalid();
        }
        break;
    case wire::Envelope::kSessionError:
        if (m.session_error().code().empty() || m.session_error().code().size() > 128 || m.session_error().code().find('\0') != std::string::npos ||
            m.session_error().message().size() > 1024 || m.session_error().message().find('\0') != std::string::npos ||
            !noFrameMeta()) {
            return invalid();
        }
        break;
    case wire::Envelope::kFileListRequest:
        if (!m.file_list_request().request_id() || !validFilePathText(m.file_list_request().path(), true)) {
            return invalid();
        }
        break;
    case wire::Envelope::kFileListResult: {
        const auto& result = m.file_list_result();
        if (!result.request_id() || !wire::FileErrorCode_IsValid(result.error()) || !validFilePathText(result.normalized_path(), true) || !validFilePathText(result.parent_path(), true) ||
            static_cast<std::size_t>(result.entries_size()) > kMaximumFileListEntries) {
            return invalid();
        }
        for (const auto& entry : result.entries()) {
            if (entry.name().empty() || entry.name().size() > 512 || entry.name().find('\0') != std::string::npos) {
                return invalid();
            }
        }
        break;
    }
    case wire::Envelope::kFileStatRequest:
        if (!m.file_stat_request().request_id() || !validFilePathText(m.file_stat_request().path(), false)) {
            return invalid();
        }
        break;
    case wire::Envelope::kFileStatResult: {
        const auto& result = m.file_stat_result();
        if (!result.request_id() || !wire::FileErrorCode_IsValid(result.error()) || result.name().size() > 512 || result.name().find('\0') != std::string::npos) {
            return invalid();
        }
        break;
    }
    case wire::Envelope::kFileTransferStart: {
        const auto& start = m.file_transfer_start();
        if (!validTransferId(start.transfer_id()) || (start.direction() != wire::FileTransferStart::DOWNLOAD && start.direction() != wire::FileTransferStart::UPLOAD) ||
            !validFilePathText(start.path(), false)) {
            return invalid();
        }
        break;
    }
    case wire::Envelope::kExecCommandRequest:
        if (!validExecCommandRequest(m.exec_command_request())) {
            return invalid();
        }
        break;
    case wire::Envelope::kExecCommandResult:
        if (!validExecCommandResult(m.exec_command_result())) {
            return invalid();
        }
        break;
    case wire::Envelope::kDesktopSnapshotStart:
        if (!validDesktopSnapshotStart(m.desktop_snapshot_start())) {
            return invalid();
        }
        break;
    case wire::Envelope::kDesktopActionRequest:
        if (!validDesktopActionRequest(m.desktop_action_request())) {
            return invalid();
        }
        break;
    case wire::Envelope::kDesktopActionResult:
        if (!validDesktopActionResult(m.desktop_action_result())) {
            return invalid();
        }
        break;
    case wire::Envelope::kAudioControl:
        if (!identifier(m.channel_id()) || !noFrameMeta()) {
            return invalid();
        }
        break;
    case wire::Envelope::kAudioConfig: {
        const auto& config = m.audio_config();
        if (!identifier(m.channel_id()) || !noFrameMeta()) {
            return invalid();
        }
        if (config.available()) {
            if (config.codec() != "opus" || config.sample_rate() != 48000 || config.channels() < 1 || config.channels() > 2) {
                return invalid();
            }
        } else if (!config.codec().empty() || config.sample_rate() || config.channels()) {
            return invalid();
        }
        break;
    }
    case wire::Envelope::kAudioFrame: {
        const std::size_t dataSize = omittedPayloadBytes.value_or(m.audio_frame().data().size());
        if (!identifier(m.channel_id()) || !noFrameMeta() || dataSize == 0 || dataSize > 4096) {
            return invalid();
        }
        break;
    }
    default:
        break;
    }
    return {};
}
template <typename Message>
bool mergeRawTagField(google::protobuf::io::CodedInputStream& input, std::uint32_t tag, Message& target, std::string& scratch) {
    using WireFormatLite = google::protobuf::internal::WireFormatLite;
    const auto wireType = WireFormatLite::GetTagWireType(tag);
    scratch.clear();
    if (wireType == WireFormatLite::WIRETYPE_LENGTH_DELIMITED) {
        std::uint32_t fieldLength = 0;
        if (!input.ReadVarint32(&fieldLength) || fieldLength > static_cast<std::uint32_t>(std::numeric_limits<int>::max())) {
            return false;
        }
        {
            google::protobuf::io::StringOutputStream out(&scratch);
            google::protobuf::io::CodedOutputStream codedOut(&out);
            codedOut.WriteTag(tag);
            codedOut.WriteVarint32(fieldLength);
        }
        const std::size_t prefixSize = scratch.size();
        bool ok = false;
        scratch.resize_and_overwrite(prefixSize + fieldLength, [&](char* dst, std::size_t) {
            ok = input.ReadRaw(dst + prefixSize, static_cast<int>(fieldLength));
            return ok ? prefixSize + fieldLength : 0;
        });
        if (!ok) {
            return false;
        }
    } else {
        google::protobuf::io::StringOutputStream out(&scratch);
        google::protobuf::io::CodedOutputStream codedOut(&out);
        if (!WireFormatLite::SkipField(&input, tag, &codedOut)) {
            return false;
        }
    }
    google::protobuf::io::CodedInputStream fieldInput(reinterpret_cast<const std::uint8_t*>(scratch.data()), static_cast<int>(scratch.size()));
    return target.MergePartialFromCodedStream(&fieldInput) && fieldInput.ConsumedEntireMessage();
}
template <typename SubMessage>
bool parseSubMessageSkippingBytesField(google::protobuf::io::CodedInputStream& input, SubMessage* target, int skippedFieldNumber, std::size_t& skippedBytesSize, std::string& scratch) {
    using WireFormatLite = google::protobuf::internal::WireFormatLite;
    std::uint32_t length = 0;
    if (!input.ReadVarint32(&length) || length > static_cast<std::uint32_t>(std::numeric_limits<int>::max())) {
        return false;
    }
    const auto limit = input.PushLimit(static_cast<int>(length));
    // Re-read bytes payload sizes only for fields inside this length-delimited submessage.
    while (const auto tag = input.ReadTag()) {
        const int fieldNumber = WireFormatLite::GetTagFieldNumber(tag);
        if (fieldNumber == skippedFieldNumber && WireFormatLite::GetTagWireType(tag) == WireFormatLite::WIRETYPE_LENGTH_DELIMITED) {
            std::uint32_t fieldLength = 0;
            if (!input.ReadVarint32(&fieldLength) || fieldLength > static_cast<std::uint32_t>(std::numeric_limits<int>::max()) ||
                !input.Skip(static_cast<int>(fieldLength))) {
                return false;
            }
            skippedBytesSize = fieldLength;
            continue;
        }
        if (!mergeRawTagField(input, tag, *target, scratch)) {
            return false;
        }
    }
    if (!input.ConsumedEntireMessage()) {
        return false;
    }
    input.PopLimit(limit);
    return true;
}
} // namespace
std::expected<void, MessageError> validateMessage(const wire::Envelope& m) {
    if (m.ByteSizeLong() > kMaximumMessageBytes) {
        return std::unexpected(MessageError::kTooLarge);
    }
    return validateEnvelopeFields(m);
}
std::expected<wire::Envelope, MessageError> decodeMessage(std::string_view bytes) {
    auto message = parseBoundedProto<wire::Envelope>(bytes, kMaximumMessageBytes, false);
    if (!message) {
        return std::unexpected(message.error());
    }
    if (auto result = validateEnvelopeFields(*message); !result) {
        return std::unexpected(result.error());
    }
    return message;
}
std::expected<RelayEnvelope, MessageError> decodeMessageForRelay(std::string_view bytes) {
    if (bytes.size() > kMaximumMessageBytes) {
        return std::unexpected(MessageError::kTooLarge);
    }
    google::protobuf::io::CodedInputStream input(reinterpret_cast<const std::uint8_t*>(bytes.data()), static_cast<int>(bytes.size()));
    input.SetTotalBytesLimit(static_cast<int>(kMaximumMessageBytes));
    input.SetRecursionLimit(kMaximumProtoRecursionDepth);
    RelayEnvelope out;
    std::string scratch;
    using WireFormatLite = google::protobuf::internal::WireFormatLite;
    while (const auto tag = input.ReadTag()) {
        const int fieldNumber = WireFormatLite::GetTagFieldNumber(tag);
        const auto wireType = WireFormatLite::GetTagWireType(tag);
        if (wireType == WireFormatLite::WIRETYPE_LENGTH_DELIMITED &&
            (fieldNumber == wire::Envelope::kVideoFrameFieldNumber ||
             fieldNumber == wire::Envelope::kCursorUpdateFieldNumber ||
             fieldNumber == wire::Envelope::kAudioFrameFieldNumber)) {
            if (fieldNumber == wire::Envelope::kVideoFrameFieldNumber) {
                if (out.message.body_case() != wire::Envelope::kVideoFrame) {
                    out.omittedPayloadBytes = 0;
                }
                if (!parseSubMessageSkippingBytesField(input, out.message.mutable_video_frame(), wire::VideoFrame::kDataFieldNumber, out.omittedPayloadBytes, scratch)) {
                    return std::unexpected(MessageError::kMalformed);
                }
            } else if (fieldNumber == wire::Envelope::kCursorUpdateFieldNumber) {
                if (out.message.body_case() != wire::Envelope::kCursorUpdate) {
                    out.omittedPayloadBytes = 0;
                }
                if (!parseSubMessageSkippingBytesField(input, out.message.mutable_cursor_update(), wire::CursorUpdate::kRgbaFieldNumber, out.omittedPayloadBytes, scratch)) {
                    return std::unexpected(MessageError::kMalformed);
                }
            } else {
                if (out.message.body_case() != wire::Envelope::kAudioFrame) {
                    out.omittedPayloadBytes = 0;
                }
                if (!parseSubMessageSkippingBytesField(input, out.message.mutable_audio_frame(), wire::AudioFrame::kDataFieldNumber, out.omittedPayloadBytes, scratch)) {
                    return std::unexpected(MessageError::kMalformed);
                }
            }
            continue;
        }
        if (!mergeRawTagField(input, tag, out.message, scratch)) {
            return std::unexpected(MessageError::kMalformed);
        }
    }
    if (!input.ConsumedEntireMessage()) {
        return std::unexpected(MessageError::kMalformed);
    }
    std::optional<std::size_t> omitted;
    if (out.message.has_video_frame() || out.message.has_cursor_update() || out.message.has_audio_frame()) {
        omitted = out.omittedPayloadBytes;
    }
    if (auto result = validateEnvelopeFields(out.message, omitted); !result) {
        return std::unexpected(result.error());
    }
    return out;
}
std::expected<std::string, MessageError> encodeMessageValidated(const wire::Envelope& message) {
    const std::size_t size = message.ByteSizeLong();
    if (size > kMaximumMessageBytes) {
        return std::unexpected(MessageError::kTooLarge);
    }
    std::string bytes;
    bool serialized = true;
    bytes.resize_and_overwrite(size, [&](char* data, std::size_t n) noexcept {
        if (!message.IsInitialized()) {
            serialized = false;
            return std::size_t{0};
        }
        (void)message.SerializeWithCachedSizesToArray(reinterpret_cast<std::uint8_t*>(data));
        return n;
    });
    if (!serialized) {
        return std::unexpected(MessageError::kMalformed);
    }
    return bytes;
}
std::expected<std::string, MessageError> encodeFramedMessageValidated(const wire::Envelope& message, std::size_t maximum) {
    const std::size_t size = message.ByteSizeLong();
    const auto header = encodeStreamHeader(size, maximum);
    if (!header) {
        return std::unexpected(header.error());
    }
    std::string bytes;
    bool serialized = true;
    bytes.resize_and_overwrite(kStreamHeaderBytes + size, [&](char* data, std::size_t n) noexcept {
        if (!message.IsInitialized()) {
            serialized = false;
            return std::size_t{0};
        }
        for (std::size_t i = 0; i < kStreamHeaderBytes; ++i) {
            data[i] = static_cast<char>((*header)[i]);
        }
        (void)message.SerializeWithCachedSizesToArray(reinterpret_cast<std::uint8_t*>(data + kStreamHeaderBytes));
        return n;
    });
    if (!serialized) {
        return std::unexpected(MessageError::kMalformed);
    }
    return bytes;
}
std::expected<std::string, MessageError> encodeMessage(const wire::Envelope& message) {
    if (auto result = validateEnvelopeFields(message); !result) {
        return std::unexpected(result.error());
    }
    return encodeMessageValidated(message);
}
} // namespace ultraterimal::protocol

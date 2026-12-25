#include <iostream>
#include <stdexcept>

#include "ultraterimal/protocol/desktop.protocol.h"

namespace {
using namespace ultraterimal;
using namespace ultraterimal::protocol;
void require(bool condition) {
    if (!condition) {
        throw std::runtime_error("Desktop channel invariant failed");
    }
}
bool rejected(const tl::expected<void, DesktopMessageError>& result, DesktopMessageError error) { return !result && result.error() == error; }
wire::Envelope envelope(std::uint64_t sequence, std::string channel = "video") {
    wire::Envelope message;
    message.set_protocol_version(kVersion);
    message.set_session_id("session");
    message.set_channel_id(channel);
    message.set_sequence(sequence);
    return message;
}
void verifyPermissions() {
    DesktopChannelValidator viewer({"session", "input", wire::DESKTOP_INPUT, ChannelSource::kBrowser, false});
    auto input = envelope(2, "input");
    input.set_generation(1);
    input.mutable_input_event()->set_kind(wire::InputEvent::KEY);
    input.mutable_input_event()->set_code(65);
    require(rejected(viewer.accept(input), DesktopMessageError::kReadOnly));
    DesktopChannelValidator writer({"session", "input", wire::DESKTOP_INPUT, ChannelSource::kBrowser, true});
    auto missingGeneration = input;
    missingGeneration.set_generation(0);
    require(rejected(writer.accept(missingGeneration), DesktopMessageError::kMalformed));
    auto framedInput = input;
    framedInput.set_frame_id(1);
    require(rejected(writer.accept(framedInput), DesktopMessageError::kMalformed));
    auto wrong = input;
    wrong.set_session_id("other");
    require(rejected(writer.accept(wrong), DesktopMessageError::kBinding));
    wrong = input;
    wrong.set_channel_id("video");
    require(rejected(writer.accept(wrong), DesktopMessageError::kBinding));
    require(writer.accept(input).has_value());
    require(rejected(writer.accept(input), DesktopMessageError::kReplay));
    auto feedback = envelope(2, "input");
    feedback.mutable_quality_feedback()->set_queue_depth(1);
    require(viewer.accept(feedback).has_value());
    auto timed = envelope(2, "input");
    timed.mutable_quality_feedback()->set_displayed_frame(1);
    auto* timing = timed.mutable_quality_feedback()->mutable_visible_frame_timing();
    timing->set_sample_count(120);
    timing->set_p95_microseconds(48000);
    timing->set_p99_microseconds(64000);
    timing->set_long_gap_count(3);
    timing->set_observed_fps_milli(27500);
    const auto encodedTiming = encodeMessage(timed);
    require(encodedTiming.has_value());
    const auto decodedTiming = decodeMessage(*encodedTiming);
    require(decodedTiming && decodedTiming->quality_feedback().visible_frame_timing().p95_microseconds() == 48000);
    DesktopChannelValidator timedViewer({"session", "input", wire::DESKTOP_INPUT, ChannelSource::kBrowser, false});
    require(timedViewer.accept(*decodedTiming).has_value());
    const auto invalidTiming = [&](const wire::Envelope& message) {
        DesktopChannelValidator validator({"session", "input", wire::DESKTOP_INPUT, ChannelSource::kBrowser, false});
        return rejected(validator.accept(message), DesktopMessageError::kMalformed);
    };
    timing->set_sample_count(121);
    require(invalidTiming(timed));
    timing->set_sample_count(19);
    require(invalidTiming(timed));
    timing->set_sample_count(120);
    timing->set_p99_microseconds(47000);
    require(invalidTiming(timed));
    timing->set_p99_microseconds(64000);
    timing->set_long_gap_count(121);
    require(invalidTiming(timed));
    timing->set_long_gap_count(3);
    timing->set_p95_microseconds(0);
    require(invalidTiming(timed));
    timing->set_p95_microseconds(30000001);
    timing->set_p99_microseconds(30000001);
    require(invalidTiming(timed));
    timing->set_p95_microseconds(48000);
    timing->set_p99_microseconds(30000001);
    require(invalidTiming(timed));
    timing->set_p99_microseconds(64000);
    timing->set_observed_fps_milli(0);
    require(invalidTiming(timed));
    timing->set_observed_fps_milli(240001);
    require(invalidTiming(timed));
    timing->set_observed_fps_milli(27500);
    timed.mutable_quality_feedback()->set_background(true);
    require(invalidTiming(timed));
    for (const auto capacity : {0u, 128u}) {
        auto capable = envelope(2, "input");
        capable.mutable_quality_feedback()->set_maximum_pending_video_frames(capacity);
        DesktopChannelValidator validator({"session", "input", wire::DESKTOP_INPUT, ChannelSource::kBrowser, false});
        require(validator.accept(capable).has_value());
    }
    auto unsupportedCapacity = envelope(2, "input");
    unsupportedCapacity.mutable_quality_feedback()->set_maximum_pending_video_frames(129);
    DesktopChannelValidator unsupportedValidator({"session", "input", wire::DESKTOP_INPUT, ChannelSource::kBrowser, false});
    require(rejected(unsupportedValidator.accept(unsupportedCapacity), DesktopMessageError::kMalformed));
    auto refresh = envelope(3, "input");
    refresh.mutable_request_refresh();
    require(viewer.accept(refresh).has_value());
    auto resize = envelope(4, "input");
    resize.mutable_desktop_resize()->set_request_id(1);
    resize.mutable_desktop_resize()->set_width(1920);
    resize.mutable_desktop_resize()->set_height(1080);
    require(rejected(viewer.accept(resize), DesktopMessageError::kReadOnly));
    require(writer.accept(resize).has_value());
    resize.set_sequence(5);
    resize.mutable_desktop_resize()->set_width(1919);
    require(rejected(writer.accept(resize), DesktopMessageError::kMalformed));
    resize.mutable_desktop_resize()->set_width(4098);
    require(rejected(writer.accept(resize), DesktopMessageError::kMalformed));
    resize.mutable_desktop_resize()->set_width(1920);
    resize.mutable_desktop_resize()->set_request_id(0);
    require(rejected(writer.accept(resize), DesktopMessageError::kMalformed));
    DesktopChannelValidator agent({"session", "input", wire::DESKTOP_INPUT, ChannelSource::kAgent, true});
    require(rejected(agent.accept(input), DesktopMessageError::kDirection));
    auto cursor = envelope(2, "input");
    cursor.mutable_cursor_update()->set_visible(false);
    require(agent.accept(cursor).has_value());
    cursor.set_sequence(3);
    cursor.mutable_cursor_update()->set_width(2);
    cursor.mutable_cursor_update()->set_height(2);
    cursor.mutable_cursor_update()->set_rgba(std::string(15, '\0'));
    require(rejected(agent.accept(cursor), DesktopMessageError::kMalformed));
    cursor.mutable_cursor_update()->set_rgba(std::string(16, '\0'));
    cursor.mutable_cursor_update()->set_hotspot_x(2);
    require(rejected(agent.accept(cursor), DesktopMessageError::kMalformed));
    cursor.mutable_cursor_update()->set_hotspot_x(1);
    require(agent.accept(cursor).has_value());
    cursor.set_sequence(4);
    require(rejected(viewer.accept(cursor), DesktopMessageError::kDirection));
}
void verifySecureAttention() {
    auto request = envelope(2, "input");
    request.set_generation(1);
    request.mutable_input_event()->set_kind(wire::InputEvent::SECURE_ATTENTION);
    DesktopChannelValidator viewer({"session", "input", wire::DESKTOP_INPUT, ChannelSource::kBrowser, false});
    DesktopChannelValidator writer({"session", "input", wire::DESKTOP_INPUT, ChannelSource::kBrowser, true});
    DesktopChannelValidator agent({"session", "input", wire::DESKTOP_INPUT, ChannelSource::kAgent, true});
    require(rejected(viewer.accept(request), DesktopMessageError::kReadOnly));
    auto malformed = request;
    malformed.mutable_input_event()->set_code(46);
    require(rejected(writer.accept(malformed), DesktopMessageError::kMalformed));
    malformed = request;
    malformed.set_generation(0);
    require(rejected(writer.accept(malformed), DesktopMessageError::kMalformed));
    require(rejected(agent.accept(request), DesktopMessageError::kDirection));
    const auto encoded = encodeMessage(request);
    require(encoded.has_value());
    require(writer.accept(*decodeMessage(*encoded)).has_value());
    require(rejected(writer.accept(request), DesktopMessageError::kReplay));
    auto result = envelope(3, "input");
    result.mutable_desktop_secure_attention_result()->set_win32_error(1260);
    require(agent.accept(result).has_value());
    require(rejected(writer.accept(result), DesktopMessageError::kDirection));
}
void verifyProbe() {
    for (const auto source : {ChannelSource::kAgent, ChannelSource::kBrowser}) {
        DesktopChannelValidator input({"session", "input", wire::DESKTOP_INPUT, source, false});
        auto probe = envelope(2, "input");
        probe.mutable_desktop_probe()->set_nonce(1);
        require(input.accept(probe).has_value());
        require(rejected(input.accept(probe), DesktopMessageError::kReplay));
        probe.set_sequence(3);
        probe.mutable_desktop_probe()->set_nonce(0);
        require(rejected(input.accept(probe), DesktopMessageError::kMalformed));
        probe.mutable_desktop_probe()->set_nonce(2);
        probe.set_generation(1);
        require(rejected(input.accept(probe), DesktopMessageError::kMalformed));
        probe.set_generation(0);
        probe.mutable_desktop_probe()->set_reset_input(true);
        probe.mutable_desktop_probe()->set_accepted_response_nonce(2);
        require(rejected(input.accept(probe), DesktopMessageError::kMalformed));
        probe.mutable_desktop_probe()->set_accepted_response_nonce(1);
        wire::Envelope decoded;
        require(decoded.ParseFromString(probe.SerializeAsString()) && decoded.desktop_probe().reset_input());
        if (source == ChannelSource::kAgent) {
            require(input.accept(decoded).has_value());
        } else {
            require(rejected(input.accept(decoded), DesktopMessageError::kDirection));
            decoded.mutable_desktop_probe()->set_reset_input(false);
            require(rejected(input.accept(decoded), DesktopMessageError::kDirection));
            decoded.mutable_desktop_probe()->set_accepted_response_nonce(0);
            require(input.accept(decoded).has_value());
        }
        DesktopChannelValidator video({"session", "video", wire::DESKTOP_VIDEO, source, false});
        probe.set_channel_id("video");
        require(rejected(video.accept(probe), DesktopMessageError::kDirection));
    }
}
void verifyFrames() {
    DesktopChannelValidator video({"session", "video", wire::DESKTOP_VIDEO, ChannelSource::kAgent, true});
    auto config = envelope(2);
    config.set_generation(1);
    config.mutable_video_config()->set_width(16);
    config.mutable_video_config()->set_height(16);
    config.mutable_video_config()->set_codec("avc1.42C01E");
    auto frame = envelope(3);
    frame.set_generation(1);
    frame.set_frame_id(1);
    frame.mutable_video_frame()->set_data("payload");
    require(!frame.video_frame().has_target_frames_per_second() && !frame.video_frame().has_target_bitrate()); // Legacy Agent.
    require(rejected(video.accept(frame), DesktopMessageError::kFrameState));
    require(video.accept(config).has_value());
    require(rejected(video.accept(frame), DesktopMessageError::kFrameState));
    frame.mutable_video_frame()->set_key_frame(true);
    require(video.accept(frame).has_value());
    frame.set_sequence(4);
    frame.set_frame_id(2);
    require(rejected(video.accept(frame), DesktopMessageError::kFrameState));
    frame.mutable_video_frame()->set_timestamp_microseconds(33333);
    frame.mutable_video_frame()->set_target_frames_per_second(60);
    frame.mutable_video_frame()->set_target_bitrate(8000000);
    require(video.accept(frame).has_value());
    auto malformedRate = frame;
    malformedRate.set_sequence(5);
    malformedRate.set_frame_id(3);
    malformedRate.mutable_video_frame()->set_target_bitrate(63000);
    require(rejected(video.accept(malformedRate), DesktopMessageError::kMalformed));
    malformedRate = frame;
    malformedRate.set_sequence(5);
    malformedRate.mutable_video_frame()->clear_target_bitrate();
    require(rejected(video.accept(malformedRate), DesktopMessageError::kMalformed));
    config.set_sequence(5);
    config.set_generation(1);
    require(rejected(video.accept(config), DesktopMessageError::kFrameState));
    config.set_generation(2);
    require(video.accept(config).has_value());
    DesktopChannelValidator browser({"session", "video", wire::DESKTOP_VIDEO, ChannelSource::kBrowser, true});
    require(rejected(browser.accept(config), DesktopMessageError::kDirection));
}
void verifyContinuousFrames() {
    const auto configure = [](DesktopChannelValidator& validator, bool continuous) {
        auto config = envelope(2);
        config.set_generation(1);
        config.mutable_video_config()->set_width(128);
        config.mutable_video_config()->set_height(64);
        config.mutable_video_config()->set_codec("avc1.42C01E");
        config.mutable_video_config()->set_continuous_frames(continuous);
        require(validator.accept(config).has_value());
        auto frame = envelope(3);
        frame.set_generation(1);
        frame.set_frame_id(1);
        frame.mutable_video_frame()->set_key_frame(true);
        frame.mutable_video_frame()->set_data("frame");
        require(validator.accept(frame).has_value());
        return frame;
    };
    DesktopChannelValidator video({"session", "video", wire::DESKTOP_VIDEO, ChannelSource::kAgent, true});
    video.setContinuousFrames(true);
    auto repeat = configure(video, true);
    repeat.set_sequence(4);
    repeat.set_frame_id(2);
    repeat.set_base_frame_id(1);
    repeat.mutable_video_frame()->set_repeated(true);
    repeat.mutable_video_frame()->set_timestamp_microseconds(16667);
    require(video.accept(repeat).has_value());
    repeat.set_sequence(5);
    repeat.set_frame_id(3);
    repeat.set_base_frame_id(2);
    repeat.mutable_video_frame()->set_timestamp_microseconds(33333);
    require(rejected(video.accept(repeat), DesktopMessageError::kFrameState));
    repeat.set_base_frame_id(1);
    require(video.accept(repeat).has_value());
    repeat.set_sequence(6);
    repeat.set_frame_id(4);
    repeat.set_base_frame_id(0);
    repeat.mutable_video_frame()->set_repeated(false);
    repeat.mutable_video_frame()->set_timestamp_microseconds(50000);
    require(video.accept(repeat).has_value());
    DesktopChannelValidator nonContinuous({"session", "video", wire::DESKTOP_VIDEO, ChannelSource::kAgent, true});
    repeat = configure(nonContinuous, true);
    repeat.set_sequence(4);
    repeat.set_frame_id(2);
    repeat.set_base_frame_id(1);
    repeat.mutable_video_frame()->set_repeated(true);
    repeat.mutable_video_frame()->set_timestamp_microseconds(16667);
    require(rejected(nonContinuous.accept(repeat), DesktopMessageError::kFrameState));
    nonContinuous.setContinuousFrames(true);
    require(rejected(nonContinuous.accept(repeat), DesktopMessageError::kFrameState));
    auto nextConfig = envelope(4);
    nextConfig.set_generation(2);
    nextConfig.mutable_video_config()->set_width(128);
    nextConfig.mutable_video_config()->set_height(64);
    nextConfig.mutable_video_config()->set_codec("avc1.42C01E");
    nextConfig.mutable_video_config()->set_continuous_frames(true);
    require(nonContinuous.accept(nextConfig).has_value());
    auto nextKey = envelope(5);
    nextKey.set_generation(2);
    nextKey.set_frame_id(1);
    nextKey.mutable_video_frame()->set_key_frame(true);
    nextKey.mutable_video_frame()->set_data("key");
    nextKey.mutable_video_frame()->set_timestamp_microseconds(1000);
    require(nonContinuous.accept(nextKey).has_value());
    repeat.set_sequence(6);
    repeat.set_generation(2);
    repeat.set_frame_id(2);
    repeat.set_base_frame_id(1);
    require(nonContinuous.accept(repeat).has_value());
    nonContinuous.setContinuousFrames(false);
    repeat.set_sequence(7);
    repeat.set_frame_id(3);
    repeat.mutable_video_frame()->set_timestamp_microseconds(20000);
    require(nonContinuous.accept(repeat).has_value());
    nextConfig.set_sequence(8);
    nextConfig.set_generation(3);
    require(nonContinuous.accept(nextConfig).has_value());
    nextKey.set_sequence(9);
    nextKey.set_generation(3);
    require(nonContinuous.accept(nextKey).has_value());
    repeat.set_sequence(10);
    repeat.set_generation(3);
    repeat.set_frame_id(2);
    repeat.mutable_video_frame()->set_timestamp_microseconds(30000);
    require(rejected(nonContinuous.accept(repeat), DesktopMessageError::kFrameState));
}
template <typename Has, typename Set, typename Clear>
void checkDurationField(wire::Envelope& value, Has has, Set set, Clear clear) {
    clear();
    require(!has());
    for (auto duration : {0u, 60000000u, 60000001u, 0xffffffffu}) {
        set(duration);
        require(validateMessage(value).has_value() == (duration <= 60000000));
    }
    set(0);
    require(has());
    const auto encoded = encodeMessage(value);
    require(encoded.has_value());
    const auto decoded = decodeMessage(*encoded);
    require(decoded && decoded->SerializeAsString() == value.SerializeAsString());
    clear();
    const auto absent = encodeMessage(value);
    require(absent && decodeMessage(*absent)->SerializeAsString() == value.SerializeAsString());
}
void verifyTimingAndDiagnostics() {
    auto value = envelope(2, "video");
    value.set_generation(1);
    value.set_frame_id(1);
    value.mutable_video_frame()->set_key_frame(true);
    value.mutable_video_frame()->set_data("key");
    value.mutable_video_frame()->set_timestamp_microseconds(1000);
    auto* stage = value.mutable_video_frame()->mutable_stage_timing();
    checkDurationField(value, [&] { return stage->has_worker_queue_microseconds(); }, [&](std::uint32_t v) { stage->set_worker_queue_microseconds(v); }, [&] { stage->clear_worker_queue_microseconds(); });
    checkDurationField(value, [&] { return stage->has_acquire_wait_microseconds(); }, [&](std::uint32_t v) { stage->set_acquire_wait_microseconds(v); }, [&] { stage->clear_acquire_wait_microseconds(); });
    checkDurationField(value, [&] { return stage->has_source_age_microseconds(); }, [&](std::uint32_t v) { stage->set_source_age_microseconds(v); }, [&] { stage->clear_source_age_microseconds(); });
    checkDurationField(value, [&] { return stage->has_pacing_credit_wait_microseconds(); }, [&](std::uint32_t v) { stage->set_pacing_credit_wait_microseconds(v); }, [&] { stage->clear_pacing_credit_wait_microseconds(); });
    checkDurationField(value, [&] { return stage->has_gpu_sync_wait_microseconds(); }, [&](std::uint32_t v) { stage->set_gpu_sync_wait_microseconds(v); }, [&] { stage->clear_gpu_sync_wait_microseconds(); });
    checkDurationField(value, [&] { return stage->has_prepare_cpu_microseconds(); }, [&](std::uint32_t v) { stage->set_prepare_cpu_microseconds(v); }, [&] { stage->clear_prepare_cpu_microseconds(); });
    checkDurationField(value, [&] { return stage->has_video_encode_microseconds(); }, [&](std::uint32_t v) { stage->set_video_encode_microseconds(v); }, [&] { stage->clear_video_encode_microseconds(); });
    auto feedback = envelope(2, "input");
    feedback.mutable_quality_feedback()->set_displayed_generation(1);
    feedback.mutable_quality_feedback()->set_displayed_frame(1);
    auto* browser = feedback.mutable_quality_feedback()->mutable_browser_timing();
    checkDurationField(feedback, [&] { return browser->has_receive_queue_microseconds(); }, [&](std::uint32_t v) { browser->set_receive_queue_microseconds(v); }, [&] { browser->clear_receive_queue_microseconds(); });
    checkDurationField(feedback, [&] { return browser->has_decode_microseconds(); }, [&](std::uint32_t v) { browser->set_decode_microseconds(v); }, [&] { browser->clear_decode_microseconds(); });
    checkDurationField(feedback, [&] { return browser->has_canvas_submit_microseconds(); }, [&](std::uint32_t v) { browser->set_canvas_submit_microseconds(v); }, [&] { browser->clear_canvas_submit_microseconds(); });
    feedback.mutable_quality_feedback()->set_displayed_frame(0);
    require(!validateMessage(feedback));
    feedback.mutable_quality_feedback()->set_displayed_frame(1);
    feedback.mutable_quality_feedback()->set_displayed_generation(0);
    require(!validateMessage(feedback));
    feedback.mutable_quality_feedback()->clear_browser_timing();
    require(validateMessage(feedback).has_value());
    auto diagnostic = envelope(2, "input");
    auto* sample = diagnostic.mutable_desktop_pipeline_report()->add_samples();
    sample->set_generation(1);
    sample->set_frame_id(1);
    sample->set_source(wire::DesktopPipelineSample::DESKTOP_WORKER);
    checkDurationField(diagnostic, [&] { return sample->has_ipc_write_microseconds(); }, [&](std::uint32_t v) { sample->set_ipc_write_microseconds(v); }, [&] { sample->clear_ipc_write_microseconds(); });
    checkDurationField(diagnostic, [&] { return sample->has_send_queue_wait_microseconds(); }, [&](std::uint32_t v) { sample->set_send_queue_wait_microseconds(v); }, [&] { sample->clear_send_queue_wait_microseconds(); });
    checkDurationField(diagnostic, [&] { return sample->has_native_write_microseconds(); }, [&](std::uint32_t v) { sample->set_native_write_microseconds(v); }, [&] { sample->clear_native_write_microseconds(); });
    sample->set_source(static_cast<wire::DesktopPipelineSample::Source>(99));
    require(!validateMessage(diagnostic));
    sample->set_source(wire::DesktopPipelineSample::UNSPECIFIED);
    require(!validateMessage(diagnostic));
    sample->set_source(wire::DesktopPipelineSample::AGENT_RELAY);
    require(validateMessage(diagnostic).has_value());
    const auto valid = *sample;
    for (int index = 1; index < 32; ++index) {
        *diagnostic.mutable_desktop_pipeline_report()->add_samples() = valid;
    }
    require(validateMessage(diagnostic).has_value());
    *diagnostic.mutable_desktop_pipeline_report()->add_samples() = valid;
    require(!validateMessage(diagnostic));
    diagnostic = envelope(2, "input");
    diagnostic.mutable_desktop_pipeline_report()->set_dropped_samples(1);
    require(validateMessage(diagnostic).has_value());
    for (const auto source : {ChannelSource::kBrowser, ChannelSource::kAgent}) {
        for (const auto purpose : {wire::DESKTOP_INPUT, wire::DESKTOP_VIDEO}) {
            DesktopChannelValidator validator({"session", purpose == wire::DESKTOP_INPUT ? "input" : "video", purpose, source, false});
            auto report = diagnostic;
            report.set_channel_id(purpose == wire::DESKTOP_INPUT ? "input" : "video");
            const bool allowed = purpose == wire::DESKTOP_INPUT && source == ChannelSource::kAgent;
            const auto result = validator.accept(report);
            require(result.has_value() == allowed);
            if (!allowed) {
                require(result.error() == DesktopMessageError::kDirection);
            }
        }
    }
}
void verifyAudio() {
    DesktopChannelValidator viewer({"session", "input", wire::DESKTOP_INPUT, ChannelSource::kBrowser, false});
    DesktopChannelValidator writer({"session", "input", wire::DESKTOP_INPUT, ChannelSource::kBrowser, true});
    DesktopChannelValidator agent({"session", "input", wire::DESKTOP_INPUT, ChannelSource::kAgent, false});
    DesktopChannelValidator video({"session", "video", wire::DESKTOP_VIDEO, ChannelSource::kAgent, true});

    auto control = envelope(2, "input");
    control.mutable_audio_control()->set_enabled(true);
    require(viewer.accept(control).has_value());
    control.set_sequence(3);
    control.mutable_audio_control()->set_enabled(false);
    require(writer.accept(control).has_value());
    require(rejected(agent.accept(control), DesktopMessageError::kDirection));
    auto badControl = envelope(4, "input");
    badControl.set_generation(1);
    badControl.mutable_audio_control()->set_enabled(true);
    require(rejected(writer.accept(badControl), DesktopMessageError::kMalformed));

    auto config = envelope(2, "input");
    config.mutable_audio_config()->set_available(true);
    config.mutable_audio_config()->set_codec("opus");
    config.mutable_audio_config()->set_sample_rate(48000);
    config.mutable_audio_config()->set_channels(2);
    require(agent.accept(config).has_value());
    config.set_sequence(3);
    require(rejected(viewer.accept(config), DesktopMessageError::kDirection));
    config.set_channel_id("video");
    require(rejected(video.accept(config), DesktopMessageError::kDirection));

    auto unavailable = envelope(3, "input");
    unavailable.mutable_audio_config()->set_available(false);
    require(agent.accept(unavailable).has_value());
    unavailable.set_sequence(4);
    unavailable.mutable_audio_config()->set_codec("opus");
    require(rejected(agent.accept(unavailable), DesktopMessageError::kMalformed));

    auto badConfig = envelope(4, "input");
    badConfig.mutable_audio_config()->set_available(true);
    badConfig.mutable_audio_config()->set_codec("aac");
    badConfig.mutable_audio_config()->set_sample_rate(48000);
    badConfig.mutable_audio_config()->set_channels(2);
    require(rejected(agent.accept(badConfig), DesktopMessageError::kMalformed));

    auto audioFrame = envelope(4, "input");
    audioFrame.mutable_audio_frame()->set_data("opus-pkt");
    audioFrame.mutable_audio_frame()->set_timestamp_microseconds(20000);
    require(agent.accept(audioFrame).has_value());
    audioFrame.set_sequence(5);
    require(rejected(viewer.accept(audioFrame), DesktopMessageError::kDirection));
    audioFrame.mutable_audio_frame()->set_data(std::string(4097, 'a'));
    require(rejected(agent.accept(audioFrame), DesktopMessageError::kMalformed));
    audioFrame.mutable_audio_frame()->clear_data();
    require(rejected(agent.accept(audioFrame), DesktopMessageError::kMalformed));

    auto readyInput = envelope(1, "input");
    readyInput.mutable_channel_ready()->set_purpose(wire::DESKTOP_INPUT);
    readyInput.mutable_channel_ready()->set_desktop_audio(true);
    require(encodeMessage(readyInput).has_value());
    auto readyVideo = envelope(1, "video");
    readyVideo.mutable_channel_ready()->set_purpose(wire::DESKTOP_VIDEO);
    readyVideo.mutable_channel_ready()->set_desktop_audio(true);
    require(!encodeMessage(readyVideo).has_value());

    wire::Envelope badStart;
    badStart.set_protocol_version(kVersion);
    badStart.set_session_id("session");
    badStart.set_sequence(1);
    badStart.mutable_desktop_start()->set_windows_session_id(1);
    badStart.mutable_desktop_start()->set_audio_enabled(true);
    require(!encodeMessage(badStart).has_value());
}
} // namespace
int main() {
    try {
        verifyPermissions();
        verifySecureAttention();
        verifyProbe();
        verifyFrames();
        verifyContinuousFrames();
        verifyTimingAndDiagnostics();
        verifyAudio();
        std::cout << "Desktop channel binding, direction, read-only access, replay and frame continuity passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

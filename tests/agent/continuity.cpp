#include <chrono>
#include <iostream>
#include <limits>
#include <stdexcept>

#include "features/desktop/continuity.protocol.h"
#include "features/desktop/handoff.runtime.h"
#include "ultraterimal/protocol/desktop_ipc.protocol.h"

namespace {
using namespace ultraterimal;
void require(bool value, const char* reason) {
    if (!value) {
        throw std::runtime_error(reason);
    }
}
wire::Envelope configuration(std::uint64_t generation) {
    wire::Envelope message;
    message.set_generation(generation);
    message.mutable_video_config();
    return message;
}
wire::Envelope probe(std::uint32_t nonce, std::uint32_t accepted = 0) {
    wire::Envelope message;
    message.mutable_desktop_probe()->set_nonce(nonce);
    message.mutable_desktop_probe()->set_accepted_response_nonce(accepted);
    return message;
}
wire::Envelope feedback(std::uint64_t generation) {
    wire::Envelope message;
    message.mutable_quality_feedback()->set_displayed_generation(generation);
    message.mutable_quality_feedback()->set_displayed_frame(1);
    return message;
}
wire::Envelope key(std::uint64_t generation) {
    wire::Envelope message;
    message.set_generation(generation);
    message.mutable_input_event()->set_kind(wire::InputEvent::KEY);
    return message;
}
// Exercise the actual protocol validators for continuous_frames across IPC/native barriers.
class ContinuousLink {
  public:
    ContinuousLink()
        : workerOutput_({"negotiation", 1, false, protocol::DesktopPipeSource::kDesktop}),
          bridgeInput_({"negotiation", 1, false, protocol::DesktopPipeSource::kDesktop}),
          bridgeOutput_({"negotiation", 1, false, protocol::DesktopPipeSource::kService}),
          workerInput_({"negotiation", 1, false, protocol::DesktopPipeSource::kService}),
          nativeVideo_({"negotiation", "video", wire::DESKTOP_VIDEO, protocol::ChannelSource::kAgent, false}),
          browserVideo_({"negotiation", "video", wire::DESKTOP_VIDEO, protocol::ChannelSource::kAgent, false}),
          nativeInput_({"negotiation", "input", wire::DESKTOP_INPUT, protocol::ChannelSource::kBrowser, false}) {
        auto ready = packet(1, "");
        ready.mutable_desktop_ready();
        require(workerOutput_.accept(ready).has_value() && bridgeInput_.accept(ready).has_value(), "IPC readiness rejected");
        auto start = packet(1, "");
        start.mutable_desktop_start()->set_windows_session_id(1);
        start.mutable_desktop_start()->set_continuous_frames(true);
        require(bridgeOutput_.accept(start).has_value() && workerInput_.accept(start).has_value(), "IPC start rejected");
    }
    void setContinuous(bool enabled) {
        auto caps = packet(++inputSequence_, "input");
        caps.mutable_desktop_video_capabilities()->set_continuous_frames(enabled);
        require(nativeInput_.accept(caps).has_value() && bridgeOutput_.accept(caps).has_value() && workerInput_.accept(caps).has_value(), "Browser capabilities rejected");
        bridgeInput_.setContinuousFrames(enabled);
        workerOutput_.setContinuousFrames(enabled);
        nativeVideo_.setContinuousFrames(enabled);
        browserVideo_.setContinuousFrames(enabled);
    }
    void configure(std::uint64_t generation, bool continuous) {
        auto message = packet(++videoSequence_, "video");
        message.set_generation(generation);
        auto* config = message.mutable_video_config();
        config->set_codec("avc1.42E01F");
        config->set_width(256);
        config->set_height(128);
        config->set_continuous_frames(continuous);
        require(acceptVideo(message), "Video configuration failed across continuity link");
        generation_ = generation;
        frame_ = 0;
        frame(false);
    }
    bool frame(bool repeated) {
        auto message = packet(++videoSequence_, "video");
        message.set_generation(generation_);
        message.set_frame_id(++frame_);
        auto* body = message.mutable_video_frame();
        body->set_data("key");
        body->set_key_frame(!repeated);
        body->set_repeated(repeated);
        if (repeated) {
            message.set_base_frame_id(1);
        }
        body->set_timestamp_microseconds(frame_ * 1000);
        return acceptVideo(message);
    }

  private:
    static wire::Envelope packet(std::uint64_t sequence, const char* channel) {
        wire::Envelope message;
        message.set_protocol_version(protocol::kVersion);
        message.set_session_id("negotiation");
        message.set_channel_id(channel);
        message.set_sequence(sequence);
        return message;
    }
    bool acceptVideo(const wire::Envelope& message) {
        return workerOutput_.accept(message).has_value() && bridgeInput_.accept(message).has_value() && nativeVideo_.accept(message).has_value() && browserVideo_.accept(message).has_value();
    }
    protocol::DesktopPipeValidator workerOutput_, bridgeInput_, bridgeOutput_, workerInput_;
    protocol::DesktopChannelValidator nativeVideo_, browserVideo_, nativeInput_;
    std::uint64_t inputSequence_ = 1, videoSequence_ = 1, generation_ = 0, frame_ = 0;
};
void negotiation() {
    ContinuousLink link;
    link.configure(1, false);
    require(!link.frame(true), "Repeated frame accepted before continuous frames enabled");
    link.setContinuous(true);
    require(!link.frame(true), "Continuous frames activated without a new generation barrier");
    link.configure(2, true);
    require(link.frame(true), "Continuous frames failed to activate at next barrier");
    link.setContinuous(false);
    require(link.frame(true), "Continuous frames deactivated mid-generation");
    link.configure(3, true);
    require(!link.frame(true), "Disabled continuous frames persisted into next generation");
}
} // namespace
int main() {
    try {
        negotiation();
        agent::DesktopContinuity stream;
        stream.beginWorker();
        auto config = configuration(1);
        require(stream.outgoing(config) && config.generation() == 1, "Initial generation changed");
        auto input = key(1);
        require(stream.incoming(input), "Initial worker input was unnecessarily delayed");
        auto first = probe(1);
        require(stream.outgoing(first) && !first.desktop_probe().reset_input(), "Initial probe changed");
        auto response = probe(1);
        require(stream.incoming(response), "Probe acknowledgement rejected");
        auto second = probe(2, 1);
        require(stream.outgoing(second) && second.desktop_probe().accepted_response_nonce() == 1, "Accepted probe watermark lost");
        auto sameWorker = configuration(2);
        require(stream.outgoing(sameWorker) && sameWorker.generation() == 2, "Resolution generation changed");

        stream.beginWorker();
        auto oldInput = key(2);
        auto oldFeedback = feedback(2);
        auto oldProbe = probe(2);
        require(!stream.incoming(oldInput) && !stream.incoming(oldFeedback) && !stream.incoming(oldProbe), "Retired worker commands leaked");
        wire::Envelope audioControl;
        audioControl.mutable_audio_control()->set_enabled(true);
        require(stream.incoming(audioControl), "Audio control was blocked during worker handoff");
        config = configuration(1);
        require(stream.outgoing(config) && config.generation() == 3, "New worker reused old generation");
        first = probe(1);
        require(stream.outgoing(first) && first.desktop_probe().nonce() == 3 && first.desktop_probe().reset_input(), "New worker did not reset browser input");
        require(first.desktop_probe().accepted_response_nonce() == 1, "Browser's acknowledged nonce went backwards");
        auto newInput = key(3);
        require(!stream.incoming(newInput), "Input admitted before new binding");
        wire::Envelope report;
        auto* sample = report.mutable_desktop_pipeline_report()->add_samples();
        sample->set_generation(1);
        sample->set_frame_id(1);
        sample->set_source(wire::DesktopPipelineSample::DESKTOP_WORKER);
        sample->set_ipc_write_microseconds(123);
        require(stream.outgoing(report) && !report.generation() && report.desktop_pipeline_report().samples(0).generation() == 3 && report.desktop_pipeline_report().samples(0).ipc_write_microseconds() == 123, "Nested diagnostic generation not rebased");
        auto futureReport = wire::Envelope{};
        futureReport.mutable_desktop_pipeline_report()->add_samples()->set_generation(99);
        require(!stream.outgoing(futureReport), "Diagnostic invented a future generation");
        auto futureInput = key(101);
        require(!stream.incoming(futureInput) && !stream.incoming(newInput), "Diagnostic advanced generation or unlocked input");
        auto displayed = feedback(3);
        require(stream.incoming(displayed) && displayed.quality_feedback().displayed_generation() == 1, "Feedback not rebased");
        require(!stream.incoming(newInput), "Video feedback bypassed input reset barrier");
        response = probe(3);
        require(stream.incoming(response) && response.desktop_probe().nonce() == 1, "New probe response not rebased");
        require(stream.incoming(newInput) && newInput.generation() == 1, "New input binding not translated");
        require(!stream.incoming(oldInput), "Late previous-generation input admitted");
        auto duplicate = probe(3);
        require(stream.incoming(duplicate) && duplicate.desktop_probe().nonce() == 1, "Current-worker replay hidden from worker validation");
        second = probe(2, 1);
        require(stream.outgoing(second) && second.desktop_probe().nonce() == 4 && second.desktop_probe().accepted_response_nonce() == 3, "New acknowledgement not translated");
        auto resize = wire::Envelope{};
        resize.mutable_desktop_resize()->set_request_id(123);
        require(stream.incoming(resize), "Bound resize rejected");
        auto nextConfiguration = configuration(2);
        require(stream.outgoing(nextConfiguration) && nextConfiguration.generation() == 4, "Current worker generation advance failed");
        stream.beginWorker();
        require(!stream.incoming(resize), "Untagged old resize replayed during handoff");
        auto oldReport = wire::Envelope{};
        oldReport.mutable_desktop_pipeline_report()->add_samples()->set_generation(1);
        require(!stream.outgoing(oldReport), "Diagnostic without new worker configuration advanced continuity");

        agent::DesktopContinuity overflow;
        overflow.beginWorker();
        config = configuration(std::numeric_limits<std::uint64_t>::max());
        require(overflow.outgoing(config), "Maximum generation rejected prematurely");
        first = probe(std::numeric_limits<std::uint32_t>::max());
        require(overflow.outgoing(first), "Maximum nonce rejected prematurely");
        overflow.beginWorker();
        config = configuration(1);
        first = probe(1);
        require(!overflow.outgoing(config) && !overflow.outgoing(first), "Namespace wrapped on handoff");
        agent::DesktopHandoffState binding(1);
        require(binding.observe(UINT32_MAX), "Transient console disappearance was ignored");
        require(!binding.select(UINT32_MAX) && binding.changed(1), "Invalid selection erased pending transition");
        require(binding.select(1) && !binding.changed(1), "Notification from selection leaked into the new launch");
        require(!binding.replaceableExit(1, 1, false, std::nullopt), "Ordinary bootstrap failure retried without console change");
        require(binding.select(2) && binding.observe(1), "Rapid return to the user console was ignored");
        require(binding.replaceableExit(1, 1, false, std::nullopt), "Known pre-start cancellation treated as worker failure");
        require(!binding.replaceableExit(1, 1, true, std::nullopt), "Running worker crash was hidden as startup cancellation");
        require(!binding.replaceableExit(1, 1430522123, false, wire::DesktopFault::ENCODE_FAILED), "Independent worker failure was erased");
        require(binding.replaceableExit(1, 1430522123, true, wire::DesktopFault::IPC_FAILED), "Expected old-worker pipe teardown rejected");
        require(binding.select(1) && !binding.changed(1), "Second selection retained obsolete handoff state");
        require(binding.replaceableExit(1, agent::kWindowsSessionTerminationExitCode, true, std::nullopt), "OS session logoff termination was not replaceable on same session ID");
        agent::DesktopHandoffBudget budget;
        const auto start = agent::DesktopHandoffBudget::Clock::time_point{} + std::chrono::seconds(1);
        for (unsigned attempt = 0; attempt < 8; ++attempt) {
            require(budget.admit(start + std::chrono::seconds(attempt)), "Handoff budget too small");
        }
        require(!budget.admit(start + std::chrono::seconds(59)), "Flapping console exceeded handoff window budget");
        require(budget.admit(start + std::chrono::seconds(60)), "Handoff budget did not reset after window");
        std::cout << "Desktop continuity, stale-input barriers and finite handoff budget passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

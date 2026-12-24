#include <stdexcept>
#include <string>

#include "ultraterimal/protocol/native.protocol.h"
#include "ultraterimal/protocol/update.protocol.h"
int main() {
    using namespace ultraterimal;
    const auto require = [](bool condition) { if (!condition) { throw std::runtime_error("Update contract failed"); } };
    wire::AgentUpdate update;
    update.set_version("1.0.4");
    update.set_sha256(std::string(64, 'a'));
    update.set_size(100000);
    require(protocol::newerUpdate(update, "1.0.3"));
    require(!protocol::newerUpdate(update, "1.0.4"));
    require(!protocol::newerUpdate(update, "2.0.0"));
    for (auto version : {"", "1.2", "1.2.3.4", "-1.2.3", "01.2.3", "1.2.65536", "1.x.3"}) {
        require(!protocol::updateVersion(version));
    }
    update.set_size(protocol::kMaximumUpdateBytes + 1);
    require(!protocol::validUpdate(update));
    update.set_size(100000);
    update.set_sha256(std::string(64, 'g'));
    require(!protocol::validUpdate(update));
    update.set_sha256(std::string(64, 'a'));
    wire::AgentUpdateChunk chunk;
    chunk.set_offset(20);
    chunk.set_data("abc");
    require(protocol::validUpdateChunk(chunk, 20, 23));
    require(!protocol::validUpdateChunk(chunk, 19, 23));
    require(!protocol::validUpdateChunk(chunk, 20, 22));
    require(!protocol::validUpdateChunk(chunk, 20, 19));
    chunk.set_data(std::string(protocol::kUpdateChunkBytes + 1, 'a'));
    require(!protocol::validUpdateChunk(chunk, 20, 100000));
    const std::string operationId(64, 'b');
    wire::Envelope command;
    command.set_protocol_version(protocol::kVersion);
    command.set_sequence(1);
    *command.mutable_agent_update() = update;
    require(protocol::validUpdate(update));
    require(!protocol::encodeMessage(command));
    command.mutable_agent_update()->set_operation_id(operationId);
    const auto commandBytes = protocol::encodeMessage(command);
    require(commandBytes.has_value());
    const auto decodedCommand = protocol::decodeMessage(*commandBytes);
    require(decodedCommand && decodedCommand->agent_update().operation_id() == operationId);
    command.set_session_id("desktop");
    require(!protocol::encodeMessage(command));
    command.clear_session_id();
    command.mutable_agent_update()->clear_sha256();
    require(!protocol::encodeMessage(command));

    wire::Envelope result;
    result.set_protocol_version(protocol::kVersion);
    result.set_sequence(2);
    auto* outcome = result.mutable_agent_update_result();
    outcome->set_operation_id(operationId);
    require(!protocol::encodeMessage(result));
    outcome->set_status(static_cast<wire::AgentUpdateResult::Status>(99));
    require(!protocol::decodeMessage(result.SerializeAsString()));
    for (const auto status : {wire::AgentUpdateResult::STARTED, wire::AgentUpdateResult::BUSY, wire::AgentUpdateResult::FAILED, wire::AgentUpdateResult::COMPLETED}) {
        outcome->set_status(status);
        outcome->set_exit_code(0);
        const auto encoded = protocol::encodeMessage(result);
        require(encoded.has_value());
        const auto decoded = protocol::decodeMessage(*encoded);
        require(decoded && decoded->agent_update_result().operation_id() == operationId && decoded->agent_update_result().status() == status);
        outcome->set_exit_code(1);
        require(protocol::validateMessage(result).has_value() == (status == wire::AgentUpdateResult::FAILED));
        outcome->set_exit_code(3010);
        require(protocol::validateMessage(result).has_value() == (status == wire::AgentUpdateResult::COMPLETED || status == wire::AgentUpdateResult::FAILED));
    }
    outcome->set_status(wire::AgentUpdateResult::FAILED);
    outcome->set_exit_code(1603);
    const auto failure = protocol::decodeMessage(result.SerializeAsString());
    require(failure && failure->agent_update_result().exit_code() == 1603);
    result.set_channel_id("input");
    require(!protocol::encodeMessage(result));
    result.clear_channel_id();
    result.set_generation(1);
    require(!protocol::encodeMessage(result));
    result.clear_generation();

    wire::Envelope ack;
    ack.set_protocol_version(protocol::kVersion);
    ack.set_sequence(3);
    ack.mutable_agent_update_ack()->set_operation_id(operationId);
    const auto ackBytes = protocol::encodeMessage(ack);
    require(ackBytes.has_value());
    const auto decodedAck = protocol::decodeMessageForRelay(*ackBytes);
    require(decodedAck && decodedAck->message.agent_update_ack().operation_id() == operationId);
    ack.set_frame_id(1);
    require(!protocol::encodeMessage(ack));
    ack.clear_frame_id();
    *command.mutable_agent_update() = update;
    for (const auto& id : {std::string{}, std::string(63, 'a'), std::string(65, 'b'), std::string(64, 'C'), std::string(64, 'g')}) {
        command.mutable_agent_update()->set_operation_id(id);
        outcome->set_operation_id(id);
        ack.mutable_agent_update_ack()->set_operation_id(id);
        require(protocol::validUpdate(command.agent_update()) == id.empty());
        require(!protocol::decodeMessage(command.SerializeAsString()));
        require(!protocol::decodeMessage(result.SerializeAsString()));
        require(!protocol::decodeMessage(ack.SerializeAsString()));
    }
    wire::NativeConnect authentication;
    authentication.set_protocol_version(protocol::kVersion);
    authentication.set_purpose(wire::NativeConnect::AGENT_UPDATE);
    authentication.set_credential(std::string(64, 'a'));
    require(protocol::decodeNativeConnect(authentication.SerializeAsString()).has_value());
    authentication.clear_credential();
    require(!protocol::decodeNativeConnect(authentication.SerializeAsString()));
}

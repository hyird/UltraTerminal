#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <ruvia/json_value.h>
#include <ruvia/worker_pool.h>

#include "features/desktop/desktop.runtime.h"
#include "features/mcp/mcp.protocol.h"
#include "features/mcp/snapshot.runtime.h"
#include "modules/devices/device.types.h"
#include "modules/tokens/token.service.h"

namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

ruvia::task<void> snapshotPressure(ruvia::worker_ref worker) {
    using namespace ultraterimal;
    using namespace ultraterimal::server;
    auto budget = std::make_shared<DesktopBudget>(7);
    DesktopSnapshotHub hub(budget);
    std::vector<std::shared_ptr<DesktopSnapshotWaiter>> pending;
    for (int i = 0; i < 20; ++i) {
        pending.push_back(hub.create("target", worker));
    }
    const auto deliver = [&](std::size_t index, const char* device) {
        wire::DesktopSnapshotResult result;
        result.set_snapshot_id(pending[index]->snapshotId);
        result.set_success(true);
        result.set_png_data("abc");
        return hub.complete(device, std::move(result));
    };
    require(!deliver(19, "other") && deliver(19, "target") && !deliver(19, "target"), "Snapshot reply was claimed by the wrong device or accepted twice");
    require(deliver(0, "target"), "Missing overload reply");
    const auto busy = co_await pending.front()->result.receive();
    require(busy.has_value() && busy.value().error() == wire::DESKTOP_TOOL_ERROR_BUSY && busy.value().png_data().empty(), "Over-budget image queued or lost without a busy reply");
    pending.pop_back();
    require(deliver(1, "target"), "Snapshot cancellation stranded its budget");
    const auto recovered = co_await pending[1]->result.receive();
    require(recovered.has_value() && recovered.value().success() && recovered.value().png_data() == "abc", "Snapshot budget did not recover");
    hub.cancel(*pending[2]);
    require(!deliver(2, "target") && !(co_await pending[2]->result.receive()).has_value(), "Cancelled snapshot remained available");
}

void devicePages() {
    using namespace ultraterimal::server;
    const auto first = ruvia::parse_json<IdPageQuery>("{}");
    const auto next = ruvia::parse_json<IdPageQuery>(R"({"after":"d-allowed"})");
    require(first && !first->get<"after">() && next && next->get<"after">()->view() == "d-allowed", "MCP device cursor was not optional or lost its value");
    require(!ruvia::parse_json<IdPageQuery>(R"({"after":42})") && !ruvia::parse_json<IdPageQuery>(R"({"after":"d-\u0000"})"), "Invalid MCP cursor accepted");

    DeviceOnlineStates states;
    states["d-secret"].platform = "hidden-platform";
    require(mcpDevicePageJson({}, states) == R"({"devices":[]})", "Empty MCP page leaked status or a cursor");
    IdPage<DeviceInfo> page;
    auto& device = page.items.emplace_back();
    device.id = "d-allowed";
    device.name = "Lab \"A\"";
    page.nextCursor = device.id;
    auto& live = states[device.id];
    live.online = true;
    live.platform = "linux-x64";
    live.execCommandAvailable = true;
    const auto result = mcpDevicePageJson(page, states);
    auto parsed = ruvia::json_object::parse(result);
    require(parsed.has_value(), "MCP device page was not valid JSON");
    const auto cursor = parsed->get<ruvia::model_string>("next_cursor");
    require(cursor.value() && cursor.value()->view() == device.id, "MCP cursor did not reference the last visible device");
    require(result.find("d-secret") == std::string::npos && result.find("hidden-platform") == std::string::npos, "MCP output exposed unrelated device state");
    require(result.find(R"("platform":"linux-x64")") != std::string::npos && result.find(R"("exec_command":true)") != std::string::npos, "MCP device page dropped live platform or capabilities");
    page.nextCursor.reset();
    const auto last = mcpDevicePageJson(page, {});
    require(last.find("next_cursor") == std::string::npos && last.find(R"("online":false)") != std::string::npos, "Terminal MCP page must omit its cursor and reflect offline state");
}
} // namespace

int main() {
    using namespace ultraterimal::server;
    try {
        const auto initReq = parseMcpRequest(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
        require(initReq.has_value() && !initReq->isNotification && initReq->idJson == "1" && initReq->method == "initialize",
                "Valid MCP initialize failed to parse");

        const auto notifReq = parseMcpRequest(R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
        require(notifReq.has_value() && notifReq->isNotification && notifReq->method == "notifications/initialized",
                "Valid MCP notification failed to parse");

        require(!parseMcpRequest("not json"), "Invalid JSON accepted");
        require(!parseMcpRequest(R"({"jsonrpc":"1.0","id":1,"method":"ping"})"), "Wrong JSON-RPC version accepted");
        require(!parseMcpRequest(R"({"jsonrpc":"2.0","id":1,"method":"ping","params":123})"), "Non-object params accepted");

        const auto image = formatMcpToolImageAndTextResult("hi", "a\"b\nc");
        require(image == R"({"content":[{"type":"image","data":"aGk=","mimeType":"image/png"},{"type":"text","text":"a\"b\nc"}],"isError":false})",
                "MCP image data or metadata encoding mismatch");
        require(formatMcpToolImageAndTextResult(std::string_view("\0\xff\x01", 3), "{}").find(R"("data":"AP8B")") != std::string::npos,
                "MCP binary image data was truncated");

        const auto vkEnter = resolveVirtualKeyCode("Enter");
        const auto vkCtrl = resolveVirtualKeyCode("ctrl");
        const auto vkF12 = resolveVirtualKeyCode("F12");
        const auto vkA = resolveVirtualKeyCode("a");
        require(vkEnter && *vkEnter == 0x0d, "Enter key code mismatch");
        require(vkCtrl && *vkCtrl == 0xa2, "Ctrl key code mismatch");
        require(vkF12 && *vkF12 == 0x7b, "F12 key code mismatch");
        require(vkA && *vkA == 'A', "Letter key code mismatch");
        require(!resolveVirtualKeyCode("unknown_key_xyz"), "Unknown key accepted");

        McpTextPage slice(2, 2, 0);
        require(slice.append("line1\nli") && !slice.append("ne2\nline3\nline4\n") && slice.startLine() == 2 && slice.endLine() == 3 && slice.nextOffset() == 18 && slice.content() == "line2\nline3\n", "Line range across two frames lost its continuation");
        McpTextPage beyond(2, 0, 0);
        const std::string prefix(256 * 1024 - 1, 'a');
        require(beyond.append(prefix) && beyond.append("skipped\nlast") && beyond.totalLines() == 2 && beyond.content() == "last" && !beyond.nextOffset(), "A long prefix consumed the response budget");
        McpTextPage split(1, 0, 0);
        require(split.append(prefix) && split.append("\xe4") && !split.append("\xb8\xad\n") && split.content() == prefix && split.nextOffset() == prefix.size(), "UTF-8 continuation split a scalar");
        McpTextPage tail(1, 0, *split.nextOffset());
        require(tail.append(prefix) && tail.append("\xe4\xb8\xad\n") && tail.content() == "\xe4\xb8\xad\n" && tail.totalLines() == 1 && !tail.nextOffset(), "Byte continuation repeated or omitted data");
        McpTextPage exact(1, 0, 0);
        require(exact.append(prefix) && exact.append("\n") && !exact.nextOffset() && exact.endLine() == 1, "Exact fit produced a spurious empty page");

        const auto initJson = mcpInitializeResultJson();
        auto initParsed = ruvia::json_object::parse(initJson);
        require(initParsed.has_value(), "MCP initialize JSON is invalid");
        const auto initObj = std::move(*initParsed);
        const auto protoVer = initObj.get<ruvia::model_string>("protocolVersion");
        const auto instr = initObj.get<ruvia::model_string>("instructions");
        require(protoVer.status() == ruvia::unique_lookup_status::found && protoVer.value() && protoVer.value()->view() == "2025-03-26",
                "MCP initialize protocolVersion mismatch");
        require(instr.status() == ruvia::unique_lookup_status::found && instr.value() &&
                    instr.value()->view().find("devices_list") != std::string_view::npos &&
                    instr.value()->view().find("exec_command") != std::string_view::npos &&
                    instr.value()->view().find("desktop_screenshot") != std::string_view::npos &&
                    instr.value()->view().find("0..1000") != std::string_view::npos,
                "MCP initialize instructions missing required guidance");

        const auto tools = mcpToolsListJson();
        require(tools.find(R"("after":{"type":"string")") != std::string_view::npos && instr.value()->view().find("next_cursor") != std::string_view::npos, "MCP clients cannot discover device pagination");
        devicePages();
        ruvia::worker_pool pool({.loop_count_ = 1, .blocking_pool_ = nullptr});
        pool.start();
        const auto loop = pool.loop(0);
        auto task = loop.submit(snapshotPressure(loop.worker())).take_value();
        std::move(task).take_value();
        pool.join();
        require(tools.find("\"exec_command\"") != std::string_view::npos &&
                    tools.find("\"desktop_screenshot\"") != std::string_view::npos &&
                    tools.find("\"desktop_action\"") != std::string_view::npos,
                "Expected MCP tools missing");

        require(validApiTokenFormat("utm_" + std::string(64, 'a')), "Valid API token format rejected");
        require(!validApiTokenFormat("bad_" + std::string(64, 'a')), "Wrong token prefix accepted");
        require(!validApiTokenFormat("utm_short"), "Short API token accepted");
        require(validTokenScope("desktop:input") && !validTokenScope("admin:all"), "Token scope allowlist failed");

        std::cout << "MCP JSON-RPC, encoding, key resolution and token format checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

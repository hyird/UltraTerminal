#include "features/mcp/mcp.controller.h"

#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <ruvia/json_codec.h>
#include <ruvia/model_json.h>

#include "common/http.h"
#include "features/mcp/mcp.protocol.h"
#include "features/mcp/mcp.runtime.h"
#include "modules/tokens/token.types.h"

namespace ultraterimal::server {
namespace {
RUVIA_MODEL(ToolCallParams,
            RUVIA_REQUIRED_FIELD(name, ruvia::model_string, RUVIA_NOT_EMPTY("tool name required"), RUVIA_MAX_BYTES(128, "tool name too long")),
            RUVIA_OPTIONAL_FIELD(arguments, ruvia::json_object));

ruvia::http_response mcpJsonResponse(ruvia::context& context, std::string payload) {
    context.response_overrides().header("Cache-Control", "no-store");
    return context.json_raw(std::move(payload));
}
} // namespace

ruvia::task<ruvia::http_response> McpController::get(ruvia::context& context) {
    context.response_overrides().header("Allow", "POST");
    context.response_overrides().header("Cache-Control", "no-store");
    co_return context.error_response({.status_ = ruvia::http_status::method_not_allowed, .code_ = "method_not_allowed", .message_ = "Use POST for MCP requests"});
}

ruvia::task<ruvia::http_response> McpController::post(ruvia::context& context) {
    const auto& token = context.state().get<AuthenticatedToken>();
    const auto body = co_await context.read_body_text_view({.stop_token_ = context.stop_token()});
    const auto parsed = parseMcpRequest(body);
    if (!parsed) {
        co_return mcpJsonResponse(context, formatJsonRpcError(parsed.error().idJson, parsed.error().code, parsed.error().message));
    }
    const auto& req = *parsed;

    if (req.isNotification) {
        context.response_overrides().header("Cache-Control", "no-store");
        co_return context.response_body({.status_ = ruvia::http_status::accepted});
    }

    if (req.method == "initialize") {
        co_return mcpJsonResponse(context, formatJsonRpcResult(req.idJson, mcpInitializeResultJson()));
    }

    if (req.method == "ping") {
        co_return mcpJsonResponse(context, formatJsonRpcResult(req.idJson, "{}"));
    }

    if (req.method == "tools/list") {
        co_return mcpJsonResponse(context, formatJsonRpcResult(req.idJson, mcpToolsListJson()));
    }

    if (req.method == "tools/call") {
        if (!req.hasParams) {
            co_return mcpJsonResponse(context, formatJsonRpcError(req.idJson, -32602, "Missing params for tools/call"));
        }
        auto paramsParsed = ruvia::parse_json<ToolCallParams>(req.paramsJson, {.reject_unknown_fields_ = false});
        if (!paramsParsed.has_value()) {
            co_return mcpJsonResponse(context, formatJsonRpcError(req.idJson, -32602, "Invalid tools/call params"));
        }
        const auto& params = *paramsParsed;
        const std::string toolName = textValue(params.get<"name">());
        const auto& arguments = params.get<"arguments">();
        const std::string_view argsJson = arguments ? arguments->view() : "{}";

        std::string toolResult;
        if (toolName == "devices_list") {
            toolResult = co_await runToolDevicesList(context, token, argsJson);
        } else if (toolName == "exec_command") {
            toolResult = co_await runToolExecCommand(context, token, argsJson);
        } else if (toolName == "file_list") {
            toolResult = co_await runToolFileList(context, token, argsJson);
        } else if (toolName == "file_stat") {
            toolResult = co_await runToolFileStat(context, token, argsJson);
        } else if (toolName == "file_read") {
            toolResult = co_await runToolFileRead(context, token, argsJson);
        } else if (toolName == "file_write") {
            toolResult = co_await runToolFileWrite(context, token, argsJson);
        } else if (toolName == "desktop_screenshot") {
            toolResult = co_await runToolDesktopScreenshot(context, token, argsJson);
        } else if (toolName == "desktop_action") {
            toolResult = co_await runToolDesktopAction(context, token, argsJson);
        } else {
            co_return mcpJsonResponse(context, formatJsonRpcError(req.idJson, -32602, "Unknown tool: " + toolName));
        }

        co_return mcpJsonResponse(context, formatJsonRpcResult(req.idJson, toolResult));
    }

    co_return mcpJsonResponse(context, formatJsonRpcError(req.idJson, -32601, "Method not found: " + req.method));
}
} // namespace ultraterimal::server

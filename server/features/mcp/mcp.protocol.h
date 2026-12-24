#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <tl/expected.hpp>

#include "common/page.types.h"
#include "features/control/control.types.h"

namespace ultraterimal::server {
struct DeviceInfo;
struct McpRequest {
    bool isNotification = false;
    std::string idJson;
    std::string method;
    bool hasParams = false;
    std::string paramsJson;
};

struct McpParseError {
    int code = -32600;
    std::string idJson = "null";
    std::string message;
};

// Skip an arbitrary prefix without buffering it. A byte cursor can resume even
// a single line larger than the response budget, on a UTF-8 character boundary.
class McpTextPage {
  public:
    McpTextPage(std::uint64_t offsetLine, std::uint64_t limitLines, std::uint64_t offsetBytes)
        : startLine_(offsetLine), limitLines_(limitLines), offsetBytes_(offsetBytes) {}
    [[nodiscard]] bool append(std::string_view chunk);
    std::string_view content() const { return content_; }
    std::uint64_t startLine() const { return startLine_; }
    std::uint64_t endLine() const { return content_.empty() ? 0 : line_ - content_.ends_with('\n'); }
    std::uint64_t totalLines() const { return line_ - atLineStart_; }
    std::uint64_t bytesRead() const { return position_; }
    std::optional<std::uint64_t> nextOffset() const { return nextOffset_; }

  private:
    std::uint64_t startLine_;
    const std::uint64_t limitLines_;
    const std::uint64_t offsetBytes_;
    std::uint64_t position_ = 0;
    std::uint64_t line_ = 1;
    bool atLineStart_ = true;
    std::optional<std::uint64_t> nextOffset_;
    std::string content_;
};

tl::expected<McpRequest, McpParseError> parseMcpRequest(std::string_view body);
std::string formatJsonRpcResult(std::string_view idJson, std::string_view resultJson);
std::string formatJsonRpcError(std::string_view idJson, int code, std::string_view message);
std::string formatMcpToolTextResult(std::string_view text, bool isError = false);
std::string formatMcpToolImageAndTextResult(std::string_view png, std::string_view metadataText);
std::string_view mcpInitializeResultJson();
std::string_view mcpToolsListJson();
std::string mcpDevicePageJson(const IdPage<DeviceInfo>& page, const DeviceOnlineStates& states);
std::optional<std::uint32_t> resolveVirtualKeyCode(std::string_view name);
} // namespace ultraterimal::server

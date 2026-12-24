#pragma once
#include <string>
#include <string_view>

#include <ruvia/context.h>
#include <ruvia/task.h>

#include "modules/tokens/token.types.h"

namespace ultraterimal::server {
ruvia::task<std::string> runToolDevicesList(ruvia::context& context, const AuthenticatedToken& token, std::string_view argsJson);
ruvia::task<std::string> runToolExecCommand(ruvia::context& context, const AuthenticatedToken& token, std::string_view argsJson);
ruvia::task<std::string> runToolFileList(ruvia::context& context, const AuthenticatedToken& token, std::string_view argsJson);
ruvia::task<std::string> runToolFileStat(ruvia::context& context, const AuthenticatedToken& token, std::string_view argsJson);
ruvia::task<std::string> runToolFileRead(ruvia::context& context, const AuthenticatedToken& token, std::string_view argsJson);
ruvia::task<std::string> runToolFileWrite(ruvia::context& context, const AuthenticatedToken& token, std::string_view argsJson);
ruvia::task<std::string> runToolDesktopScreenshot(ruvia::context& context, const AuthenticatedToken& token, std::string_view argsJson);
ruvia::task<std::string> runToolDesktopAction(ruvia::context& context, const AuthenticatedToken& token, std::string_view argsJson);
} // namespace ultraterimal::server

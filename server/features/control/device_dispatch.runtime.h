#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <ruvia/stop_token.h>
#include <ruvia/task.h>
#include <ruvia/worker_ref.h>

#include "common/dispatch.types.h"
#include "control.types.h"
#include "ultraterimal/protocol/message.protocol.h"

namespace ultraterimal::server {
struct ServerRuntime;
ruvia::task<DispatchResult<DeviceOnlineState>> queryDeviceOnlineState(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId);
ruvia::task<DispatchResult<DeviceOnlineStates>> queryDeviceOnlineStates(const ruvia::worker_ref& caller, ServerRuntime& local, const std::vector<std::string>& deviceIds);
void closeDeviceControl(ServerRuntime& local, const std::string& deviceId);
void sendDeviceSessionClose(ServerRuntime& local, const std::string& deviceId, const std::string& sessionId, std::string reason);
ruvia::task<DispatchResult<void>> dispatchDeviceUpdate(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::AgentUpdate update);
ruvia::task<DispatchResult<wire::WindowsLoginResult>> requestDeviceWindowsLogin(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::WindowsLoginRequest request);
ruvia::task<DispatchResult<wire::FileListResult>> requestDeviceFileList(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::FileListRequest request);
ruvia::task<DispatchResult<wire::FileStatResult>> requestDeviceFileStat(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::FileStatRequest request);
ruvia::task<DispatchResult<void>> dispatchDeviceFileTransfer(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::FileTransferStart request, ruvia::stop_token stop);
ruvia::task<DispatchResult<wire::ExecCommandResult>> requestDeviceExecCommand(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::ExecCommandRequest request);
ruvia::task<DispatchResult<wire::DesktopActionResult>> requestDeviceDesktopAction(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::DesktopActionRequest request);
ruvia::task<DispatchResult<void>> dispatchDeviceDesktopSnapshot(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::DesktopSnapshotStart request);
ruvia::task<DispatchResult<DeviceRestartCapability>> queryDeviceRestartCapability(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId);
ruvia::task<DispatchResult<void>> enqueueDeviceRestart(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::WindowsRestartRequest request);
ruvia::task<DispatchResult<DeviceSessionCapabilities>> queryDeviceSessionCapabilities(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::SessionKind kind, std::uint32_t inputContract);
ruvia::task<DispatchResult<void>> dispatchSessionOpen(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::Envelope openCommand, std::vector<std::string> preemptedSessions);
} // namespace ultraterimal::server

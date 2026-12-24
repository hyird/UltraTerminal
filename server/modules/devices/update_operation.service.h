#pragma once

#include <string>
#include <tl/expected.hpp>

#include <ruvia/db_executor.h>
#include <ruvia/task.h>

#include "device.types.h"
#include "ultraterimal/protocol/update.protocol.h"

namespace ultraterimal::server {
struct UpdateOperation {
    std::string id;
    bool created;
};
enum class UpdateError { kForbidden,
                         kBusy };
enum class UpdateReceipt { kRejected,
                           kProgress,
                           kAcknowledge };

class UpdateOperationService {
  public:
    ruvia::task<tl::expected<UpdateOperation, UpdateError>> request(ruvia::db_executor db, const std::string& userId, const std::string& deviceId, const wire::AgentUpdate& release) const;
    ruvia::task<void> rejectDispatch(ruvia::db_executor db, const std::string& operationId) const;
    ruvia::task<UpdateReceipt> record(ruvia::db_executor db, const DeviceIdentity& device, const std::string& agentVersion, const wire::AgentUpdateResult& result) const;
};
} // namespace ultraterimal::server

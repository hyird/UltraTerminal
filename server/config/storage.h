#pragma once
#include <string>
#include <string_view>

#include <ruvia/db_executor.h>
#include <ruvia/task.h>

#include "config/database.config.h"

namespace ultraterimal::server {
void migrateDatabase(const DatabaseConfig& settings);
ruvia::task<bool> acquireGatewayLease(ruvia::db_executor db, std::string_view ownerId);
ruvia::task<bool> recoverGatewayState(ruvia::db_executor db, std::string_view ownerId);
ruvia::task<bool> renewGatewayLease(ruvia::db_executor db, const std::string& ownerId);
ruvia::task<void> releaseGatewayLease(ruvia::db_executor db, const std::string& ownerId);
ruvia::task<void> pruneExpiredHistory(ruvia::db_executor db);
} // namespace ultraterimal::server

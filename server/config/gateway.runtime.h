#pragma once
#include <atomic>
#include <mutex>
#include <optional>
#include <string>

#include <ruvia/db_client.h>
#include <ruvia/stop_token.h>
#include <ruvia/task.h>
#include <ruvia/worker_pool.h>

#include "config/database.config.h"
#include "config/gateway_lease.h"

namespace ultraterimal::server {
class GatewayRuntime {
  public:
    explicit GatewayRuntime(const DatabaseConfig& database);
    ~GatewayRuntime();
    GatewayRuntime(const GatewayRuntime&) = delete;
    GatewayRuntime& operator=(const GatewayRuntime&) = delete;
    GatewayLease::Time requireLease() const;
    void stop() noexcept;
    bool failed() const noexcept { return failed_.load(); }

  private:
    ruvia::task<void> acquire();
    ruvia::task<void> recover();
    ruvia::task<void> renew();
    ruvia::task<void> watchdog();
    ruvia::task<void> heartbeat();
    ruvia::task<void> supervise(ruvia::task<void> task);
    ruvia::task<void> maintain();
    ruvia::task<void> release();
    void loseLease();

    const std::string ownerId_;
    mutable std::mutex mutex_;
    std::optional<GatewayLease> lease_;
    std::atomic<bool> failed_{false};
    ruvia::stop_source stop_;
    ruvia::worker_pool pool_{{.loop_count_ = 3, .queue_capacity_ = 64}};
    ruvia::db_client leaseClient_;
    ruvia::db_client maintenanceClient_;
    std::optional<ruvia::root_task<void>> watchdog_, heartbeat_, maintenance_;
    bool stopped_ = false;
};
} // namespace ultraterimal::server

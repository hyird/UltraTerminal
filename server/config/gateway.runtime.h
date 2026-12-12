#pragma once
#include <atomic>
#include <optional>
#include <string>

#include <ruvia/db_executor.h>
#include <ruvia/event_loop.h>
#include <ruvia/stop_token.h>
#include <ruvia/task.h>

#include "config/database.config.h"

namespace ultraterimal::server {
class GatewayRuntime {
  public:
    explicit GatewayRuntime(const DatabaseConfig& database);
    ~GatewayRuntime();
    void start();
    void stop();
    bool failed() const;

  private:
    ruvia::task<void> initialize();
    ruvia::task<void> watch(ruvia::stop_token stopToken);
    ruvia::task<void> shutdown(bool acquired);

    std::string ownerId_;
    ruvia::event_loop_pool pool_{{.loop_count_ = 1, .queue_capacity_ = 64}};
    ruvia::db_client client_;
    std::atomic<bool> failed_{false};
    ruvia::stop_source stop_;
    std::optional<ruvia::root_task<void>> watcher_;
    bool started_ = false;
    bool stopped_ = false;
};
} // namespace ultraterimal::server

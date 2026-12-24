#include "gateway.runtime.h"

#include <chrono>
#include <exception>
#include <stdexcept>
#include <utility>

#include <ruvia/app.h>
#include <ruvia/worker_timer.h>

#include "common/log.h"
#include "config/storage.h"
#include "modules/identity/identity.service.h"

namespace ultraterimal::server {
namespace {
constexpr std::size_t kLeaseWorker = 0;
constexpr std::size_t kWatchdogWorker = 1;
constexpr std::size_t kMaintenanceWorker = 2;

ruvia::db_config leaseConfig(const DatabaseConfig& database) {
    auto config = toRuviaDbConfig(database, 1);
    config.connect_timeout_ = GatewayLease::kSqlTimeout;
    config.read_timeout_ = GatewayLease::kSqlTimeout;
    config.write_timeout_ = GatewayLease::kSqlTimeout;
    config.command_timeout_ = GatewayLease::kSqlTimeout;
    config.acquire_timeout_ = GatewayLease::kSqlTimeout;
    config.transaction_timeout_ = GatewayLease::kSqlTimeout;
    return config;
}

ruvia::root_task<void> submit(ruvia::event_loop_ref loop, ruvia::task<void> task) {
    auto submitted = loop.submit(std::move(task));
    if (!submitted.accepted()) {
        throw std::runtime_error("Cannot submit gateway lifecycle task");
    }
    return std::move(submitted).take_value();
}
} // namespace

GatewayRuntime::GatewayRuntime(const DatabaseConfig& database)
    : ownerId_(randomToken()),
      leaseClient_(pool_.loop(kLeaseWorker), leaseConfig(database)),
      maintenanceClient_(pool_.loop(kMaintenanceWorker), toRuviaDbConfig(database, 1)) {
    pool_.start();
    try {
        submit(pool_.loop(kLeaseWorker), acquire()).take_value();
        watchdog_.emplace(submit(pool_.loop(kWatchdogWorker), supervise(watchdog())));
        // Recovery holds the lease row. Bound it by the first grant and
        // confirm ownership again before starting either admission path.
        submit(pool_.loop(kMaintenanceWorker), recover()).take_value();
        submit(pool_.loop(kLeaseWorker), renew()).take_value();
        heartbeat_.emplace(submit(pool_.loop(kLeaseWorker), supervise(heartbeat())));
        maintenance_.emplace(submit(pool_.loop(kMaintenanceWorker), maintain()));
        requireLease();
    } catch (...) {
        stop();
        throw;
    }
}
GatewayRuntime::~GatewayRuntime() { stop(); }

ruvia::task<void> GatewayRuntime::acquire() {
    co_await leaseClient_.connect();
    const auto dispatched = GatewayLease::Clock::now();
    if (!(co_await acquireGatewayLease(leaseClient_.executor(), ownerId_))) {
        throw std::runtime_error("A gateway already owns this database");
    }
    lease_.emplace(dispatched);
    requireLease();
}
GatewayLease::Time GatewayRuntime::requireLease() const {
    std::lock_guard lock(mutex_);
    const auto deadline = lease_->deadline(GatewayLease::Clock::now());
    if (!deadline) {
        throw std::runtime_error("Gateway database lease expired");
    }
    return *deadline;
}
ruvia::task<void> GatewayRuntime::recover() {
    const ruvia::operation_options options{.timeout_ = ruvia::operation_timeout(requireLease()), .stop_token_ = stop_.token()};
    co_await maintenanceClient_.connect(options);
    if (!(co_await recoverGatewayState(maintenanceClient_.executor().with_options(options), ownerId_))) {
        throw std::runtime_error("Gateway database lease lost during recovery");
    }
}
ruvia::task<void> GatewayRuntime::renew() {
    const auto dispatched = GatewayLease::Clock::now();
    const auto db = leaseClient_.executor().with_options({.timeout_ = ruvia::operation_timeout(requireLease()), .stop_token_ = stop_.token()});
    const bool matched = co_await renewGatewayLease(db, ownerId_);
    std::lock_guard lock(mutex_);
    if (!lease_->confirm(dispatched, GatewayLease::Clock::now(), matched)) {
        throw std::runtime_error("Gateway database lease lost during renewal");
    }
}
ruvia::task<void> GatewayRuntime::watchdog() {
    // This worker never runs SQL. A timely renewal advances the deadline;
    // waking at the previous deadline simply observes the new one.
    const auto loop = pool_.loop(kWatchdogWorker);
    const auto token = stop_.token();
    while (!token.stop_requested()) {
        if (co_await ruvia::sleep_until(loop.worker(), requireLease(), token) != ruvia::sleep_status::elapsed) {
            break;
        }
    }
}
ruvia::task<void> GatewayRuntime::heartbeat() {
    const auto token = stop_.token();
    while (co_await ruvia::sleep_for(leaseClient_.worker(), GatewayLease::kRenewInterval, token) == ruvia::sleep_status::elapsed) {
        co_await renew();
    }
}
ruvia::task<void> GatewayRuntime::supervise(ruvia::task<void> task) {
    try {
        co_await std::move(task);
    } catch (...) {
        if (!stop_.stop_requested()) {
            loseLease();
            throw;
        }
        co_return;
    }
    // An unexpected worker/timer shutdown is just as fatal as a SQL error.
    if (!stop_.stop_requested()) {
        loseLease();
    }
}
void GatewayRuntime::loseLease() {
    {
        std::lock_guard lock(mutex_);
        lease_->revoke();
    }
    if (!failed_.exchange(true)) {
        // Ruvia retains a stop requested before run() and cancels startup
        // if a hook or worker initialization is still in progress.
        ruvia::app().request_stop();
        (void)stop_.request_stop();
    }
}
ruvia::task<void> GatewayRuntime::maintain() {
    const auto token = stop_.token();
    const auto db = maintenanceClient_.executor().with_options({.stop_token_ = token});
    do {
        try {
            co_await pruneExpiredHistory(db);
        } catch (const std::exception&) {
            if (!token.stop_requested()) {
                log::warn("Gateway history pruning failed");
            }
        }
    } while (co_await ruvia::sleep_for(db.worker(), std::chrono::hours(1), token) == ruvia::sleep_status::elapsed);
}
ruvia::task<void> GatewayRuntime::release() {
    co_await releaseGatewayLease(leaseClient_.executor(), ownerId_);
}
void GatewayRuntime::stop() noexcept {
    if (std::exchange(stopped_, true)) {
        return;
    }
    (void)stop_.request_stop();
    // Observe every accepted root even if an earlier operation failed.
    // No release error may skip client shutdown or escape the destructor.
    const auto finish = [this](auto&& operation) {
        try {
            operation();
        } catch (...) {
            failed_ = true;
        }
    };
    for (auto* root : {&watchdog_, &heartbeat_, &maintenance_}) {
        if (*root) {
            finish([root] { std::move(**root).take_value(); });
        }
    }
    if (lease_) {
        {
            std::lock_guard lock(mutex_);
            lease_->revoke();
        }
        finish([this] { submit(pool_.loop(kLeaseWorker), release()).take_value(); });
    }
    const auto shutdown = [this](std::size_t worker, ruvia::db_client& client) {
        try {
            submit(pool_.loop(worker), client.shutdown()).take_value();
        } catch (...) {
            failed_ = true;
            client.request_stop();
        }
    };
    shutdown(kLeaseWorker, leaseClient_);
    shutdown(kMaintenanceWorker, maintenanceClient_);
    finish([this] { pool_.join(); });
}
} // namespace ultraterimal::server

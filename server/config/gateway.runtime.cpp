#include "gateway.runtime.h"

#include <chrono>
#include <exception>
#include <stdexcept>
#include <utility>

#include <ruvia/app.h>
#include <ruvia/worker_timer.h>

#include "config/storage.h"
#include "modules/devices/device.service.h"
#include "modules/identity/identity.service.h"
#include "modules/sessions/session.service.h"

namespace ultraterimal::server {
GatewayRuntime::GatewayRuntime(const DatabaseConfig& database) : ownerId_(randomToken()), client_(pool_.loop(0), toRuviaDbConfig(database, 1)) {
    pool_.start();
    auto submitted = pool_.loop(0).submit(initialize());
    if (!submitted.accepted()) {
        throw std::runtime_error("Cannot initialize gateway database lease");
    }
    std::move(submitted).take_value().take_value();
}
GatewayRuntime::~GatewayRuntime() { stop(); }
ruvia::task<void> GatewayRuntime::initialize() {
    bool acquired = false;
    std::exception_ptr failure;
    try {
        co_await client_.connect();
        const auto db = client_.executor();
        acquired = co_await acquireGatewayLease(db, ownerId_);
        if (!acquired) {
            throw std::runtime_error("A gateway already owns this database");
        }
        co_await SessionService().recoverAfterRestart(db);
        co_await DeviceService().recoverRestarts(db);
        co_await pruneExpiredHistory(db);
    } catch (...) {
        failure = std::current_exception();
    }
    if (failure) {
        co_await shutdown(acquired);
        std::rethrow_exception(failure);
    }
}
void GatewayRuntime::start() {
    if (started_) {
        throw std::logic_error("Gateway lease watcher already started");
    }
    started_ = true;
    auto submitted = pool_.loop(0).submit(watch(stop_.token()));
    if (!submitted.accepted()) {
        throw std::runtime_error("Cannot watch gateway database lease");
    }
    watcher_.emplace(std::move(submitted).take_value());
}
ruvia::task<void> GatewayRuntime::watch(ruvia::stop_token stopToken) {
    const auto db = client_.executor();
    auto nextPrune = std::chrono::steady_clock::now() + std::chrono::hours(1);
    int consecutiveFailures = 0;
    while (co_await ruvia::sleep_for(db.worker(), std::chrono::seconds(2), stopToken) == ruvia::sleep_status::elapsed) {
        if (co_await renewGatewayLease(db, ownerId_)) {
            consecutiveFailures = 0;
        } else if (++consecutiveFailures >= 3) {
            failed_ = true;
            ruvia::app().request_stop();
            break;
        }
        if (std::chrono::steady_clock::now() >= nextPrune) {
            co_await pruneExpiredHistory(db);
            nextPrune = std::chrono::steady_clock::now() + std::chrono::hours(1);
        }
    }
}
ruvia::task<void> GatewayRuntime::shutdown(bool acquired) {
    if (acquired) {
        co_await releaseGatewayLease(client_.executor(), ownerId_);
    }
    co_await client_.shutdown();
}
void GatewayRuntime::stop() {
    if (stopped_) {
        return;
    }
    stopped_ = true;
    (void)stop_.request_stop();
    if (watcher_) {
        try {
            std::move(*watcher_).take_value();
        } catch (...) {
        }
        watcher_.reset();
    }
    auto submitted = pool_.loop(0).submit(shutdown(true));
    if (submitted.accepted()) {
        try {
            std::move(submitted).take_value().take_value();
        } catch (...) {
        }
    }
    pool_.join();
}
bool GatewayRuntime::failed() const { return failed_.load(); }
} // namespace ultraterimal::server

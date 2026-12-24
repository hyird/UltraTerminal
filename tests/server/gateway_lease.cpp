#include "config/gateway_lease.h"

#include <chrono>
#include <iostream>
#include <stdexcept>

namespace {
using ultraterimal::server::GatewayLease;
using namespace std::chrono_literals;

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void startupAndStalledRenewal() {
    const auto dispatch = GatewayLease::Time{};
    GatewayLease lease(dispatch);
    const auto cutoff = dispatch + GatewayLease::kLocalBudget;
    require(lease.deadline(dispatch + 1s) == cutoff, "Acquisition latency must consume the startup budget");
    require(cutoff < dispatch + GatewayLease::kDatabaseLifetime, "Local service must stop before another gateway can acquire");
    require(!lease.deadline(cutoff), "Startup or a stalled renewal must expire without any SQL completion");
    require(!lease.confirm(cutoff - 1s, cutoff + 1ms, true), "A delayed result must not reopen an expired gateway");
}

void renewalRacingTheWatchdog() {
    const auto start = GatewayLease::Time{};
    const auto originalCutoff = start + GatewayLease::kLocalBudget;
    const auto dispatch = start + GatewayLease::kRenewInterval;
    GatewayLease lease(start);
    require(lease.confirm(dispatch, dispatch + 1s, true), "A timely renewal must keep ownership");
    const auto nextCutoff = dispatch + GatewayLease::kLocalBudget;
    require(lease.deadline(originalCutoff) == nextCutoff, "A timer armed before renewal must respect the new dispatch-based deadline");
    require(!lease.confirm(nextCutoff - 1s, nextCutoff, true), "At the cutoff, renewal must lose even if it runs before the watchdog");
    require(!lease.deadline(nextCutoff + 1ms), "Expired ownership must remain unavailable");
}

void explicitLoss() {
    const auto start = GatewayLease::Time{};
    GatewayLease lease(start);
    require(!lease.confirm(start + 1s, start + 2s, false), "A rejected owner must stop at once");
    require(!lease.deadline(start + 2s), "Readiness must fail before the old deadline on rejection");
    require(!lease.confirm(start + 2s, start + 3s, true), "A stale success cannot reverse explicit loss");
    GatewayLease replacement(start + 3s);
    require(replacement.deadline(start + 3s).has_value(), "A fresh acquisition has its own deadline");
}
} // namespace

int main() {
    try {
        startupAndStalledRenewal();
        renewalRacingTheWatchdog();
        explicitLoss();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

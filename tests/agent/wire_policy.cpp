#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>

#include "features/connection/wire_policy.transport.h"

namespace {
using ultraterimal::agent::ConnectionConfig;
using ultraterimal::agent::NativeWirePolicy;
using namespace std::chrono_literals;

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}
} // namespace

int main() {
    try {
        NativeWirePolicy policy;
        const std::string key = "gw.example|1.2.3.4|7443";
        const auto start = NativeWirePolicy::Clock::time_point{100s};

        // Timeout clamps to [1000ms, 2500ms] as connectTimeout / 4.
        auto d = policy.select(key, 10s, start);
        require(d.tryQuic && !d.probeTrial && d.quicTimeout == 2500ms, "Default QUIC timeout mismatch");
        require(policy.select(key, 2s, start).quicTimeout == 1000ms, "Lower QUIC timeout clamp failed");
        require(policy.select(key, 30s, start).quicTimeout == 2500ms, "Upper QUIC timeout clamp failed");

        // Single handshake failure immediately enters PreferTls cooldown (30s).
        policy.onQuicHandshakeFailed(key, start);
        d = policy.select(key, 10s, start + 1s);
        require(!d.tryQuic && !d.probeTrial, "Cooldown did not bypass QUIC");

        // Cooldown expiry permits exactly one fast probe (1500ms).
        d = policy.select(key, 10s, start + 30s);
        require(d.tryQuic && d.probeTrial && d.quicTimeout == 1500ms, "Probe trial not granted after cooldown");
        d = policy.select(key, 10s, start + 30s);
        require(!d.tryQuic && !d.probeTrial, "Concurrent probe trial was not suppressed");

        // Cancelled probe clears in-flight flag without escalating cooldown.
        policy.onQuicProbeCancelled(key, start + 30s);
        d = policy.select(key, 10s, start + 31s);
        require(d.tryQuic && d.probeTrial, "Cancelled probe permanently blocked future probes");

        // Failed probe doubles cooldown (60s -> 120s -> 240s cap).
        policy.onQuicHandshakeFailed(key, start + 31s);
        require(!policy.select(key, 10s, start + 90s).tryQuic, "60s backoff ended early");
        require(policy.select(key, 10s, start + 91s).tryQuic, "60s probe missing");
        policy.onQuicHandshakeFailed(key, start + 91s);
        require(!policy.select(key, 10s, start + 210s).tryQuic, "120s backoff ended early");
        require(policy.select(key, 10s, start + 211s).tryQuic, "120s probe missing");
        policy.onQuicHandshakeFailed(key, start + 211s);
        require(!policy.select(key, 10s, start + 450s).tryQuic, "240s backoff ended early");
        require(policy.select(key, 10s, start + 451s).tryQuic, "240s probe missing");
        policy.onQuicHandshakeFailed(key, start + 451s);
        require(!policy.select(key, 10s, start + 690s).tryQuic, "240s cap exceeded or shrunk");
        require(policy.select(key, 10s, start + 691s).tryQuic, "240s cap probe missing");

        // TLS failure clears PreferTls immediately to retry dual-stack.
        policy.onTlsConnectFailed(key, start + 692s);
        d = policy.select(key, 10s, start + 692s);
        require(d.tryQuic && !d.probeTrial, "TLS failure did not clear PreferTls");

        // One early stall allows ECMP source-port retry; second triggers PreferTls.
        policy.onQuicHandshakeSucceeded(key, start + 693s);
        policy.onQuicSessionEnded(key, 5s, 4096, false, start + 698s);
        d = policy.select(key, 10s, start + 698s);
        require(d.tryQuic && !d.probeTrial, "Single early stall should permit retry");
        policy.onQuicHandshakeSucceeded(key, start + 699s);
        policy.onQuicSessionEnded(key, 8s, 1024, false, start + 707s);
        d = policy.select(key, 10s, start + 707s);
        require(!d.tryQuic, "Two consecutive early stalls did not enter PreferTls");

        // Probe trial that passes handshake but stalls early escalates cooldown (60s).
        d = policy.select(key, 10s, start + 737s);
        require(d.tryQuic && d.probeTrial, "Probe after early-stall cooldown missing");
        policy.onQuicHandshakeSucceeded(key, start + 737s);
        require(!policy.select(key, 10s, start + 738s).tryQuic, "Handshake alone cleared PreferTls before proving data health");
        policy.onQuicSessionEnded(key, 4s, 2048, false, start + 741s);
        require(!policy.select(key, 10s, start + 800s).tryQuic, "Probe early stall did not escalate to 60s cooldown");
        d = policy.select(key, 10s, start + 801s);
        require(d.tryQuic && d.probeTrial, "Probe after escalated cooldown missing");

        // Carrying >= 64 KiB restores QUIC preference immediately.
        policy.onQuicHandshakeSucceeded(key, start + 801s);
        policy.onQuicSessionEnded(key, 3s, 64 * 1024, false, start + 804s);
        d = policy.select(key, 10s, start + 804s);
        require(d.tryQuic && !d.probeTrial, "Healthy payload did not restore QUIC preference");

        // Orderly close and >= 20s duration also clear PreferTls and reset early stalls.
        policy.onQuicSessionEnded(key, 2s, 128, false, start + 806s);
        policy.onQuicSessionEnded(key, 1s, 64, true, start + 807s);
        policy.onQuicSessionEnded(key, 2s, 128, false, start + 809s);
        require(policy.select(key, 10s, start + 809s).tryQuic, "Orderly close did not reset early stall counter");

        // Endpoint key isolation and bounded LRU eviction (kMaxEndpoints = 16).
        for (std::size_t i = 0; i < NativeWirePolicy::kMaxEndpoints + 2; ++i) {
            const auto k = "h-" + std::to_string(i) + "||7443";
            policy.onQuicHandshakeFailed(k, start + 900s + std::chrono::seconds(i));
        }
        require(policy.select(key, 10s, start + 1000s).tryQuic, "LRU eviction failed to cap endpoint table");
        ConnectionConfig cfg;
        cfg.host = "a.example";
        cfg.address = "10.0.0.1";
        cfg.port = "7443";
        require(ultraterimal::agent::nativeEndpointKey(cfg) == "a.example|10.0.0.1|7443", "Endpoint key format mismatch");

        std::cout << "PASS: native wire policy cooldown, early-stall, probing, recovery and LRU bounds\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

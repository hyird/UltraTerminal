#include "native.transport.h"

#include <chrono>
#include <stdexcept>
#include <utility>

#include "wire_policy.transport.h"

namespace ultraterimal::agent {
struct NativeTransport::State {
    QuicTransport quic;
    TlsTransport tls;
    std::string endpointKey;
    std::chrono::seconds connectTimeout;
    NativeLink link = NativeLink::kDisconnected;
    bool started = false, cancelled = false;
    bool quicProbeTrial = false, quicProbeResolved = false;
    bool quicHandshakeOk = false, quicSessionReported = false;
    State(ruvia::event_loop_ref loop, const ConnectionConfig& config, std::size_t maximum)
        : quic(loop, config, maximum), tls(loop, config, maximum), endpointKey(nativeEndpointKey(config)), connectTimeout(config.connectTimeout) {}
    void releasePendingProbe() {
        if (quicProbeTrial && !quicProbeResolved) {
            quicProbeResolved = true;
            globalNativeWirePolicy().onQuicProbeCancelled(endpointKey, std::chrono::steady_clock::now());
        }
    }
    void reportQuicEnded(bool orderly) {
        if (!quicHandshakeOk || quicSessionReported) {
            return;
        }
        quicSessionReported = true;
        quicProbeResolved = true;
        globalNativeWirePolicy().onQuicSessionEnded(endpointKey, quic.connectedDuration(), quic.transferredPayloadBytes(), orderly || quic.orderlyClosed(), std::chrono::steady_clock::now());
    }
    void cancel() {
        cancelled = true;
        link = NativeLink::kDisconnected;
        quic.cancel();
        tls.cancel();
        if (quicHandshakeOk) {
            reportQuicEnded(false);
        } else {
            releasePendingProbe();
        }
    }
    static asio::awaitable<void> connect(std::shared_ptr<State> self) {
        if (self->started || self->cancelled) {
            throw std::runtime_error("Native connection already used");
        }
        self->started = true;
        try {
            const auto decision = globalNativeWirePolicy().select(self->endpointKey, self->connectTimeout, std::chrono::steady_clock::now());
            if (decision.tryQuic) {
                self->quicProbeTrial = decision.probeTrial;
                bool connected = false;
                try {
                    connected = co_await self->quic.connect(decision.quicTimeout);
                } catch (...) {
                    self->releasePendingProbe();
                    throw;
                }
                if (connected) {
                    self->quicHandshakeOk = true;
                    self->quicProbeResolved = true;
                    globalNativeWirePolicy().onQuicHandshakeSucceeded(self->endpointKey, std::chrono::steady_clock::now());
                    if (self->cancelled) {
                        self->reportQuicEnded(false);
                        throw std::runtime_error("Native connection cancelled");
                    }
                    self->link = NativeLink::kQuic;
                    co_return;
                }
                if (self->cancelled) {
                    self->releasePendingProbe();
                    throw std::runtime_error("Native connection cancelled");
                }
                self->quicProbeResolved = true;
                globalNativeWirePolicy().onQuicHandshakeFailed(self->endpointKey, std::chrono::steady_clock::now());
            }
            if (self->cancelled) {
                throw std::runtime_error("Native connection cancelled");
            }
            try {
                co_await self->tls.connect();
            } catch (...) {
                if (!self->cancelled) {
                    globalNativeWirePolicy().onTlsConnectFailed(self->endpointKey, std::chrono::steady_clock::now());
                }
                throw;
            }
            if (self->cancelled) {
                throw std::runtime_error("Native connection cancelled");
            }
            self->link = NativeLink::kTls;
        } catch (...) {
            self->cancel();
            throw;
        }
    }
    static asio::awaitable<void> close(std::shared_ptr<State> self) {
        try {
            if (self->link == NativeLink::kQuic) {
                co_await self->quic.close();
                self->reportQuicEnded(true);
            } else if (self->link == NativeLink::kTls) {
                co_await self->tls.close();
            }
        } catch (...) {
            self->reportQuicEnded(false);
            self->cancel();
            throw;
        }
        self->cancel();
    }
    static asio::awaitable<void> send(std::shared_ptr<State> self, std::string bytes) {
        try {
            if (self->link == NativeLink::kQuic) {
                co_await self->quic.send(std::move(bytes));
            } else if (self->link == NativeLink::kTls) {
                co_await self->tls.send(std::move(bytes));
            } else {
                throw std::runtime_error("Native connection is not ready");
            }
        } catch (...) {
            self->cancel();
            throw;
        }
    }
    static asio::awaitable<void> sendFramed(std::shared_ptr<State> self, std::string framedBytes) {
        try {
            if (self->link == NativeLink::kQuic) {
                co_await self->quic.sendFramed(std::move(framedBytes));
            } else if (self->link == NativeLink::kTls) {
                co_await self->tls.sendFramed(std::move(framedBytes));
            } else {
                throw std::runtime_error("Native connection is not ready");
            }
        } catch (...) {
            self->cancel();
            throw;
        }
    }
    static asio::awaitable<std::string> receive(std::shared_ptr<State> self) {
        try {
            if (self->link == NativeLink::kQuic) {
                co_return co_await self->quic.receive();
            }
            if (self->link == NativeLink::kTls) {
                co_return co_await self->tls.receive();
            }
            throw std::runtime_error("Native connection is not ready");
        } catch (...) {
            self->cancel();
            throw;
        }
    }
};
NativeTransport::NativeTransport(ruvia::event_loop_ref loop, const ConnectionConfig& config, std::size_t maximum) : state_(std::make_shared<State>(loop, config, maximum)) {}
NativeTransport::~NativeTransport() { state_->cancel(); }
asio::awaitable<void> NativeTransport::connect() { return State::connect(state_); }
asio::awaitable<void> NativeTransport::send(std::string bytes) { return State::send(state_, std::move(bytes)); }
asio::awaitable<void> NativeTransport::sendFramed(std::string framedBytes) { return State::sendFramed(state_, std::move(framedBytes)); }
asio::awaitable<std::string> NativeTransport::receive() { return State::receive(state_); }
asio::awaitable<void> NativeTransport::close() { return State::close(state_); }
NativeLink NativeTransport::link() const { return state_->link; }
void NativeTransport::cancel() { state_->cancel(); }
} // namespace ultraterimal::agent

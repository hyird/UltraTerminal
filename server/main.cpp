#include <chrono>
#include <exception>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include <ruvia/app.h>
#include <ruvia/db_client.h>
#include <ruvia/db_installer.h>
#include <ruvia/http_client_types.h>
#include <ruvia/model_json.h>
#include <ruvia/security_middleware.h>
#include <ruvia/worker_pool.h>

#include "common/http.h"
#include "common/log.h"
#include "config/gateway.runtime.h"
#include "config/server.config.h"
#include "config/server.runtime.h"
#include "config/storage.h"
#include "features/native/native.runtime.h"
#include "middleware/csrf.h"
#include "modules/identity/console.transport.h"
#include "modules/identity/identity.service.h"

namespace {
RUVIA_MODEL(BootstrapRequest,
            RUVIA_REQUIRED_FIELD(username, ruvia::model_string, RUVIA_NOT_EMPTY("username required"), RUVIA_MAX_BYTES(64, "username too long"), RUVIA_CUSTOM(ultraterimal::server::noNul, "invalid character")),
            RUVIA_REQUIRED_FIELD(password, ruvia::model_string, RUVIA_NOT_EMPTY("password required"), RUVIA_MAX_BYTES(1024, "password too long"), RUVIA_CUSTOM(ultraterimal::server::noNul, "invalid character")));
} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
#else
int main(int argc, char** argv) {
#endif
    using namespace ultraterimal::server;
    try {
        const auto command = argc > 1 ? std::filesystem::path(argv[1]).string() : std::string{};
        const bool reset = command == "--reset-password";
        if (argc != 3 && !(reset && argc == 4)) {
            std::cerr << "Usage: gateway --serve|--migrate|--bootstrap <config.json>\n"
                         "       gateway --reset-password <username> [config.json]\n";
            return 2;
        }
        if (reset && !hasRootConsole()) {
            std::cerr << "Password reset requires local Linux root privileges and terminal output.\n";
            return 1;
        }
        const auto configPath = reset && argc == 3 ? std::filesystem::path("/etc/ultraterimal/gateway.json") : std::filesystem::path(argv[argc - 1]);
        const auto config = loadServerConfig(configPath);
        if (command == "--migrate") {
            migrateDatabase(config.database);
            return 0;
        }
        if (command == "--bootstrap" || reset) {
            std::string username, secret, generated;
            if (reset) {
                username = std::filesystem::path(argv[2]).string();
            } else {
                std::string input(4097, '\0');
                std::cin.read(input.data(), static_cast<std::streamsize>(input.size()));
                input.resize(static_cast<std::size_t>(std::cin.gcount()));
                if (input.size() > 4096) {
                    throw std::invalid_argument("Bootstrap input too large");
                }
                auto parsed = ruvia::parse_json<BootstrapRequest>(input, {.reject_unknown_fields_ = true});
                if (!parsed.has_value()) {
                    throw std::invalid_argument("Invalid bootstrap input");
                }
                username = textValue(parsed->get<"username">());
                secret = textValue(parsed->get<"password">());
            }
            ruvia::worker_pool pool({.loop_count_ = 1, .queue_capacity_ = 16, .blocking_pool_ = ruvia::blocking_pool_options{.thread_count_ = 1}});
            pool.start();
            const auto loop = pool.loop(0);
            auto submitted = loop.submit([](ruvia::event_loop_ref workerLoop, const DatabaseConfig& database, IdentityService identities, bool reset, std::string username, std::string secret, std::string& generated) -> ruvia::task<void> {
                ruvia::db_client client(workerLoop, toRuviaDbConfig(database, 1));
                std::exception_ptr failure;
                try {
                    co_await client.connect();
                    if (reset) {
                        auto result = co_await identities.resetAdminPassword(client.executor(), std::move(username));
                        if (result) {
                            generated = std::move(*result);
                        }
                    } else {
                        co_await identities.bootstrap(client.executor(), std::move(username), std::move(secret));
                    }
                } catch (...) {
                    failure = std::current_exception();
                }
                co_await client.shutdown();
                if (failure) {
                    std::rethrow_exception(failure);
                }
            }(loop, config.database, IdentityService(config.securityKey), reset, std::move(username), std::move(secret), generated));
            if (!submitted.accepted()) {
                pool.join();
                throw std::runtime_error("Cannot run identity task");
            }
            try {
                std::move(submitted).take_value().take_value();
            } catch (...) {
                pool.join();
                throw;
            }
            pool.join();
            if (reset) {
                if (generated.empty()) {
                    std::cerr << "Password reset denied. An active administrator account is required.\n";
                    return 1;
                }
                std::cout << "New password: " << generated << std::endl;
            }
            return 0;
        }
        if (command != "--serve") {
            return 2;
        }
        if (config.securityKey.empty()) {
            throw std::runtime_error("security_key_file is required for serving");
        }
        auto& app = ruvia::app();
        const auto gateway = std::make_shared<GatewayRuntime>(config.database);
        const auto native = std::make_shared<NativeServer>(config);
        const auto shared = std::make_shared<ServerSharedState>();
        const auto workers = config.workers;
        ruvia::http_client_config telegramClient{};
        telegramClient.alias_ = "telegram";
        telegramClient.base_url_ = "https://api.telegram.org";
        telegramClient.connection_limits_ = {.max_open_ = 2, .max_idle_http1_ = 2, .max_idle_multiplexed_ = 2};
        telegramClient.max_buffered_requests_ = 32;
        telegramClient.request_timeout_ = std::chrono::seconds(10);
        telegramClient.max_response_bytes_ = 65536;
        ruvia::security_headers_config securityHeaders{};
        securityHeaders.strict_transport_security_header_ = ruvia::default_security_header_policy::omit;
        securityHeaders.content_security_policy_ = "default-src 'self'; style-src 'self' 'unsafe-inline'; img-src 'self' data: blob:; connect-src 'self' wss: https:";
        securityHeaders.existing_headers_ = ruvia::security_header_conflict_policy::preserve_existing;
        if (!config.webRoot.empty()) {
            // External reverse proxy terminates TLS and response compression; avoid duplicating static assets in RAM.
            app.set_static_root({.root_ = config.webRoot, .static_options_ = {.cache_control_ = "no-cache", .index_file_ = "index.html", .file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::only, .extensions_ = {"html", "js", "css", "svg", "ico", "png", "woff", "woff2", "txt", "md"}}}, .precompress_gzip_ = false});
        }
        if (!config.trustedProxies.empty()) {
            app.set_trusted_proxies({.cidrs_ = config.trustedProxies});
        }
        // Homogeneous multi-core Ruvia workers; mutable state is strictly partitioned per worker.
        app.append_listener({.address_ = config.address, .http_ = config.port})
            .set_workers({.worker_count_ = workers, .process_signal_handlers_ = ruvia::process_signal_handler_policy::install})
            // A progressing upload has no fixed duration. Bound inactivity and
            // buffered requests separately; the proxy buffers non-upload bodies.
            .set_server_config({.idle_timeout_ = std::chrono::seconds(45),
                                .request_header_timeout_ = std::chrono::seconds(10),
                                .request_body_timeout_ = std::chrono::seconds(45),
                                .body_completion_timeout_ = std::nullopt,
                                .write_timeout_ = std::chrono::seconds(60),
                                .max_connections_per_worker_ = std::nullopt,
                                .max_buffered_body_bytes_ = 262144,
                                .max_websocket_message_bytes_ = ultraterimal::protocol::kMaximumMessageBytes})
            .install(ruvia::use_db(toRuviaDbConfig(config.database, 1)))
            .install(ruvia::use_http_client(std::move(telegramClient)))
            .set_blocking_pool({})
            .set_rate_limit({.rule_ = {.max_requests_ = 300, .window_ = std::chrono::minutes(1)}})
            .use<ruvia::security_headers_middleware>(securityHeaders)
            .use_worker_state<ruvia::csrf_middleware>([csrf = makeBrowserCsrf(config.origin)] { return csrf; })
            .use_worker_state<ServerRuntime>([config, shared] { return ServerRuntime(config, shared); })
            .on_error([](ruvia::context& context, ruvia::http_error_view error) -> ruvia::task<ruvia::http_response> {
                log::warn("http_request_failed status={} code={}", error.status().value(), error.code());
                co_return context.error_response({.status_ = error.status(), .code_ = "request_failed", .message_ = "Request failed"});
            })
            .add_start_hook([runtime = std::weak_ptr{gateway}, native, shared, workers] {
                const auto owner = std::shared_ptr{runtime};
                shared->bindWorkers();
                owner->requireLease();
                native->start();
                owner->requireLease();
                log::info("Gateway listening with HTTP behind reverse proxy workers={}", workers);
            })
            .add_stop_hook([native] { native->stop(); })
            .run();
        // The stop hook closes admission, but in-flight handlers may still be
        // unwinding. Release ownership only once run() has retired all workers.
        gateway->stop();
        if (gateway->failed()) {
            throw std::runtime_error("Gateway lease lifecycle failed");
        }
        return 0;
    } catch (const std::exception&) {
        log::error("Gateway operation failed; check configuration, database availability and requested operation");
        return 1;
    }
}

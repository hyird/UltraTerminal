#pragma once
#include <string>

#include <ruvia/context.h>
#include <ruvia/security_middleware.h>

namespace ultraterimal::server {
// Copy one signing key to all workers. TLS terminates at the proxy; the SPA
// reads XSRF-TOKEN and sends the public HTTPS origin even on an HTTP backend.
inline ruvia::csrf_middleware makeBrowserCsrf(const std::string& origin) {
    return ruvia::csrf_middleware(ruvia::csrf_config{.host_prefix_on_https_ = false, .trusted_origins_ = {origin}});
}
class BrowserCsrf final {
  public:
    ruvia::task<void> invoke(ruvia::context& context, ruvia::next& next) const {
        return context.worker_state<ruvia::csrf_middleware>().invoke(context, next);
    }
};
} // namespace ultraterimal::server

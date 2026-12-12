#include "console.transport.h"

#ifdef __linux__
#include <unistd.h>
#endif

namespace ultraterimal::server {
bool hasRootConsole() noexcept {
#ifdef __linux__
    return getuid() == 0 && geteuid() == 0 && isatty(STDOUT_FILENO) == 1;
#else
    return false;
#endif
}
} // namespace ultraterimal::server

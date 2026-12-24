#pragma once

#include <asio/awaitable.hpp>
#include <cstdint>

#include <ruvia/blocking_pool.h>
#include <ruvia/event_loop_ref.h>

namespace ultraterimal::agent {
class NamedPipeTransport;
// The launcher must authenticate the pipe peer and the current Windows session
// before calling this entry point. The pipe and loop outlive the awaited task.
asio::awaitable<std::uint32_t> runDesktopWorker(ruvia::event_loop_ref loop, ruvia::blocking_pool& pool, NamedPipeTransport& pipe, std::uint32_t windowsSession);
} // namespace ultraterimal::agent

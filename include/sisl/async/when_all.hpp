#pragma once

// Dynamic (runtime-sized) fan-out for sisl::async::task<T>.
//
// stdexec's when_all is variadic (compile-time arity); the replication/data paths fan out over a
// runtime vector of peers (the collectAll/collectAllUnsafe sites). when_all() here starts every child
// task concurrently and completes once all have finished, collecting their results by index.
//
// Built on the tested value_awaitable cross-thread handshake (a counting latch) + start_detached with
// an inline scheduler -- the same pattern iomgr's drive launcher uses (io_launch.hpp): exec::task has
// sticky scheduler affinity, so write_env injects stdexec::inline_scheduler to start a detached task
// that resumes inline on whatever thread completes it.
//
// ERROR MODEL: errors-as-values. Each child task is expected to complete on its value channel with a T
// (e.g. a Result<...> that may hold an error). when_all does NOT short-circuit on a child error (unlike
// stdexec::when_all, which set_errors and cancels siblings) -- it always waits for every child, which is
// what the "errors per-peer intentionally ignored" broadcasts require. Should a child throw, that slot
// is left default-constructed (T must be default-constructible) and the fan-out still completes.
//
// THREADING: child continuations (and therefore the per-index result stores) run on whatever thread
// completes each task -- for the gRPC path, a GrpcAsyncClientWorker thread. The counting latch publishes
// a happens-before to the awaiting coroutine, so reading the result vector after the co_await is
// race-free. Distinct indices are written by distinct children, so there is no aliasing on the vector.

#include <atomic>
#include <cstddef>
#include <memory>
#include <ranges>
#include <variant>
#include <vector>

#include <stdexec/execution.hpp>
#include <sisl/async/light_task.hpp>
#include <sisl/async/task.hpp>
#include <sisl/async/value_awaitable.hpp>

namespace sisl::async {

namespace detail {

// N children count down once each; the awaitable fires when the last one does.
struct fan_latch {
    std::atomic< std::size_t > _count;
    value_awaitable< std::monostate > _done;

    explicit fan_latch(std::size_t n) noexcept : _count{n} {}

    void count_down() noexcept {
        if (_count.fetch_sub(1, std::memory_order_acq_rel) == 1) { _done.complete({}); }
    }
};

// Void wrapper coroutine (cf. iomgr's drive_wrapper): awaits one child, stores its result by index, and
// counts down. Swallows exceptions so the detached op never hits the set_error -> terminate path and so a
// single failing child cannot strand the latch.
template < typename T >
task< void > fan_run_one(task< T > child, std::shared_ptr< std::vector< T > > results, std::size_t index,
                         std::shared_ptr< fan_latch > latch) {
    try {
        (*results)[index] = co_await std::move(child);
    } catch (...) {
        // leave results[index] default-constructed
    }
    latch->count_down();
}

// light_task twin of fan_run_one. No scheduler to inject or suppress: .detach() starts it inline and every
// resume happens on the thread that completes the child.
template < typename T >
light_task< void > light_fan_run_one(light_task< T > child, std::shared_ptr< std::vector< T > > results,
                                     std::size_t index, std::shared_ptr< fan_latch > latch) {
    try {
        (*results)[index] = co_await std::move(child);
    } catch (...) {
        // leave results[index] default-constructed
    }
    latch->count_down();
}

template < typename T >
task< void > fan_run_void(task< T > child, std::shared_ptr< fan_latch > latch) {
    try {
        (void)co_await std::move(child);
    } catch (...) {
    }
    latch->count_down();
}
} // namespace detail

// Start every task concurrently; complete once all have finished, returning results in input order.
template < typename T >
task< std::vector< T > > when_all(std::vector< task< T > > tasks) {
    auto const n = tasks.size();
    auto results = std::make_shared< std::vector< T > >(n);
    if (n == 0) { co_return std::move(*results); }

    auto latch = std::make_shared< detail::fan_latch >(n);
    for (std::size_t i = 0; i < n; ++i) {
        stdexec::start_detached(stdexec::write_env(detail::fan_run_one< T >(std::move(tasks[i]), results, i, latch),
                                                   stdexec::prop{stdexec::get_scheduler, stdexec::inline_scheduler{}}));
    }
    co_await latch->_done;
    co_return std::move(*results);
}

// light_task overload: same latch, same errors-as-values model, same per-index threading contract. Each child
// runs synchronously to its first suspension inside this loop (detach() resumes inline), so caller-owned
// payloads need only survive the loop, exactly like the exec::task form.
template < typename T >
light_task< std::vector< T > > when_all(std::vector< light_task< T > > tasks) {
    auto const n = tasks.size();
    auto results = std::make_shared< std::vector< T > >(n);
    if (n == 0) { co_return std::move(*results); }

    auto latch = std::make_shared< detail::fan_latch >(n);
    for (std::size_t i = 0; i < n; ++i) {
        detail::light_fan_run_one< T >(std::move(tasks[i]), results, i, latch).detach();
    }
    co_await latch->_done;
    co_return std::move(*results);
}

// Starts make(item) for every item concurrently and completes once all have finished; results are dropped, so
// children report errors themselves. Unlike when_all, nothing is built up front and a child that completes
// inline is destroyed before the next starts. Use it instead of a `for (...) co_await child;` loop whose children
// often complete inline: on inline_scheduler each such iteration resumes nested in the previous completion, so
// the stack grows with the loop.
template < std::ranges::sized_range R, typename MakeTask >
task< void > for_each_concurrent(R&& items, MakeTask make) {
    auto const n = std::ranges::size(items);
    if (n == 0) { co_return; }
    auto latch = std::make_shared< detail::fan_latch >(n);
    for (auto&& item : items) {
        stdexec::start_detached(stdexec::write_env(detail::fan_run_void(make(item), latch),
                                                   stdexec::prop{stdexec::get_scheduler, stdexec::inline_scheduler{}}));
    }
    co_await latch->_done;
}
} // namespace sisl::async

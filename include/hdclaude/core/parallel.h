// A loop over parts of a large array, on every core.

#ifndef HDCLAUDE_CORE_PARALLEL_H
#define HDCLAUDE_CORE_PARALLEL_H

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <system_error>
#include <thread>
#include <vector>

namespace hdclaude {

/// `work(i)` for every i below `count`, on at most `threads` threads, the
/// calling one among them, and all done on return. One part is done where it
/// is called, so a small array starts no thread. `work` must not throw.
template <typename Work>
void ParallelFor(std::size_t count, const Work& work,
                 std::size_t threads = std::thread::hardware_concurrency())
{
    std::atomic<std::size_t> next{0};
    const auto run = [&] {
        for (std::size_t i = next++; i < count; i = next++) {
            work(i);
        }
    };
    std::vector<std::thread> others;
    const std::size_t wanted = std::min(count, std::max<std::size_t>(1, threads));
    if (wanted > 1) {
        others.reserve(wanted - 1);
        try {
            while (others.size() + 1 < wanted) {
                others.emplace_back(run);
            }
        } catch (const std::system_error&) {
            // No more threads to be had: those there are do it all.
        }
    }
    run();
    for (std::thread& other : others) {
        other.join();
    }
}

}  // namespace hdclaude

#endif  // HDCLAUDE_CORE_PARALLEL_H

#pragma once

// How far a long stage has got, said on stderr while it runs.
//
// Loading a large scene runs stages that take minutes -- the driver compiling
// a pipeline per material, textures read off a network share -- and before
// this they printed nothing between the last shader-cache miss and the first
// frame. A production scene sat there for twenty minutes looking hung while it
// was making steady progress, and the only way to tell was a debugger.
//
// A stage that finishes within a couple of seconds stays silent, so an
// interactive edit prints nothing. One that runs longer prints a line every
// few seconds and a closing one. HDCLAUDE_PROGRESS=0 turns all of it off.
//
// Advance() is safe from any thread. Printing never blocks a worker: the
// thread that finds the print due and the lock free prints, and the others
// carry on.

#include "hdclaude/core/environment.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <utility>

namespace hdclaude {

class Progress {
  public:
    /// `stage` names what is counted, plural: "pipelines", "textures".
    Progress(std::string stage, std::size_t total)
        : _stage(std::move(stage)),
          _total(total),
          _enabled(total > 0 && EnvironmentFlag("HDCLAUDE_PROGRESS", true)),
          _start(Clock::now()),
          _nextPrint(_start + kFirstPrint)
    {
    }

    ~Progress() { Finish(); }

    Progress(const Progress&) = delete;
    Progress& operator=(const Progress&) = delete;

    /// One more item done, and the bytes it accounted for, if this stage
    /// counts bytes.
    void Advance(std::uint64_t bytes = 0)
    {
        _done.fetch_add(1, std::memory_order_relaxed);
        if (bytes != 0) {
            _bytes.fetch_add(bytes, std::memory_order_relaxed);
        }
        if (!_enabled) {
            return;
        }
        const Clock::time_point now = Clock::now();
        std::unique_lock<std::mutex> lock(_mutex, std::try_to_lock);
        if (!lock.owns_lock() || now < _nextPrint) {
            return;
        }
        _nextPrint = now + kInterval;
        _printed = true;
        Print(now, false);
    }

    /// The closing line, if the stage said anything while it ran. Called by
    /// the destructor; calling it earlier stops the clock there.
    void Finish()
    {
        if (!_enabled) {
            return;
        }
        std::lock_guard<std::mutex> lock(_mutex);
        if (_finished) {
            return;
        }
        _finished = true;
        const Clock::time_point now = Clock::now();
        if (_printed || now - _start >= kFirstPrint) {
            Print(now, true);
        }
    }

  private:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::seconds kFirstPrint{2};
    static constexpr std::chrono::seconds kInterval{5};

    void Print(Clock::time_point now, bool final) const
    {
        const double seconds =
            std::chrono::duration<double>(now - _start).count();
        const std::size_t done = _done.load(std::memory_order_relaxed);
        const std::uint64_t bytes = _bytes.load(std::memory_order_relaxed);
        char amount[64] = "";
        if (bytes >= (1ull << 30)) {
            std::snprintf(amount, sizeof(amount), ", %.1f GB",
                          static_cast<double>(bytes) / double(1ull << 30));
        } else if (bytes > 0) {
            std::snprintf(amount, sizeof(amount), ", %.0f MB",
                          static_cast<double>(bytes) / double(1ull << 20));
        }
        std::fprintf(stderr, "hdClaude: %s %zu/%zu%s, %.1f s%s\n",
                     _stage.c_str(), done, _total, amount, seconds,
                     final ? " (done)" : "");
        std::fflush(stderr);
    }

    const std::string _stage;
    const std::size_t _total;
    const bool _enabled;
    const Clock::time_point _start;
    std::atomic<std::size_t> _done{0};
    std::atomic<std::uint64_t> _bytes{0};
    std::mutex _mutex;
    Clock::time_point _nextPrint;
    bool _printed = false;
    bool _finished = false;
};

}  // namespace hdclaude

#pragma once

// Refinement of meshes that are on screen already, away from the host's thread.
//
// A view that is taken, or a changed refinement setting, has every mesh refined
// again, and in Sync that holds the host's window for as long as it takes:
// a quarter of a minute for a tree of 16 million faces, after the first picture
// of it was there. What is refined for that reason alone is refined here, and
// what was on screen stays until all of it is done.

#include "scene_store.h"

#include "pxr/pxr.h"
#include "pxr/usd/sdf/path.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

PXR_NAMESPACE_OPEN_SCOPE

class HdClaudeRefinementQueue {
  public:
    /// Makes a mesh, or returns false to leave what is there. It should give up
    /// soon after `stop` is set.
    using Work = std::function<bool(const std::atomic<bool>& stop,
                                    HdClaudeMeshEntry* entry)>;

    HdClaudeRefinementQueue() = default;
    /// Stops what is under way and waits for that.
    ~HdClaudeRefinementQueue();
    HdClaudeRefinementQueue(const HdClaudeRefinementQueue&) = delete;
    HdClaudeRefinementQueue& operator=(const HdClaudeRefinementQueue&) = delete;

    /// Have mesh `id` made, instead of what was asked for it before.
    void Add(const SdfPath& id, Work work);

    /// Forget what was asked for `id`: it was removed, or is being synced with
    /// other data. True when there was something.
    bool Drop(const SdfPath& id);

    /// Publish what was made once all of it is, so that the scene is uploaded
    /// once and not for each mesh. True while there is more to come.
    bool Publish(HdClaudeSceneStore* store);

    /// Until all is made, but at most this long.
    void Wait(std::chrono::milliseconds atMost);

  private:
    struct Job {
        Work work;
        std::atomic<bool> stop{false};
        bool done = false;   ///< Under the queue's lock.
        bool made = false;
        HdClaudeMeshEntry entry;
    };

    void _Run();
    bool _AllDone() const;

    std::mutex _mutex;
    std::condition_variable _wake;
    std::condition_variable _finished;
    /// The last that was asked for each mesh, until it is published.
    std::map<SdfPath, std::shared_ptr<Job>> _jobs;
    std::vector<std::shared_ptr<Job>> _waiting;
    std::vector<std::shared_ptr<Job>> _running;
    bool _stopping = false;
    std::thread _thread;
};

PXR_NAMESPACE_CLOSE_SCOPE

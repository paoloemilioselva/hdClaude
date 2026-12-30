#include "refinement_queue.h"

#include "hdclaude/core/environment.h"
#include "hdclaude/core/progress.h"

#include "pxr/base/tf/diagnostic.h"
#include "pxr/base/work/loops.h"

#include <algorithm>
#include <cstdlib>
#include <exception>
#include <utility>

PXR_NAMESPACE_OPEN_SCOPE

HdClaudeRefinementQueue::~HdClaudeRefinementQueue()
{
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _stopping = true;
        for (const std::shared_ptr<Job>& job : _running) {
            job->stop = true;
        }
    }
    _wake.notify_all();
    if (_thread.joinable()) {
        _thread.join();
    }
}

void HdClaudeRefinementQueue::Add(const SdfPath& id, Work work)
{
    auto job = std::make_shared<Job>();
    job->work = std::move(work);
    {
        std::lock_guard<std::mutex> lock(_mutex);
        std::shared_ptr<Job>& held = _jobs[id];
        if (held) {
            held->stop = true;
        }
        held = job;
        _waiting.push_back(std::move(job));
        if (!_thread.joinable()) {
            _thread = std::thread([this] { _Run(); });
        }
    }
    _wake.notify_all();
}

bool HdClaudeRefinementQueue::Drop(const SdfPath& id)
{
    std::lock_guard<std::mutex> lock(_mutex);
    const auto found = _jobs.find(id);
    if (found == _jobs.end()) {
        return false;
    }
    found->second->stop = true;
    _jobs.erase(found);
    _finished.notify_all();
    return true;
}

bool HdClaudeRefinementQueue::_AllDone() const
{
    return std::all_of(_jobs.begin(), _jobs.end(),
                       [](const auto& job) { return job.second->done; });
}

bool HdClaudeRefinementQueue::Publish(HdClaudeSceneStore* store)
{
    std::map<SdfPath, std::shared_ptr<Job>> made;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        if (!_AllDone()) {
            return true;
        }
        made.swap(_jobs);
    }
    for (auto& [id, job] : made) {
        if (job->made) {
            store->PublishMesh(id, std::move(job->entry));
        }
    }
    return false;
}

void HdClaudeRefinementQueue::Wait(std::chrono::milliseconds atMost)
{
    std::unique_lock<std::mutex> lock(_mutex);
    _finished.wait_for(lock, atMost, [this] { return _AllDone(); });
}

void HdClaudeRefinementQueue::_Run()
{
    std::unique_lock<std::mutex> lock(_mutex);
    for (;;) {
        _wake.wait(lock, [this] { return _stopping || !_waiting.empty(); });
        if (_stopping) {
            return;
        }
        // For tests of what a host does meanwhile, which is over too soon to be
        // sure of: how long to hold back what was asked for.
        const std::chrono::milliseconds hold(std::atoi(
            hdclaude::EnvironmentValue("HDCLAUDE_REFINEMENT_HOLD_MS").c_str()));
        if (hold.count() > 0 &&
            _wake.wait_for(lock, hold, [this] { return _stopping; })) {
            return;
        }
        // All there are, side by side as Hydra would have synced them.
        _running.swap(_waiting);
        _waiting.clear();
        const std::vector<std::shared_ptr<Job>> jobs = _running;
        lock.unlock();
        {
            hdclaude::Progress progress("refined meshes", jobs.size());
            WorkParallelForN(jobs.size(), [&](std::size_t begin, std::size_t end) {
                for (std::size_t i = begin; i < end; ++i) {
                    Job& job = *jobs[i];
                    bool made = false;
                    if (!job.stop) {
                        try {
                            made = job.work(job.stop, &job.entry);
                        } catch (const std::exception& error) {
                            TF_WARN("hdClaude: a mesh could not be refined and is "
                                    "drawn as it was: %s", error.what());
                        }
                    }
                    // What it was made from can be large, and is done with.
                    job.work = nullptr;
                    {
                        std::lock_guard<std::mutex> doneLock(_mutex);
                        job.made = made;
                        job.done = true;
                    }
                    _finished.notify_all();
                    progress.Advance();
                }
            }, /*grainSize=*/1);
        }
        lock.lock();
        _running.clear();
    }
}

PXR_NAMESPACE_CLOSE_SCOPE

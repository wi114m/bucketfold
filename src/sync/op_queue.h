#pragma once

// Runs queued remote operations one at a time, strictly in order (an edit and a later rename of
// the same file must reach the server in that order). A retryable failure (network, 5xx, busy
// file) holds the queue and retries with exponential backoff; a permanent failure (403, bad
// request) is set aside so it does not block everything behind it.

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

#include "sync/state_db.h"

namespace bf::sync {

struct BackoffPolicy {
    std::chrono::milliseconds initial{1000};
    std::chrono::milliseconds max{5 * 60 * 1000};
    double jitter = 0.2;  // +-20 %, so many clients do not retry in lockstep
};

// Delay before attempt N+1 after N failed attempts (N >= 1). random01 in [0, 1).
std::chrono::milliseconds BackoffDelay(const BackoffPolicy& policy, int failedAttempts, double random01);

class OperationQueue {
public:
    using Executor = std::function<Status(const Op&)>;

    OperationQueue(StateDb& db, Executor executor, BackoffPolicy policy = {});
    ~OperationQueue();
    OperationQueue(const OperationQueue&) = delete;
    OperationQueue& operator=(const OperationQueue&) = delete;

    void Start();
    void Stop();  // waits for the running operation to finish

    void Enqueue(const Op& op);  // persists, then wakes the worker
    void Wake();                 // e.g. network changed: retry immediately
    bool IsIdle();

    // Paused: operations keep being queued (and persisted) but none is sent.
    void SetPaused(bool paused);
    bool IsPaused();
    // True while the operation at the head keeps failing with a network error.
    bool IsOffline();
    std::string LastError();

private:
    void Run();

    StateDb& db_;
    Executor executor_;
    BackoffPolicy policy_;
    std::thread worker_;
    std::mutex mutex_;
    std::condition_variable cv_;
    bool stop_ = false;
    bool woken_ = false;
    bool busy_ = false;
    bool paused_ = false;
    bool offline_ = false;
    std::string lastError_;
};

}  // namespace bf::sync

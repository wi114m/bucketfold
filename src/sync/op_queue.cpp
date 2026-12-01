#include "sync/op_queue.h"

#include <algorithm>
#include <cmath>
#include <random>

#include "common/log.h"

namespace bf::sync {

std::chrono::milliseconds BackoffDelay(const BackoffPolicy& policy, int failedAttempts, double random01) {
    const double base = static_cast<double>(policy.initial.count()) * std::pow(2.0, std::max(0, failedAttempts - 1));
    const double capped = std::min(base, static_cast<double>(policy.max.count()));
    const double factor = 1.0 + policy.jitter * (2.0 * random01 - 1.0);
    return std::chrono::milliseconds(static_cast<int64_t>(capped * factor));
}

OperationQueue::OperationQueue(StateDb& db, Executor executor, BackoffPolicy policy)
    : db_(db), executor_(std::move(executor)), policy_(policy) {}

OperationQueue::~OperationQueue() {
    Stop();
}

void OperationQueue::Start() {
    std::lock_guard lock(mutex_);
    if (worker_.joinable()) return;
    stop_ = false;
    worker_ = std::thread([this] { Run(); });
}

void OperationQueue::Stop() {
    {
        std::lock_guard lock(mutex_);
        stop_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

void OperationQueue::Enqueue(const Op& op) {
    auto id = db_.Enqueue(op);
    if (!id) {
        LogError(std::string("queue: cannot store ") + ToString(op.type) + " " + op.key + ": " + id.error().ToString());
        return;
    }
    if (*id) LogDebug(std::string("queued ") + ToString(op.type) + " " + op.key + (op.key2.empty() ? "" : " -> " + op.key2));
    Wake();
}

void OperationQueue::Wake() {
    {
        std::lock_guard lock(mutex_);
        woken_ = true;
    }
    cv_.notify_all();
}

bool OperationQueue::IsIdle() {
    std::lock_guard lock(mutex_);
    return !busy_ && db_.PendingCount() == 0;
}

void OperationQueue::SetPaused(bool paused) {
    {
        std::lock_guard lock(mutex_);
        paused_ = paused;
        woken_ = true;
    }
    cv_.notify_all();
    LogInfo(paused ? "sync paused" : "sync resumed");
}

bool OperationQueue::IsPaused() {
    std::lock_guard lock(mutex_);
    return paused_;
}

bool OperationQueue::IsOffline() {
    std::lock_guard lock(mutex_);
    return offline_;
}

std::string OperationQueue::LastError() {
    std::lock_guard lock(mutex_);
    return lastError_;
}

void OperationQueue::Run() {
    std::mt19937 rng(std::random_device{}());
    std::uniform_real_distribution<double> random01(0.0, 1.0);

    for (;;) {
        auto op = db_.Head();
        {
            std::unique_lock lock(mutex_);
            if (stop_) return;
            const int64_t now = NowMs();
            if (paused_) {
                cv_.wait(lock, [this] { return stop_ || woken_; });
                woken_ = false;
                continue;
            }
            if (!op || op->notBeforeMs > now) {
                // Nothing to do, or the head is backing off: sleep until it is due or something
                // new happens (an enqueue or a network change).
                const auto wait = op ? std::chrono::milliseconds(op->notBeforeMs - now) : std::chrono::minutes(1);
                cv_.wait_for(lock, wait, [this] { return stop_ || woken_; });
                woken_ = false;
                continue;
            }
            busy_ = true;
        }

        Status result = executor_(*op);
        {
            std::lock_guard lock(mutex_);
            busy_ = false;
            offline_ = !result && result.error().kind == ErrorKind::Network;
            lastError_ = result ? std::string{} : result.error().ToString();
        }

        if (result) {
            LogIfFailed(db_.Complete(op->id), "sync state");
            continue;
        }
        const Error& e = result.error();
        if (e.IsRetryable()) {
            const int attempts = op->attempts + 1;
            const auto delay = BackoffDelay(policy_, attempts, random01(rng));
            LogIfFailed(db_.Reschedule(op->id, attempts, NowMs() + delay.count(), e.ToString()), "sync state");
            Log(attempts <= 3 ? LogLevel::Info : LogLevel::Warn,
                std::string(ToString(op->type)) + " " + op->key + " failed (attempt " + std::to_string(attempts) +
                    "), retrying in " + std::to_string(delay.count() / 1000) + "." +
                    std::to_string(delay.count() % 1000 / 100) + " s: " + e.ToString());
        } else {
            LogIfFailed(db_.MarkFailed(op->id, e.ToString()), "sync state");
            LogError(std::string(ToString(op->type)) + " " + op->key + " failed permanently: " + e.ToString());
        }
    }
}

}  // namespace bf::sync

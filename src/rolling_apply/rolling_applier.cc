/*
 * Copyright Contributors to the OpenSDN project
 */

#include "rolling_apply/rolling_applier.h"

#include <chrono>
#include <sstream>

#include "rolling_apply/zk_lock.h"

namespace {

typedef std::chrono::steady_clock Clock;

int MsSince(Clock::time_point since) {
    return static_cast<int>(std::chrono::duration_cast<
        std::chrono::milliseconds>(Clock::now() - since).count());
}

}  // namespace

RollingApplier::Options::Options()
    : max_apply_ms(60000), state_mutex(NULL) {
}

RollingApplier::RollingApplier(RollingLock *lock, const BeginFn &begin,
                               const WaitFn &wait, const Options &options,
                               const LogFn &log)
    : lock_(lock), begin_(begin), wait_(wait), options_(options), log_(log),
      requested_(false), applying_(false), stop_(false),
      thread_(&RollingApplier::Run, this) {
}

RollingApplier::~RollingApplier() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
    }
    cond_.notify_all();
    lock_->Cancel();
    thread_.join();
}

void RollingApplier::Request() {
    std::lock_guard<std::mutex> lock(mutex_);
    requested_ = true;
    cond_.notify_all();
}

bool RollingApplier::IsPending() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return requested_ || applying_;
}

bool RollingApplier::Stopping() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stop_;
}

void RollingApplier::Run() {
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cond_.wait(lock, [this]() { return requested_ || stop_; });
            if (stop_) {
                return;
            }
        }

        const Clock::time_point asked = Clock::now();
        std::string detail;
        const RollingLock::Result result =
            lock_->Lock(options_.group, &detail);
        std::string lost;
        if (result == RollingLock::CANCELLED) {
            lock_->Unlock(&lost);
            return;
        }
        std::ostringstream turn;
        if (result == RollingLock::ACQUIRED) {
            turn << "the turn of this host";
            if (!options_.group.empty()) {
                turn << " in group '" << options_.group << "'";
            }
            turn << " after " << MsSince(asked) << " ms";
            if (!detail.empty()) {
                turn << " (" << detail << ")";
            }
            Log(ROLLING_APPLY_INFO, turn.str());
        } else {
            turn << "going ahead without the turn after " << MsSince(asked)
                 << " ms (" << detail << ")";
            Log(ROLLING_APPLY_WARN, turn.str());
        }

        Clock::time_point started;
        {
            std::unique_lock<std::mutex> state;
            if (options_.state_mutex != NULL) {
                state = std::unique_lock<std::mutex>(*options_.state_mutex);
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                requested_ = false;
                applying_ = true;
            }
            started = Clock::now();
            begin_();
        }

        std::string why;
        const bool in_effect = !wait_ ||
            wait_([this]() { return Stopping(); }, options_.max_apply_ms,
                  &why);
        std::ostringstream end;
        if (in_effect) {
            end << "in effect " << MsSince(started)
                << " ms after it was started";
            Log(ROLLING_APPLY_INFO, end.str());
        } else if (!Stopping()) {
            end << "not in effect " << MsSince(started)
                << " ms after it was started (" << why << ")";
            if (result == RollingLock::ACQUIRED) {
                end << "; the turn goes to the next host";
            }
            Log(ROLLING_APPLY_WARN, end.str());
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            applying_ = false;
        }
        if (!lock_->Unlock(&lost)) {
            Log(ROLLING_APPLY_WARN, "giving the turn back: " + lost);
        }
    }
}

void RollingApplier::Log(RollingApplyLevel level,
                         const std::string &message) const {
    if (log_) {
        log_(level, options_.what + ": " + message);
    }
}

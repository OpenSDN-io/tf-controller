/*
 * Copyright Contributors to the OpenSDN project
 */

#ifndef SRC_ROLLING_APPLY_TEST_MANUAL_LOCK_H_
#define SRC_ROLLING_APPLY_TEST_MANUAL_LOCK_H_

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <vector>

#include "rolling_apply/zk_lock.h"

// A lock the test hands the turns of by hand.
class ManualLock : public RollingLock {
public:
    ManualLock()
        : result_(ACQUIRED), open_(false), cancelled_(false),
          waiting_(false), locks_(0), unlocks_(0), lost_(false) {
    }

    virtual Result Lock(const std::string &group, std::string *detail) {
        std::unique_lock<std::mutex> lock(mutex_);
        ++locks_;
        groups_.push_back(group);
        waiting_ = true;
        cond_.notify_all();
        cond_.wait(lock, [this]() { return open_ || cancelled_; });
        waiting_ = false;
        if (cancelled_) {
            return CANCELLED;
        }
        open_ = false;
        *detail = "manual";
        return result_;
    }
    virtual bool Unlock(std::string *detail) {
        std::lock_guard<std::mutex> lock(mutex_);
        ++unlocks_;
        cond_.notify_all();
        const bool kept = !lost_;
        *detail = lost_ ? "lost on purpose" : "";
        lost_ = false;
        return kept;
    }
    virtual void Cancel() {
        std::lock_guard<std::mutex> lock(mutex_);
        cancelled_ = true;
        cond_.notify_all();
    }

    // Lets one Lock() through, with the given result.
    void Grant(Result result = ACQUIRED) {
        std::lock_guard<std::mutex> lock(mutex_);
        result_ = result;
        open_ = true;
        cond_.notify_all();
    }
    // The next Unlock() says the turn had been lost.
    void LoseTheTurn() {
        std::lock_guard<std::mutex> lock(mutex_);
        lost_ = true;
    }
    // Returns once a Lock() waits, false after 5 s.
    bool WaitUntilAsked() {
        std::unique_lock<std::mutex> lock(mutex_);
        return cond_.wait_for(lock, std::chrono::seconds(5),
                              [this]() { return waiting_; });
    }
    // Returns once Unlock() has been called n times, false after 5 s.
    bool WaitForUnlocks(int n) {
        std::unique_lock<std::mutex> lock(mutex_);
        return cond_.wait_for(lock, std::chrono::seconds(5),
                              [this, n]() { return unlocks_ >= n; });
    }
    int locks() {
        std::lock_guard<std::mutex> lock(mutex_);
        return locks_;
    }
    int unlocks() {
        std::lock_guard<std::mutex> lock(mutex_);
        return unlocks_;
    }
    // The groups of the Lock() calls so far.
    std::vector<std::string> groups() {
        std::lock_guard<std::mutex> lock(mutex_);
        return groups_;
    }

private:
    std::mutex mutex_;
    std::condition_variable cond_;
    Result result_;
    bool open_;
    bool cancelled_;
    bool waiting_;
    int locks_;
    int unlocks_;
    bool lost_;
    std::vector<std::string> groups_;
};

#endif  // SRC_ROLLING_APPLY_TEST_MANUAL_LOCK_H_

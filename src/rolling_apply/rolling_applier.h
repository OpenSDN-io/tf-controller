/*
 * Copyright Contributors to the OpenSDN project
 */

#ifndef SRC_ROLLING_APPLY_ROLLING_APPLIER_H_
#define SRC_ROLLING_APPLY_ROLLING_APPLIER_H_

#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

class RollingLock;

enum RollingApplyLevel {
    ROLLING_APPLY_INFO,
    ROLLING_APPLY_WARN,
    ROLLING_APPLY_ERROR,
};

// Applies a disruptive change on this host in turns with the other hosts of
// its group, from a thread of its own: waits for the turn (RollingLock),
// starts the change (begin) and keeps the turn until the change is in
// effect (wait), at most max_apply_ms. Requests that come while it waits are
// applied in one turn; a request that comes once begin has run gets a turn
// of its own.
class RollingApplier {
public:
    typedef std::function<void(RollingApplyLevel, const std::string &)> LogFn;
    typedef std::function<bool()> StoppingFn;
    typedef std::function<void()> BeginFn;
    // True once the change is in effect; false, and why, after timeout_ms
    // or once stopping() is true.
    typedef std::function<bool(const StoppingFn &stopping, int timeout_ms,
                               std::string *detail)> WaitFn;

    struct Options {
        Options();

        std::string what;   // prefix of the log lines
        std::string group;
        int max_apply_ms;   // 60000
        // Optional. Held while the pending requests are taken and begin
        // runs; the caller holds it while it changes what begin applies and
        // calls Request(). A change made as the turn comes then gets
        // exactly one begin.
        std::mutex *state_mutex;
    };

    // Takes ownership of lock. wait may be empty.
    RollingApplier(RollingLock *lock, const BeginFn &begin,
                   const WaitFn &wait, const Options &options,
                   const LogFn &log);
    ~RollingApplier();

    void Request();             // does not block
    bool IsPending() const;     // requested, and not in effect yet

private:
    void Run();
    bool Stopping() const;
    void Log(RollingApplyLevel level, const std::string &message) const;

    const std::unique_ptr<RollingLock> lock_;
    const BeginFn begin_;
    const WaitFn wait_;
    const Options options_;
    const LogFn log_;

    mutable std::mutex mutex_;
    std::condition_variable cond_;
    bool requested_;
    bool applying_;
    bool stop_;

    std::thread thread_;    // last: uses the members above

    RollingApplier(const RollingApplier &);
    RollingApplier &operator=(const RollingApplier &);
};

#endif  // SRC_ROLLING_APPLY_ROLLING_APPLIER_H_

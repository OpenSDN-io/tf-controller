/*
 * Copyright Contributors to the OpenSDN project
 */

#include <stdlib.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "testing/gunit.h"

#include "rolling_apply/rolling_applier.h"
#include "rolling_apply/test/manual_lock.h"
#include "rolling_apply/zk_lock.h"

namespace {

typedef std::chrono::steady_clock Clock;

int MsSince(Clock::time_point since) {
    return static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::now() - since).count());
}

bool WaitFor(const std::function<bool()> &condition, int timeout_ms = 5000) {
    const Clock::time_point start = Clock::now();
    while (!condition()) {
        if (MsSince(start) > timeout_ms) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
}

class Logs {
public:
    RollingApplier::LogFn Fn() {
        return [this](RollingApplyLevel level, const std::string &message) {
            std::lock_guard<std::mutex> lock(mutex_);
            lines_[level].push_back(message);
        };
    }
    std::vector<std::string> lines(RollingApplyLevel level) {
        std::lock_guard<std::mutex> lock(mutex_);
        return lines_[level];
    }
    bool Has(RollingApplyLevel level, const std::string &text) {
        std::lock_guard<std::mutex> lock(mutex_);
        for (size_t i = 0; i < lines_[level].size(); ++i) {
            if (lines_[level][i].find(text) != std::string::npos) {
                return true;
            }
        }
        return false;
    }

private:
    std::mutex mutex_;
    std::vector<std::string> lines_[ROLLING_APPLY_ERROR + 1];
};

// One host; the test hands out the turns and says when the change is in
// effect.
class RollingApplierTest : public ::testing::Test {
protected:
    RollingApplierTest()
        : lock_(NULL), begun_(0), asked_(false), timeout_ms_(0) {
    }

    virtual void TearDown() {
        Answer(true);
        applier_.reset();
    }

    void Create(const RollingApplier::WaitFn &wait,
                const std::string &group = "",
                std::mutex *state_mutex = NULL) {
        lock_ = new ManualLock();
        RollingApplier::Options options;
        options.what = "test";
        options.group = group;
        options.max_apply_ms = 4321;
        options.state_mutex = state_mutex;
        applier_.reset(new RollingApplier(
            lock_,
            [this]() {
                std::lock_guard<std::mutex> lock(mutex_);
                ++begun_;
            },
            wait, options, logs_.Fn()));
    }
    // With a check that waits for Answer().
    void Create(const std::string &group = "",
                std::mutex *state_mutex = NULL) {
        Create([this](const RollingApplier::StoppingFn &stopping,
                      int timeout_ms, std::string *detail) {
            std::unique_lock<std::mutex> lock(mutex_);
            asked_ = true;
            timeout_ms_ = timeout_ms;
            cond_.notify_all();
            cond_.wait(lock, [this]() { return answered_.get() != NULL; });
            const bool in_effect = *answered_;
            answered_.reset();
            asked_ = false;
            *detail = "said the test";
            return in_effect;
        }, group, state_mutex);
    }
    void Answer(bool in_effect) {
        std::lock_guard<std::mutex> lock(mutex_);
        answered_.reset(new bool(in_effect));
        cond_.notify_all();
    }
    bool WaitUntilChecking() {
        std::unique_lock<std::mutex> lock(mutex_);
        return cond_.wait_for(lock, std::chrono::seconds(5),
                              [this]() { return asked_; });
    }
    int begun() {
        std::lock_guard<std::mutex> lock(mutex_);
        return begun_;
    }
    // No Unlock() for a while.
    bool Holds(int unlocks_so_far) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        return lock_->unlocks() == unlocks_so_far;
    }

    Logs logs_;
    ManualLock *lock_;
    std::unique_ptr<RollingApplier> applier_;
    std::mutex mutex_;
    std::condition_variable cond_;
    int begun_;
    bool asked_;
    std::unique_ptr<bool> answered_;
    int timeout_ms_;
};

// Changes that come while waiting are applied in one turn, kept until the
// change is in effect.
TEST_F(RollingApplierTest, TurnIsKeptUntilTheChangeIsInEffect) {
    Create();
    EXPECT_FALSE(applier_->IsPending());

    applier_->Request();
    ASSERT_TRUE(lock_->WaitUntilAsked());
    applier_->Request();
    applier_->Request();
    EXPECT_TRUE(applier_->IsPending());
    EXPECT_EQ(0, begun());

    lock_->Grant();
    ASSERT_TRUE(WaitUntilChecking());
    EXPECT_EQ(1, begun());
    EXPECT_EQ(4321, timeout_ms_);
    EXPECT_TRUE(Holds(0));
    EXPECT_TRUE(applier_->IsPending());

    Answer(true);
    ASSERT_TRUE(lock_->WaitForUnlocks(1));
    EXPECT_FALSE(applier_->IsPending());
    EXPECT_EQ(1, lock_->locks());
    EXPECT_TRUE(logs_.Has(ROLLING_APPLY_INFO,
                          "test: the turn of this host after"));
    EXPECT_TRUE(logs_.Has(ROLLING_APPLY_INFO, "test: in effect"));
    EXPECT_TRUE(logs_.lines(ROLLING_APPLY_WARN).empty());
}

// Not in effect in time: the turn is given back all the same.
TEST_F(RollingApplierTest, TurnIsGivenBackWhenNotInEffect) {
    Create();
    applier_->Request();
    lock_->Grant();
    ASSERT_TRUE(WaitUntilChecking());
    Answer(false);
    ASSERT_TRUE(lock_->WaitForUnlocks(1));
    EXPECT_FALSE(applier_->IsPending());
    EXPECT_TRUE(logs_.Has(ROLLING_APPLY_WARN, "not in effect"));
    EXPECT_TRUE(logs_.Has(ROLLING_APPLY_WARN, "(said the test)"));
    EXPECT_TRUE(logs_.Has(ROLLING_APPLY_WARN,
                          "the turn goes to the next host"));
}

TEST_F(RollingApplierTest, WithoutACheck) {
    Create(RollingApplier::WaitFn());
    applier_->Request();
    lock_->Grant();
    ASSERT_TRUE(lock_->WaitForUnlocks(1));
    EXPECT_EQ(1, begun());
    EXPECT_FALSE(applier_->IsPending());
}

// A change that comes once begin has run gets a turn of its own.
TEST_F(RollingApplierTest, LaterChangeGetsATurnOfItsOwn) {
    Create();
    applier_->Request();
    lock_->Grant();
    ASSERT_TRUE(WaitUntilChecking());
    applier_->Request();
    Answer(true);
    ASSERT_TRUE(lock_->WaitForUnlocks(1));
    ASSERT_TRUE(lock_->WaitUntilAsked());
    EXPECT_EQ(2, lock_->locks());
    EXPECT_EQ(1, begun());
    EXPECT_TRUE(applier_->IsPending());

    lock_->Grant();
    ASSERT_TRUE(WaitUntilChecking());
    EXPECT_EQ(2, begun());
    Answer(true);
    ASSERT_TRUE(lock_->WaitForUnlocks(2));
    EXPECT_FALSE(applier_->IsPending());
}

// No turn to be had: the change is applied all the same.
TEST_F(RollingApplierTest, GoesAheadWithoutTheTurn) {
    Create();
    applier_->Request();
    lock_->Grant(RollingLock::UNAVAILABLE);
    ASSERT_TRUE(WaitUntilChecking());
    EXPECT_EQ(1, begun());
    EXPECT_TRUE(logs_.Has(ROLLING_APPLY_WARN,
                          "going ahead without the turn"));
    Answer(false);
    ASSERT_TRUE(lock_->WaitForUnlocks(1));
    EXPECT_TRUE(logs_.Has(ROLLING_APPLY_WARN, "not in effect"));
    // There was no turn to pass on.
    EXPECT_FALSE(logs_.Has(ROLLING_APPLY_WARN, "the turn goes"));
}

// A change made under state_mutex as the turn comes: applied in that turn,
// no second one.
TEST_F(RollingApplierTest, ChangeMadeAsTheTurnComesIsAppliedInIt) {
    std::mutex state;
    Create("", &state);
    applier_->Request();
    ASSERT_TRUE(lock_->WaitUntilAsked());
    {
        std::lock_guard<std::mutex> lock(state);
        lock_->Grant();
        // The turn is there; begin waits for the state.
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        EXPECT_EQ(0, begun());
        applier_->Request();
    }
    ASSERT_TRUE(WaitUntilChecking());
    EXPECT_EQ(1, begun());
    Answer(true);
    ASSERT_TRUE(lock_->WaitForUnlocks(1));
    EXPECT_FALSE(applier_->IsPending());
    EXPECT_TRUE(Holds(1));
    EXPECT_EQ(1, lock_->locks());
}

TEST_F(RollingApplierTest, TurnsAreTakenInTheGroup) {
    Create("sc1");
    applier_->Request();
    lock_->Grant();
    ASSERT_TRUE(WaitUntilChecking());
    Answer(true);
    ASSERT_TRUE(lock_->WaitForUnlocks(1));
    EXPECT_EQ(std::vector<std::string>(1, "sc1"), lock_->groups());
    EXPECT_TRUE(logs_.Has(ROLLING_APPLY_INFO,
                          "the turn of this host in group 'sc1'"));
}

TEST_F(RollingApplierTest, LostTurnIsReported) {
    Create(RollingApplier::WaitFn());
    lock_->LoseTheTurn();
    applier_->Request();
    lock_->Grant();
    ASSERT_TRUE(lock_->WaitForUnlocks(1));
    ASSERT_TRUE(WaitFor([this]() {
        return logs_.Has(ROLLING_APPLY_WARN, "lost on purpose");
    }));
    EXPECT_TRUE(logs_.Has(ROLLING_APPLY_WARN,
                          "test: giving the turn back: lost on purpose"));
}

TEST_F(RollingApplierTest, StopsWhileWaitingForTheTurn) {
    Create();
    applier_->Request();
    ASSERT_TRUE(lock_->WaitUntilAsked());
    const Clock::time_point start = Clock::now();
    applier_.reset();
    EXPECT_LT(MsSince(start), 1000);
    EXPECT_EQ(0, begun());
}

TEST_F(RollingApplierTest, StopsWhileChecking) {
    std::atomic<bool> asked(false);
    Create([&](const RollingApplier::StoppingFn &stopping, int timeout_ms,
               std::string *detail) {
        asked = true;
        while (!stopping()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    });
    applier_->Request();
    lock_->Grant();
    ASSERT_TRUE(WaitFor([&]() { return asked.load(); }));
    const Clock::time_point start = Clock::now();
    applier_.reset();   // the lock goes with it
    EXPECT_LT(MsSince(start), 1000);
    // Stopping is no failure of the change.
    EXPECT_TRUE(logs_.lines(ROLLING_APPLY_WARN).empty());
}

// With a ZooKeeper server only: ZK_TEST_SERVERS=host:port. A change takes a
// host 300 ms.
class RollingApplierServerTest : public ::testing::Test {
protected:
    struct Host {
        Clock::time_point begun;
        Clock::time_point done;
        bool finished;
        std::unique_ptr<RollingApplier> applier;
    };

    virtual void SetUp() {
        const char *servers = getenv("ZK_TEST_SERVERS");
        servers_ = servers ? servers : "";
        std::ostringstream path;
        path << "/rolling-apply-test/" << getpid() << "-"
             << Clock::now().time_since_epoch().count();
        path_ = path.str();
    }

    virtual void TearDown() {
        for (size_t i = 0; i < hosts_.size(); ++i) {
            hosts_[i]->applier.reset();
        }
    }

    RollingLock *NewLock(const std::string &member, int max_turn_ms) {
        ZkLock::Options options;
        options.servers = servers_;
        options.path = path_;
        options.member = member;
        options.poll_ms = 20;
        options.connect_timeout_ms = 5000;
        options.max_turn_ms = max_turn_ms;
        options.warn = [this, member](const std::string &message) {
            logs_.Fn()(ROLLING_APPLY_WARN, member + ": " + message);
        };
        return new ZkLock(options);
    }

    RollingApplier::Options ApplierOptions(const std::string &name,
                                           const std::string &group) {
        RollingApplier::Options options;
        options.what = name;
        options.group = group;
        options.max_apply_ms = 5000;
        return options;
    }

    Host *AddHost(const std::string &name, const std::string &group,
                  int max_turn_ms = 120000) {
        Host *host = new Host();
        host->finished = false;
        hosts_.push_back(std::unique_ptr<Host>(host));
        host->applier.reset(new RollingApplier(
            NewLock(name, max_turn_ms),
            [this, host]() {
                std::lock_guard<std::mutex> lock(mutex_);
                host->begun = Clock::now();
            },
            [this, host](const RollingApplier::StoppingFn &stopping,
                         int timeout_ms, std::string *detail) {
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                std::lock_guard<std::mutex> lock(mutex_);
                host->done = Clock::now();
                host->finished = true;
                return true;
            },
            ApplierOptions(name, group), logs_.Fn()));
        return host;
    }

    static bool Overlap(const Host &a, const Host &b) {
        return a.begun < b.done && b.begun < a.done;
    }

    bool AllFinished() {
        std::lock_guard<std::mutex> lock(mutex_);
        for (size_t i = 0; i < hosts_.size(); ++i) {
            if (!hosts_[i]->finished) {
                return false;
            }
        }
        return true;
    }

    std::string servers_;
    std::string path_;
    Logs logs_;
    std::mutex mutex_;
    std::vector<std::unique_ptr<Host> > hosts_;
};

#define SKIP_WITHOUT_SERVER()                                              \
    if (servers_.empty()) {                                                \
        std::cout << "ZK_TEST_SERVERS is not set: skipped" << std::endl;   \
        return;                                                            \
    }

// One at a time within a group, groups side by side.
TEST_F(RollingApplierServerTest, OneAtATimeWithinAGroup) {
    SKIP_WITHOUT_SERVER();
    Host *a1 = AddHost("a1", "a"), *a2 = AddHost("a2", "a"),
        *a3 = AddHost("a3", "a");
    Host *b1 = AddHost("b1", "b"), *b2 = AddHost("b2", "b");
    for (size_t i = 0; i < hosts_.size(); ++i) {
        hosts_[i]->applier->Request();
    }
    ASSERT_TRUE(WaitFor([this]() { return AllFinished(); }, 15000));

    std::lock_guard<std::mutex> lock(mutex_);
    EXPECT_FALSE(Overlap(*a1, *a2));
    EXPECT_FALSE(Overlap(*a1, *a3));
    EXPECT_FALSE(Overlap(*a2, *a3));
    EXPECT_FALSE(Overlap(*b1, *b2));
    // Group b did not wait for group a.
    int across = 0;
    for (Host *a : {a1, a2, a3}) {
        for (Host *b : {b1, b2}) {
            across += Overlap(*a, *b) ? 1 : 0;
        }
    }
    EXPECT_GT(across, 0);
    EXPECT_TRUE(logs_.lines(ROLLING_APPLY_WARN).empty());
}

// x hangs with the turn while its session lives on: y takes the turn away.
TEST_F(RollingApplierServerTest, HungHostLosesItsTurn) {
    SKIP_WITHOUT_SERVER();
    std::mutex mutex;
    std::condition_variable cond;
    bool hung = false;
    bool release = false;
    std::unique_ptr<RollingApplier> x(new RollingApplier(
        NewLock("x", 800),
        [&]() {
            std::unique_lock<std::mutex> lock(mutex);
            hung = true;
            cond.notify_all();
            cond.wait(lock, [&]() { return release; });
        },
        RollingApplier::WaitFn(), ApplierOptions("x", ""), logs_.Fn()));
    x->Request();
    {
        std::unique_lock<std::mutex> lock(mutex);
        ASSERT_TRUE(cond.wait_for(lock, std::chrono::seconds(10),
                                  [&]() { return hung; }));
    }

    const Clock::time_point start = Clock::now();
    AddHost("y", "", 800)->applier->Request();
    ASSERT_TRUE(WaitFor([this]() { return AllFinished(); }, 10000));
    EXPECT_GE(MsSince(start), 800);
    EXPECT_TRUE(logs_.Has(ROLLING_APPLY_WARN, "y: took the turn away from x"));

    // x comes back and learns that it had lost the turn.
    {
        std::lock_guard<std::mutex> lock(mutex);
        release = true;
        cond.notify_all();
    }
    EXPECT_TRUE(WaitFor([this]() {
        return logs_.Has(ROLLING_APPLY_WARN,
                         "x: giving the turn back: it had been taken away");
    }));
    x.reset();
}

}  // namespace

int main(int argc, char **argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}

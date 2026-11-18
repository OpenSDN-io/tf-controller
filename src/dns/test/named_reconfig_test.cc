/*
 * Copyright Contributors to the OpenSDN project
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "testing/gunit.h"

#include "bind/named_reconfig.h"
#include "rolling_apply/test/manual_lock.h"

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

bool FileExists(const std::string &path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0;
}

std::string ReadFile(const std::string &path) {
    std::ifstream file(path.c_str());
    std::stringstream content;
    content << file.rdbuf();
    return content.str();
}

void WriteFile(const std::string &path, const std::string &content) {
    std::ofstream file(path.c_str());
    file << content;
}

class NamedReconfigurerTest : public ::testing::Test {
protected:
    NamedReconfigurerTest() : lock_(NULL) {
    }

    virtual void SetUp() {
        char path[] = "/tmp/named_reconfig_test.XXXXXX";
        ASSERT_TRUE(mkdtemp(path) != NULL);
        dir_ = path;
        live_ = dir_ + "/named.conf";
        told_ = dir_ + "/told";
        WriteFile(live_, "initial\n");
        // "rndc reconfig": notes what named would have loaded.
        command_ = "cat " + live_ + " >> " + told_;
    }

    virtual void TearDown() {
        reconfigurer_.reset();
        ASSERT_EQ(0, system(("rm -rf " + dir_).c_str()));
    }

    void Create() {
        lock_ = new ManualLock();
        reconfigurer_.reset(new NamedReconfigurer(
            lock_, "", [this]() { return command_; }, ready_,
            [this](RollingApplyLevel level, const std::string &message) {
                std::lock_guard<std::mutex> lock(mutex_);
                logs_[level].push_back(message);
            }));
    }

    // As NamedConfig::UpdateNamedConf() does.
    void Change(const std::string &content) {
        std::lock_guard<std::mutex> lock(reconfigurer_->file_mutex());
        WriteFile(live_, content);
        reconfigurer_->Request();
    }

    bool WaitNotPending() {
        return WaitFor([this]() { return !reconfigurer_->IsPending(); });
    }

    bool WaitTold(const std::string &content, int timeout_ms = 5000) {
        return WaitFor([this, content]() {
            return ReadFile(told_) == content;
        }, timeout_ms);
    }

    std::vector<std::string> logs(RollingApplyLevel level) {
        std::lock_guard<std::mutex> lock(mutex_);
        return logs_[level];
    }

    std::string dir_;
    std::string live_;
    std::string told_;
    std::string command_;
    NamedReconfigurer::ReadyFn ready_;   // none by default
    ManualLock *lock_;
    std::unique_ptr<NamedReconfigurer> reconfigurer_;
    std::mutex mutex_;
    std::vector<std::string> logs_[ROLLING_APPLY_ERROR + 1];
};

TEST_F(NamedReconfigurerTest, NamedIsToldOnceAboutTheLatestFile) {
    Create();
    EXPECT_FALSE(reconfigurer_->IsPending());

    Change("one\n");
    ASSERT_TRUE(lock_->WaitUntilAsked());
    Change("two\n");
    Change("three\n");
    EXPECT_TRUE(reconfigurer_->IsPending());
    EXPECT_FALSE(FileExists(told_));

    lock_->Grant();
    ASSERT_TRUE(WaitNotPending());
    EXPECT_EQ("three\n", ReadFile(told_));
    EXPECT_TRUE(logs(ROLLING_APPLY_ERROR).empty());
    EXPECT_TRUE(WaitFor([this]() { return lock_->unlocks() == 1; }));
    EXPECT_EQ(1, lock_->locks());
}

// The file is not written while the command runs; a change written then
// gets a turn of its own.
TEST_F(NamedReconfigurerTest, ChangeDuringReconfigurationIsNext) {
    // A command that runs until the test lets it finish.
    const std::string started = dir_ + "/started";
    const std::string go = dir_ + "/go";
    command_ = "cat " + live_ + " >> " + told_ + "; touch " + started +
        "; while [ ! -e " + go + " ]; do sleep 0.01; done";
    Create();

    Change("one\n");
    lock_->Grant();
    ASSERT_TRUE(WaitFor([&]() { return FileExists(started); }));

    bool written = false;
    std::thread writer([&]() {
        Change("two\n");
        std::lock_guard<std::mutex> lock(mutex_);
        written = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    {
        std::lock_guard<std::mutex> lock(mutex_);
        EXPECT_FALSE(written);
    }
    EXPECT_EQ("one\n", ReadFile(live_));

    WriteFile(go, "");
    writer.join();
    ASSERT_TRUE(lock_->WaitUntilAsked());
    EXPECT_EQ(1, lock_->unlocks());
    lock_->Grant();
    ASSERT_TRUE(WaitNotPending());
    EXPECT_EQ("one\ntwo\n", ReadFile(told_));
    EXPECT_EQ(2, lock_->locks());
}

// The turn comes while a change is being written: one turn, one command.
TEST_F(NamedReconfigurerTest, ChangeWrittenAsTheTurnComesIsToldAtOnce) {
    Create();
    Change("one\n");
    ASSERT_TRUE(lock_->WaitUntilAsked());
    {
        std::lock_guard<std::mutex> file(reconfigurer_->file_mutex());
        lock_->Grant();
        // The turn is there; the command waits for the file.
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        WriteFile(live_, "two\n");
        reconfigurer_->Request();
    }
    ASSERT_TRUE(WaitNotPending());
    EXPECT_EQ("two\n", ReadFile(told_));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_EQ(1, lock_->locks());
    EXPECT_FALSE(reconfigurer_->IsPending());
}

// The command has returned, but named does not answer yet: the turn is kept.
TEST_F(NamedReconfigurerTest, TurnIsKeptUntilNamedAnswers) {
    std::mutex mutex;
    std::condition_variable cond;
    bool asked = false;
    bool answering = false;
    ready_ = [&](const std::function<bool()> &stopping, int timeout_ms,
                 std::string *detail) {
        std::unique_lock<std::mutex> lock(mutex);
        asked = true;
        cond.notify_all();
        cond.wait(lock, [&]() { return answering; });
        return true;
    };
    Create();
    Change("one\n");
    lock_->Grant();
    ASSERT_TRUE(WaitTold("one\n"));
    {
        std::unique_lock<std::mutex> lock(mutex);
        ASSERT_TRUE(cond.wait_for(lock, std::chrono::seconds(5),
                                  [&]() { return asked; }));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(0, lock_->unlocks());
    EXPECT_TRUE(reconfigurer_->IsPending());

    {
        std::lock_guard<std::mutex> lock(mutex);
        answering = true;
        cond.notify_all();
    }
    EXPECT_TRUE(WaitFor([this]() { return lock_->unlocks() == 1; }));
    EXPECT_FALSE(reconfigurer_->IsPending());
    const std::vector<std::string> infos = logs(ROLLING_APPLY_INFO);
    ASSERT_FALSE(infos.empty());
    EXPECT_NE(std::string::npos,
              infos.back().find("named reconfig: in effect"))
        << infos.back();
}

// named does not answer in time: the turn is given back all the same.
TEST_F(NamedReconfigurerTest, TurnIsGivenBackWhenNamedDoesNotAnswer) {
    ready_ = [](const std::function<bool()> &stopping, int timeout_ms,
                std::string *detail) {
        *detail = "test";
        return false;
    };
    Create();
    Change("one\n");
    lock_->Grant();
    EXPECT_TRUE(WaitFor([this]() { return lock_->unlocks() == 1; }));
    EXPECT_EQ("one\n", ReadFile(told_));
    const std::vector<std::string> warnings = logs(ROLLING_APPLY_WARN);
    ASSERT_EQ(1U, warnings.size());
    EXPECT_NE(std::string::npos, warnings[0].find("not in effect"))
        << warnings[0];
    EXPECT_NE(std::string::npos, warnings[0].find("(test)")) << warnings[0];
    EXPECT_TRUE(logs(ROLLING_APPLY_ERROR).empty());
}

// Stopping while named is still silent.
TEST_F(NamedReconfigurerTest, StopsWhileWaitingForNamedToAnswer) {
    std::atomic<bool> asked(false);
    ready_ = [&](const std::function<bool()> &stopping, int timeout_ms,
                 std::string *detail) {
        asked = true;
        while (!stopping()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    };
    Create();
    Change("one\n");
    lock_->Grant();
    ASSERT_TRUE(WaitFor([&]() { return asked.load(); }));
    const Clock::time_point start = Clock::now();
    reconfigurer_.reset();   // the lock goes with it
    EXPECT_LT(MsSince(start), 1000);
    EXPECT_TRUE(logs(ROLLING_APPLY_WARN).empty());
}

// Whatever the lock says, named is told.
TEST_F(NamedReconfigurerTest, GoesAheadWithoutTheTurn) {
    Create();
    Change("one\n");
    lock_->Grant(RollingLock::UNAVAILABLE);
    ASSERT_TRUE(WaitTold("one\n"));
    Change("two\n");
    lock_->Grant(RollingLock::UNAVAILABLE);
    ASSERT_TRUE(WaitTold("one\ntwo\n"));
    ASSERT_TRUE(WaitFor([this]() { return lock_->unlocks() == 2; }));

    const std::vector<std::string> warnings = logs(ROLLING_APPLY_WARN);
    ASSERT_EQ(2U, warnings.size());
    EXPECT_NE(std::string::npos, warnings[0].find("without the turn"))
        << warnings[0];
}

TEST_F(NamedReconfigurerTest, FailedCommandIsReported) {
    command_ = "exit 3";
    Create();
    Change("one\n");
    lock_->Grant();
    ASSERT_TRUE(WaitNotPending());
    const std::vector<std::string> errors = logs(ROLLING_APPLY_ERROR);
    ASSERT_EQ(1U, errors.size());
    EXPECT_NE(std::string::npos, errors[0].find("not applied")) << errors[0];
    EXPECT_NE(std::string::npos, errors[0].find("exit status 3"))
        << errors[0];
    EXPECT_TRUE(WaitFor([this]() { return lock_->unlocks() == 1; }));
}

TEST_F(NamedReconfigurerTest, StopsWhileWaitingForTheTurn) {
    Create();
    Change("one\n");
    ASSERT_TRUE(lock_->WaitUntilAsked());
    const Clock::time_point start = Clock::now();
    reconfigurer_.reset();
    EXPECT_LT(MsSince(start), 1000);
    EXPECT_FALSE(FileExists(told_));
}

// named around "rndc reconfig" on 127.0.0.1: no answers before deaf_ms,
// then each answer delay_ms after its query.
class FakeNamed {
public:
    FakeNamed(int deaf_ms, int delay_ms)
        : fd_(socket(AF_INET, SOCK_DGRAM, 0)), port_(0), queries_(0),
          stop_(false),
          deaf_until_(Clock::now() + std::chrono::milliseconds(deaf_ms)),
          delay_(delay_ms) {
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(addr);
        if (fd_ >= 0 &&
            bind(fd_, reinterpret_cast<struct sockaddr *>(&addr),
                 sizeof(addr)) == 0 &&
            getsockname(fd_, reinterpret_cast<struct sockaddr *>(&addr),
                        &len) == 0) {
            port_ = ntohs(addr.sin_port);
        }
        thread_ = std::thread(&FakeNamed::Run, this);
    }
    ~FakeNamed() {
        stop_ = true;
        thread_.join();
        close(fd_);
    }
    int port() const { return port_; }
    int queries() const { return queries_; }
    size_t ports() {
        std::lock_guard<std::mutex> lock(mutex_);
        return ports_.size();
    }

private:
    struct Query {
        Clock::time_point due;
        std::vector<uint8_t> packet;
        struct sockaddr_in peer;
    };

    void Run() {
        std::deque<Query> queries;
        while (!stop_) {
            struct pollfd pfd = { fd_, POLLIN, 0 };
            if (poll(&pfd, 1, 2) > 0) {
                uint8_t buf[512];
                Query query;
                socklen_t len = sizeof(query.peer);
                ssize_t n = recvfrom(fd_, buf, sizeof(buf), 0,
                    reinterpret_cast<struct sockaddr *>(&query.peer), &len);
                if (n >= 12) {
                    ++queries_;
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        ports_.insert(ntohs(query.peer.sin_port));
                    }
                    query.packet.assign(buf, buf + n);
                    query.packet[2] |= 0x80;    // a response
                    query.due = std::max(
                        Clock::now() + std::chrono::milliseconds(delay_),
                        deaf_until_);
                    queries.push_back(query);
                }
            }
            const Clock::time_point now = Clock::now();
            while (!queries.empty() && queries.front().due <= now) {
                const Query &query = queries.front();
                sendto(fd_, &query.packet[0], query.packet.size(), 0,
                       reinterpret_cast<const struct sockaddr *>(&query.peer),
                       sizeof(query.peer));
                queries.pop_front();
            }
        }
    }

    int fd_;
    int port_;
    std::atomic<int> queries_;
    std::mutex mutex_;
    std::set<uint16_t> ports_;
    std::atomic<bool> stop_;
    const Clock::time_point deaf_until_;
    const int delay_;
    std::thread thread_;
};

bool Never() {
    return false;
}

TEST(NamedReadyTest, AnswersAtOnce) {
    FakeNamed named(0, 0);
    ASSERT_NE(0, named.port());
    std::string detail;
    const Clock::time_point start = Clock::now();
    EXPECT_TRUE(NamedReconfigurer::WaitUntilAnswering(
        "127.0.0.1", named.port(), 10000, &Never, &detail));
    EXPECT_LT(MsSince(start), 2000);
    EXPECT_GT(named.queries(), 0);
}

// Every round comes from new source ports.
TEST(NamedReadyTest, NewPortsEveryRound) {
    FakeNamed named(0, 0);
    std::string detail;
    EXPECT_TRUE(NamedReconfigurer::WaitUntilAnswering(
        "127.0.0.1", named.port(), 10000, &Never, &detail));
    EXPECT_GE(named.queries(), 48);
    EXPECT_GT(named.ports(), 16U);
}

TEST(NamedReadyTest, WaitsWhileNamedIsDeaf) {
    FakeNamed named(800, 0);
    std::string detail;
    const Clock::time_point start = Clock::now();
    EXPECT_TRUE(NamedReconfigurer::WaitUntilAnswering(
        "127.0.0.1", named.port(), 10000, &Never, &detail));
    EXPECT_GE(MsSince(start), 800);
    EXPECT_LT(MsSince(start), 4000);
}

TEST(NamedReadyTest, SlowAnswersAreNotEnough) {
    FakeNamed named(0, 250);
    std::string detail;
    const Clock::time_point start = Clock::now();
    EXPECT_FALSE(NamedReconfigurer::WaitUntilAnswering(
        "127.0.0.1", named.port(), 1000, &Never, &detail));
    EXPECT_GE(MsSince(start), 1000);
    EXPECT_LT(MsSince(start), 4000);
    EXPECT_NE(std::string::npos, detail.find("still slow")) << detail;
}

TEST(NamedReadyTest, NothingListens) {
    int port;
    {
        FakeNamed gone(0, 0);
        port = gone.port();
    }
    std::string detail;
    const Clock::time_point start = Clock::now();
    EXPECT_FALSE(NamedReconfigurer::WaitUntilAnswering(
        "127.0.0.1", port, 30000, &Never, &detail));
    EXPECT_LT(MsSince(start), 5000);
    EXPECT_NE(std::string::npos, detail.find("nothing answers")) << detail;
}

TEST(NamedReadyTest, Stopping) {
    FakeNamed named(10000, 0);
    const Clock::time_point start = Clock::now();
    std::string detail;
    EXPECT_FALSE(NamedReconfigurer::WaitUntilAnswering(
        "127.0.0.1", named.port(), 30000,
        [&]() { return MsSince(start) > 200; }, &detail));
    EXPECT_LT(MsSince(start), 2000);
    EXPECT_EQ("stopped", detail);
}

TEST(NamedReadyTest, NotAnAddress) {
    std::string detail;
    EXPECT_FALSE(NamedReconfigurer::WaitUntilAnswering(
        "localhost", 53, 1000, &Never, &detail));
    EXPECT_FALSE(detail.empty());
}

// The real lock, and no ZooKeeper: named is told after the time a
// connection is waited for.
TEST_F(NamedReconfigurerTest, ZooKeeperOutOfReach) {
    ZkLock::Options options;
    options.servers = "127.0.0.1:1";
    options.path = "/rolling-apply/test";
    options.connect_timeout_ms = 300;
    reconfigurer_.reset(new NamedReconfigurer(
        new ZkLock(options), "", [this]() { return command_; },
        NamedReconfigurer::ReadyFn(), NamedReconfigurer::LogFn()));
    const Clock::time_point start = Clock::now();
    Change("one\n");
    ASSERT_TRUE(WaitTold("one\n"));
    EXPECT_GE(MsSince(start), 250);
}

}  // namespace

int main(int argc, char **argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}

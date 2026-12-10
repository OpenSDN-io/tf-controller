/*
 * Copyright Contributors to the OpenSDN project
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>
#include <zookeeper/zookeeper.h>

#include <chrono>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "testing/gunit.h"

#include "rolling_apply/zk_lock.h"

namespace {

typedef std::chrono::steady_clock Clock;
typedef std::pair<RollingLock::Result, std::string> Outcome;

int MsSince(Clock::time_point since) {
    return static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::now() - since).count());
}

std::vector<std::string> Strings(const std::string &a = "",
                                 const std::string &b = "") {
    std::vector<std::string> strings;
    if (!a.empty()) strings.push_back(a);
    if (!b.empty()) strings.push_back(b);
    return strings;
}

TEST(ZkLockQueueTest, LowestSequenceNumbersComeFirst) {
    std::vector<std::string> children;
    children.push_back("ctrl3-0000000012");
    children.push_back("ctrl-1-0000000010");    // a dash in the host name
    children.push_back("ctrl2-0000000011");
    children.push_back("not-a-member");
    children.push_back("ctrl4-12");

    std::vector<std::string> ahead;
    EXPECT_TRUE(ZkLock::Ahead(children, "ctrl3-0000000012", &ahead));
    EXPECT_EQ(Strings("ctrl-1-0000000010", "ctrl2-0000000011"), ahead);
    EXPECT_TRUE(ZkLock::Ahead(children, "ctrl2-0000000011", &ahead));
    EXPECT_EQ(Strings("ctrl-1-0000000010"), ahead);
    EXPECT_TRUE(ZkLock::Ahead(children, "ctrl-1-0000000010", &ahead));
    EXPECT_TRUE(ahead.empty());
    EXPECT_FALSE(ZkLock::Ahead(children, "ctrl5-0000000013", &ahead));

    EXPECT_EQ("ctrl-1", ZkLock::Member("ctrl-1-0000000010"));
}

TEST(ZkLockQueueTest, NodeNames) {
    EXPECT_EQ("ctrl1.example.com", ZkLock::NodeName("ctrl1.example.com"));
    EXPECT_EQ("default-domain:sc-1", ZkLock::NodeName("default-domain:sc-1"));
    EXPECT_EQ("a_b_c", ZkLock::NodeName("a/b c"));
    EXPECT_EQ("x__", ZkLock::NodeName("x\xd0\xb9"));
    EXPECT_EQ("_", ZkLock::NodeName(""));
    EXPECT_EQ("_.", ZkLock::NodeName("."));
    EXPECT_EQ("_..", ZkLock::NodeName(".."));
}

TEST(ZkLockQueueTest, AQueuePerGroup) {
    ZkLock::Options options;
    options.path = "/rolling-apply/x";
    ZkLock lock(options);
    EXPECT_EQ("/rolling-apply/x/default", lock.QueuePath(""));
    EXPECT_EQ("/rolling-apply/x/sc1", lock.QueuePath("sc1"));
    EXPECT_EQ("/rolling-apply/x/sc_1", lock.QueuePath("sc/1"));
}

// The client library gives up on a server that does not answer after 2/3 of
// the session timeout; the connection is waited for longer than that.
TEST(ZkLockQueueTest, DefaultsGetPastAServerThatDoesNotAnswer) {
    ZkLock::Options options;
    EXPECT_GT(options.connect_timeout_ms,
              options.session_timeout_ms * 2 / 3 + 1000);
}

ZkLock::Options TestOptions(const std::string &servers,
                            const std::string &path,
                            const std::string &member) {
    ZkLock::Options options;
    options.servers = servers;
    options.path = path;
    options.member = member;
    options.poll_ms = 20;
    options.connect_timeout_ms = 500;
    return options;
}

TEST(ZkLockTest, NoServer) {
    ZkLock lock(TestOptions("127.0.0.1:1", "/rolling-apply/test", "a"));
    const Clock::time_point start = Clock::now();
    std::string detail;
    EXPECT_EQ(RollingLock::UNAVAILABLE, lock.Lock("", &detail));
    EXPECT_LT(MsSince(start), 2000);
    EXPECT_NE(std::string::npos, detail.find("no connection")) << detail;
    EXPECT_TRUE(lock.Unlock(&detail));
}

TEST(ZkLockTest, CancelWhileConnecting) {
    ZkLock::Options options =
        TestOptions("127.0.0.1:1", "/rolling-apply/test", "a");
    options.connect_timeout_ms = 10000;
    ZkLock lock(options);
    std::thread cancel([&lock]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        lock.Cancel();
    });
    const Clock::time_point start = Clock::now();
    std::string detail;
    EXPECT_EQ(RollingLock::CANCELLED, lock.Lock("", &detail));
    EXPECT_LT(MsSince(start), 2000);
    cancel.join();
    EXPECT_EQ(RollingLock::CANCELLED, lock.Lock("", &detail));
    lock.Unlock(&detail);
}

// With a ZooKeeper server only: ZK_TEST_SERVERS=host:port.
class ZkLockServerTest : public ::testing::Test {
protected:
    virtual void SetUp() {
        const char *servers = getenv("ZK_TEST_SERVERS");
        servers_ = servers ? servers : "";
        std::ostringstream path;
        path << "/rolling-apply-test/" << getpid() << "-"
             << Clock::now().time_since_epoch().count();
        path_ = path.str();
    }

    ZkLock *NewLock(const std::string &member, int max_turn_ms = 120000) {
        ZkLock::Options options = TestOptions(servers_, path_, member);
        options.connect_timeout_ms = 5000;
        options.max_turn_ms = max_turn_ms;
        options.warn = [this](const std::string &message) {
            std::lock_guard<std::mutex> lock(mutex_);
            warnings_.push_back(message);
        };
        return new ZkLock(options);
    }

    static std::future<Outcome> LockAsync(ZkLock *lock,
                                          const std::string &group = "") {
        return std::async(std::launch::async, [lock, group]() {
            std::string detail;
            RollingLock::Result result = lock->Lock(group, &detail);
            return Outcome(result, detail);
        });
    }

    std::vector<std::string> warnings() {
        std::lock_guard<std::mutex> lock(mutex_);
        return warnings_;
    }

    static bool Waiting(std::future<Outcome> *outcome) {
        return outcome->wait_for(std::chrono::milliseconds(300)) ==
            std::future_status::timeout;
    }

    std::string servers_;
    std::string path_;
    std::mutex mutex_;
    std::vector<std::string> warnings_;
};

#define SKIP_WITHOUT_SERVER()                                              \
    if (servers_.empty()) {                                                \
        std::cout << "ZK_TEST_SERVERS is not set: skipped" << std::endl;   \
        return;                                                            \
    }

TEST_F(ZkLockServerTest, FirstComeFirstServed) {
    SKIP_WITHOUT_SERVER();
    std::unique_ptr<ZkLock> a(NewLock("a")), b(NewLock("b")), c(NewLock("c"));

    std::string detail;
    ASSERT_EQ(RollingLock::ACQUIRED, a->Lock("", &detail));
    EXPECT_EQ("", detail);
    std::future<Outcome> b_outcome = LockAsync(b.get());
    EXPECT_TRUE(Waiting(&b_outcome));
    std::future<Outcome> c_outcome = LockAsync(c.get());
    EXPECT_TRUE(Waiting(&c_outcome));

    EXPECT_TRUE(a->Unlock(&detail));
    EXPECT_EQ(Outcome(RollingLock::ACQUIRED, "waited for a"), b_outcome.get());
    EXPECT_TRUE(Waiting(&c_outcome));

    EXPECT_TRUE(b->Unlock(&detail));
    EXPECT_EQ(Outcome(RollingLock::ACQUIRED, "waited for a, b"),
              c_outcome.get());
    EXPECT_TRUE(c->Unlock(&detail));
    EXPECT_EQ("", detail);

    EXPECT_EQ(RollingLock::ACQUIRED, b->Lock("", &detail));
    EXPECT_TRUE(b->Unlock(&detail));
    EXPECT_TRUE(warnings().empty());
}

TEST_F(ZkLockServerTest, GroupsDoNotWaitForEachOther) {
    SKIP_WITHOUT_SERVER();
    std::unique_ptr<ZkLock> a1(NewLock("a1")), a2(NewLock("a2")),
        b1(NewLock("b1"));

    std::string detail;
    ASSERT_EQ(RollingLock::ACQUIRED, a1->Lock("a", &detail));
    std::future<Outcome> a2_outcome = LockAsync(a2.get(), "a");
    EXPECT_TRUE(Waiting(&a2_outcome));
    EXPECT_EQ(RollingLock::ACQUIRED, b1->Lock("b", &detail));
    EXPECT_EQ("", detail);
    EXPECT_TRUE(Waiting(&a2_outcome));

    EXPECT_TRUE(a1->Unlock(&detail));
    EXPECT_EQ(Outcome(RollingLock::ACQUIRED, "waited for a1"),
              a2_outcome.get());
    EXPECT_TRUE(a2->Unlock(&detail));
    EXPECT_TRUE(b1->Unlock(&detail));
}

// a keeps its session but never gives the turn back: b or c takes it away
// after max_turn_ms.
TEST_F(ZkLockServerTest, TurnKeptTooLongIsTakenAway) {
    SKIP_WITHOUT_SERVER();
    std::unique_ptr<ZkLock> a(NewLock("a", 600)), b(NewLock("b", 600)),
        c(NewLock("c", 600));

    std::string detail;
    ASSERT_EQ(RollingLock::ACQUIRED, a->Lock("", &detail));
    std::future<Outcome> c_outcome;
    Clock::time_point start = Clock::now();
    Outcome b_got;
    {
        std::future<Outcome> b_outcome = LockAsync(b.get());
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        c_outcome = LockAsync(c.get());
        b_got = b_outcome.get();
    }
    EXPECT_GE(MsSince(start), 600);
    EXPECT_LT(MsSince(start), 3000);
    EXPECT_EQ(RollingLock::ACQUIRED, b_got.first);
    EXPECT_EQ(0U, b_got.second.find("waited for a")) << b_got.second;
    ASSERT_EQ(1U, warnings().size());
    EXPECT_NE(std::string::npos,
              warnings()[0].find("took the turn away from a"))
        << warnings()[0];

    // c saw a, then b at the head, each for less than max_turn_ms.
    EXPECT_TRUE(Waiting(&c_outcome));
    EXPECT_TRUE(b->Unlock(&detail));
    const Outcome c_got = c_outcome.get();
    EXPECT_EQ(RollingLock::ACQUIRED, c_got.first);
    EXPECT_EQ(0U, c_got.second.find("waited for a, b")) << c_got.second;
    EXPECT_NE(std::string::npos,
              (b_got.second + c_got.second).find("took the turn away from a"));

    EXPECT_FALSE(a->Unlock(&detail));
    EXPECT_EQ("it had been taken away by the hosts waiting for it", detail);
    EXPECT_TRUE(c->Unlock(&detail));
}

// A server of the list takes connections and answers nothing (its host is
// down, as the client sees it), and the client library tries it first.
TEST_F(ZkLockServerTest, ServerThatDoesNotAnswerIsPassed) {
    SKIP_WITHOUT_SERVER();
    const int silent = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    ASSERT_EQ(0, bind(silent, reinterpret_cast<struct sockaddr *>(&addr),
                      sizeof(addr)));
    ASSERT_EQ(0, listen(silent, 16));
    ASSERT_EQ(0, getsockname(silent, reinterpret_cast<struct sockaddr *>(&addr),
                             &len));
    std::ostringstream servers;
    servers << "127.0.0.1:" << ntohs(addr.sin_port) << "," << servers_;

    // The defaults scaled down: 2/3 of 4 s spent on the silent server.
    ZkLock::Options options = TestOptions(servers.str(), path_, "a");
    options.session_timeout_ms = 4000;
    options.connect_timeout_ms = 4000;
    zoo_deterministic_conn_order(1);
    ZkLock lock(options);
    std::string detail;
    const Clock::time_point start = Clock::now();
    EXPECT_EQ(RollingLock::ACQUIRED, lock.Lock("", &detail)) << detail;
    EXPECT_GE(MsSince(start), 2000);
    EXPECT_TRUE(lock.Unlock(&detail));
    zoo_deterministic_conn_order(0);
    close(silent);
}

}  // namespace

int main(int argc, char **argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}

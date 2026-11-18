/*
 * Copyright Contributors to the OpenSDN project
 */

#ifndef SRC_ROLLING_APPLY_ZK_LOCK_H_
#define SRC_ROLLING_APPLY_ZK_LOCK_H_

#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

typedef struct _zhandle zhandle_t;

// Turns of the hosts of a group: hosts that must not be disrupted at the
// same time. Groups do not wait for each other.
class RollingLock {
public:
    enum Result {
        ACQUIRED,
        UNAVAILABLE,    // no turn to be had: the caller goes ahead anyway
        CANCELLED,
    };

    virtual ~RollingLock() {}

    virtual Result Lock(const std::string &group, std::string *detail) = 0;
    // To be called after every Lock(). False if the turn may have ended
    // before; detail says why.
    virtual bool Unlock(std::string *detail) = 0;
    // Makes the current and every later Lock() return CANCELLED. Any thread.
    virtual void Cancel() = 0;
};

// The ZooKeeper lock recipe, polled every poll_ms rather than watched.
// Lock() opens a session and creates the ephemeral sequential znode
// <path>/<group>/<member>-<sequence>; the lowest one has the turn. Unlock()
// closes the session, which removes the znode.
//
// A turn that is not given back ends when the holder's session expires, or
// is taken away by the hosts behind it once they have seen it at the head
// for max_turn_ms. Any ZooKeeper error makes Lock() return UNAVAILABLE.
// Lock() and Unlock() are called from one thread.
class ZkLock : public RollingLock {
public:
    struct Options {
        Options();

        std::string servers;        // "host1:port1,host2:port2"
        std::string path;
        std::string member;         // this host
        int max_turn_ms;            // 120000, the same on all hosts
        int poll_ms;                // 500
        // The client library gives up on a server that does not answer
        // after 2/3 of the session timeout; this gets past one such server.
        int connect_timeout_ms;     // 10000
        int session_timeout_ms;     // 10000
        // Told when this host takes the turn away from another one.
        std::function<void(const std::string &)> warn;
    };

    explicit ZkLock(const Options &options);
    virtual ~ZkLock();

    virtual Result Lock(const std::string &group, std::string *detail);
    virtual bool Unlock(std::string *detail);
    virtual void Cancel();

    // <path>/<group>, "default" for the group "".
    std::string QueuePath(const std::string &group) const;

    // name fit for a znode name: '/', blanks and non-ASCII become '_'.
    static std::string NodeName(const std::string &name);
    // The znodes ahead of node, first in line first. False if node is not
    // among children.
    static bool Ahead(const std::vector<std::string> &children,
                      const std::string &node,
                      std::vector<std::string> *ahead);
    // "member-0000000042" -> "member".
    static std::string Member(const std::string &node);

private:
    Result Wait(std::string *detail);
    Result Fail(const std::string &what, int rc, std::string *detail);
    bool Sleep(int ms);     // false if cancelled
    void Close();

    Options options_;
    zhandle_t *zh_;
    std::string queue_;
    std::string node_;

    std::mutex mutex_;
    std::condition_variable cond_;
    bool cancelled_;

    ZkLock(const ZkLock &);
    ZkLock &operator=(const ZkLock &);
};

#endif  // SRC_ROLLING_APPLY_ZK_LOCK_H_

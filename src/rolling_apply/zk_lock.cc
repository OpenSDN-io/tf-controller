/*
 * Copyright Contributors to the OpenSDN project
 */

#include "rolling_apply/zk_lock.h"

#include <zookeeper/zookeeper.h>

#include <algorithm>
#include <chrono>
#include <sstream>
#include <utility>

namespace {

typedef std::chrono::steady_clock Clock;

std::once_flag g_quiet_once;

void IgnoreEvent(zhandle_t *, int, int, const char *, void *) {
}

// "member-0000000042" -> 42; -1 if there is no sequence number.
long long Sequence(const std::string &name) {
    const std::string::size_type dash = name.rfind('-');
    if (dash == std::string::npos || name.size() - dash - 1 != 10) {
        return -1;
    }
    long long sequence = 0;
    for (std::string::size_type i = dash + 1; i < name.size(); ++i) {
        if (name[i] < '0' || name[i] > '9') {
            return -1;
        }
        sequence = sequence * 10 + (name[i] - '0');
    }
    return sequence;
}

std::string Join(const std::vector<std::string> &items,
                 const std::string &separator = ", ") {
    std::string joined;
    for (size_t i = 0; i < items.size(); ++i) {
        joined += (i == 0 ? "" : separator) + items[i];
    }
    return joined;
}

}  // namespace

ZkLock::Options::Options()
    : max_turn_ms(120000), poll_ms(500), connect_timeout_ms(10000),
      session_timeout_ms(10000) {
}

ZkLock::ZkLock(const Options &options)
    : options_(options), zh_(NULL), cancelled_(false) {
    options_.member = options_.member.empty() ?
        "unknown" : NodeName(options_.member);
}

ZkLock::~ZkLock() {
    Close();
}

std::string ZkLock::NodeName(const std::string &name) {
    std::string node(name);
    for (std::string::iterator c = node.begin(); c != node.end(); ++c) {
        const unsigned char u = static_cast<unsigned char>(*c);
        if (u <= ' ' || u >= 0x7f || *c == '/') {
            *c = '_';
        }
    }
    if (node.empty() || node == "." || node == "..") {
        node = "_" + node;
    }
    return node;
}

std::string ZkLock::QueuePath(const std::string &group) const {
    return options_.path + "/" + NodeName(group.empty() ? "default" : group);
}

std::string ZkLock::Member(const std::string &node) {
    return node.substr(0, node.rfind('-'));
}

bool ZkLock::Ahead(const std::vector<std::string> &children,
                   const std::string &node,
                   std::vector<std::string> *ahead) {
    const long long own = Sequence(node);
    bool found = false;
    std::vector<std::pair<long long, std::string> > queue;
    for (size_t i = 0; i < children.size(); ++i) {
        if (children[i] == node) {
            found = true;
            continue;
        }
        const long long sequence = Sequence(children[i]);
        if (sequence >= 0 && sequence < own) {
            queue.push_back(std::make_pair(sequence, children[i]));
        }
    }
    std::sort(queue.begin(), queue.end());
    ahead->clear();
    for (size_t i = 0; i < queue.size(); ++i) {
        ahead->push_back(queue[i].second);
    }
    return found && own >= 0;
}

RollingLock::Result ZkLock::Lock(const std::string &group,
                                 std::string *detail) {
    detail->clear();
    // A Lock() without Unlock(): leave the old place first.
    Close();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (cancelled_) {
            return CANCELLED;
        }
    }
    // Otherwise the client library logs to stderr several times a second
    // while the servers are out of reach.
    std::call_once(g_quiet_once, []() {
        zoo_set_debug_level(static_cast<ZooLogLevel>(0));
    });

    zh_ = zookeeper_init(options_.servers.c_str(), &IgnoreEvent,
                         options_.session_timeout_ms, NULL, NULL, 0);
    if (zh_ == NULL) {
        *detail = "cannot use the ZooKeeper servers '" + options_.servers +
            "'";
        return UNAVAILABLE;
    }
    const Clock::time_point start = Clock::now();
    while (zoo_state(zh_) != ZOO_CONNECTED_STATE) {
        if (Clock::now() - start >=
            std::chrono::milliseconds(options_.connect_timeout_ms)) {
            Close();
            std::ostringstream out;
            out << "no connection to ZooKeeper " << options_.servers
                << " within " << options_.connect_timeout_ms << " ms";
            *detail = out.str();
            return UNAVAILABLE;
        }
        if (!Sleep(20)) {
            Close();
            return CANCELLED;
        }
    }

    queue_ = QueuePath(group);
    std::string::size_type slash = 0;
    do {
        slash = queue_.find('/', slash + 1);
        const std::string parent = queue_.substr(0, slash);
        const int rc = zoo_create(zh_, parent.c_str(), NULL, -1,
                                  &ZOO_OPEN_ACL_UNSAFE, 0, NULL, 0);
        if (rc != ZOK && rc != ZNODEEXISTS) {
            return Fail("cannot create " + parent, rc, detail);
        }
    } while (slash != std::string::npos);

    const std::string prefix = queue_ + "/" + options_.member + "-";
    std::vector<char> created(prefix.size() + 32);
    const int rc = zoo_create(zh_, prefix.c_str(), NULL, -1,
                              &ZOO_OPEN_ACL_UNSAFE,
                              ZOO_EPHEMERAL | ZOO_SEQUENCE, &created[0],
                              static_cast<int>(created.size()));
    if (rc != ZOK) {
        return Fail("cannot join the queue " + queue_, rc, detail);
    }
    node_ = std::string(&created[0]).substr(queue_.size() + 1);
    return Wait(detail);
}

RollingLock::Result ZkLock::Wait(std::string *detail) {
    std::vector<std::string> waited_for;
    std::vector<std::string> taken_from;
    // The znode at the head of the queue, and since when it is seen there.
    std::string head;
    Clock::time_point head_since;
    for (;;) {
        struct String_vector names = { 0, NULL };
        const int rc = zoo_get_children(zh_, queue_.c_str(), 0, &names);
        if (rc != ZOK) {
            return Fail("cannot read the queue " + queue_, rc, detail);
        }
        const std::vector<std::string> children(names.data,
                                                names.data + names.count);
        deallocate_String_vector(&names);

        std::vector<std::string> ahead;
        if (!Ahead(children, node_, &ahead)) {
            return Fail("lost the place in the queue " + queue_, ZNONODE,
                        detail);
        }
        if (ahead.empty()) {
            std::vector<std::string> parts;
            if (!waited_for.empty()) {
                parts.push_back("waited for " + Join(waited_for));
            }
            if (!taken_from.empty()) {
                parts.push_back("took the turn away from " +
                                Join(taken_from));
            }
            *detail = Join(parts, "; ");
            return ACQUIRED;
        }
        if (waited_for.empty()) {
            for (size_t i = 0; i < ahead.size(); ++i) {
                waited_for.push_back(Member(ahead[i]));
            }
        }

        const Clock::time_point now = Clock::now();
        if (ahead[0] != head) {
            head = ahead[0];
            head_since = now;
        } else if (now - head_since >=
                   std::chrono::milliseconds(options_.max_turn_ms)) {
            // Alive enough to keep its session, not to give the turn back.
            const int deleted =
                zoo_delete(zh_, (queue_ + "/" + head).c_str(), -1);
            if (deleted == ZOK) {
                taken_from.push_back(Member(head));
                if (options_.warn) {
                    std::ostringstream out;
                    out << "took the turn away from " << Member(head) << " ("
                        << queue_ << "/" << head << "): it has kept it for "
                        << "more than " << options_.max_turn_ms << " ms";
                    options_.warn(out.str());
                }
            } else if (deleted != ZNONODE) {
                return Fail("cannot take the turn away from " +
                            Member(head), deleted, detail);
            }
            head.clear();
            continue;
        }
        if (!Sleep(options_.poll_ms)) {
            Close();
            return CANCELLED;
        }
    }
}

RollingLock::Result ZkLock::Fail(const std::string &what, int rc,
                                 std::string *detail) {
    *detail = what + ": " + zerror(rc);
    Close();
    return UNAVAILABLE;
}

bool ZkLock::Unlock(std::string *detail) {
    detail->clear();
    bool kept = true;
    if (zh_ != NULL && !node_.empty()) {
        struct Stat stat;
        const int rc = zoo_exists(zh_, (queue_ + "/" + node_).c_str(), 0,
                                  &stat);
        if (rc == ZNONODE) {
            kept = false;
            *detail = "it had been taken away by the hosts waiting for it";
        } else if (zoo_state(zh_) == ZOO_EXPIRED_SESSION_STATE) {
            kept = false;
            *detail = "it had gone with the ZooKeeper session, which expired";
        } else if (rc != ZOK) {
            kept = false;
            *detail = std::string("no answer from ZooKeeper (") +
                zerror(rc) + ")";
        }
    }
    Close();
    return kept;
}

void ZkLock::Cancel() {
    std::lock_guard<std::mutex> lock(mutex_);
    cancelled_ = true;
    cond_.notify_all();
}

bool ZkLock::Sleep(int ms) {
    std::unique_lock<std::mutex> lock(mutex_);
    return !cond_.wait_for(lock, std::chrono::milliseconds(ms),
                           [this]() { return cancelled_; });
}

void ZkLock::Close() {
    if (zh_ != NULL) {
        zookeeper_close(zh_);
        zh_ = NULL;
    }
    queue_.clear();
    node_.clear();
}

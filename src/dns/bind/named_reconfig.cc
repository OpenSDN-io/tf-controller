/*
 * Copyright Contributors to the OpenSDN project
 */

#include "bind/named_reconfig.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <sstream>
#include <thread>
#include <vector>

#include "rolling_apply/zk_lock.h"

namespace {

const char kQueuePath[] = "/rolling-apply/dns-named-reconfig";
// Wait for named to answer again after the command.
const int kReadyTimeoutMs = 30000;
// Longer than a turn that goes well: rndc gives up after 60 s, plus the
// wait for named.
const int kMaxTurnMs = 120000;

// WaitUntilAnswering(): a round of kReadyFlows queries every kReadyRoundMs,
// each from a new socket; named is ready after kReadyRounds rounds in a row
// answered within kReadyPromptMs.
const int kReadyFlows = 16;
const int kReadyRoundMs = 100;
const int kReadyPromptMs = 100;
const int kReadyRounds = 3;
const int kReadyRefusedMs = 1000;

typedef std::chrono::steady_clock Clock;

int MsSince(Clock::time_point since) {
    return static_cast<int>(std::chrono::duration_cast<
        std::chrono::milliseconds>(Clock::now() - since).count());
}

// "version.bind TXT CH": named answers it itself.
size_t BuildVersionQuery(uint16_t id, uint8_t *buf) {
    static const uint8_t question[] = {
        7, 'v', 'e', 'r', 's', 'i', 'o', 'n', 4, 'b', 'i', 'n', 'd', 0,
        0, 16,      // TXT
        0, 3,       // CH
    };
    memset(buf, 0, 12);
    buf[0] = static_cast<uint8_t>(id >> 8);
    buf[1] = static_cast<uint8_t>(id & 0xff);
    buf[5] = 1;     // one question
    memcpy(buf + 12, question, sizeof(question));
    return 12 + sizeof(question);
}

struct Sockets {
    ~Sockets() {
        for (size_t i = 0; i < fds.size(); ++i) {
            close(fds[i]);
        }
    }
    // Up to n UDP sockets connected to to; false if not even one.
    bool Open(const struct sockaddr_in &to, int n) {
        for (int i = 0; i < n; ++i) {
            int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
                            0);
            if (fd < 0) {
                break;
            }
            // Connected, so that ECONNREFUSED is reported.
            if (connect(fd, reinterpret_cast<const struct sockaddr *>(&to),
                        sizeof(to)) != 0) {
                close(fd);
                break;
            }
            fds.push_back(fd);
        }
        return !fds.empty();
    }
    std::vector<int> fds;
};

// 1 if the answer with id has arrived on fd, -1 if nothing listens there,
// 0 otherwise.
int ReadAnswers(int fd, uint16_t id) {
    uint8_t buf[512];
    for (;;) {
        ssize_t len = recv(fd, buf, sizeof(buf), 0);
        if (len < 0) {
            if (errno == EINTR) {
                continue;
            }
            return errno == ECONNREFUSED ? -1 : 0;
        }
        if (len >= 12 && (buf[2] & 0x80) != 0 &&
            ((buf[0] << 8) | buf[1]) == id) {
            return 1;
        }
    }
}

}  // namespace

NamedReconfigurer::NamedReconfigurer(RollingLock *lock,
                                     const std::string &group,
                                     const CommandFn &command,
                                     const ReadyFn &ready, const LogFn &log)
    : command_(command), log_(log) {
    RollingApplier::Options options;
    options.what = "named reconfig";
    options.group = group;
    options.max_apply_ms = kReadyTimeoutMs;
    options.state_mutex = &file_mutex_;
    applier_.reset(new RollingApplier(lock, [this]() { Begin(); }, ready,
                                      options, log));
}

NamedReconfigurer::~NamedReconfigurer() {
    applier_.reset();   // stops the thread before the members it uses go
}

NamedReconfigurer *NamedReconfigurer::Create(
        const std::string &zookeeper_servers, const std::string &group,
        const std::string &hostname, int named_port,
        const CommandFn &command, const LogFn &log) {
    ZkLock::Options options;
    options.servers = zookeeper_servers;
    options.path = kQueuePath;
    options.member = hostname;
    options.max_turn_ms = kMaxTurnMs;
    options.warn = [log](const std::string &message) {
        if (log) {
            log(ROLLING_APPLY_WARN, "named reconfig: " + message);
        }
    };
    ReadyFn ready;
    if (named_port > 0) {
        ready = [named_port](const RollingApplier::StoppingFn &stopping,
                             int timeout_ms, std::string *detail) {
            return WaitUntilAnswering("127.0.0.1", named_port, timeout_ms,
                                      stopping, detail);
        };
    }
    return new NamedReconfigurer(new ZkLock(options), group, command, ready,
                                 log);
}

void NamedReconfigurer::Request() {
    applier_->Request();
}

bool NamedReconfigurer::IsPending() const {
    return applier_->IsPending();
}

void NamedReconfigurer::Begin() {
    // file_mutex_ is held by the applier.
    sync();
    const Clock::time_point start = Clock::now();
    const std::string command = command_();
    const int status = system(command.c_str());
    std::ostringstream message;
    if (status == 0) {
        message << "named reconfigured in " << MsSince(start) << " ms";
        Log(ROLLING_APPLY_INFO, message.str());
    } else {
        message << "configuration not applied: '" << command << "' failed";
        if (status != -1 && WIFEXITED(status)) {
            message << " with exit status " << WEXITSTATUS(status);
        }
        Log(ROLLING_APPLY_ERROR, message.str());
    }
}

bool NamedReconfigurer::WaitUntilAnswering(
        const std::string &address, int port, int timeout_ms,
        const std::function<bool()> &stopping, std::string *detail) {
    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons(static_cast<uint16_t>(port));
    if (port <= 0 || port > 65535 ||
        inet_pton(AF_INET, address.c_str(), &to.sin_addr) != 1) {
        std::ostringstream message;
        message << "no IPv4 address and port: " << address << ":" << port;
        *detail = message.str();
        return false;
    }

    const Clock::time_point deadline =
        Clock::now() + std::chrono::milliseconds(timeout_ms);
    uint16_t id = static_cast<uint16_t>(getpid() ^ time(NULL));
    int good = 0;
    bool refusing = false;
    Clock::time_point refusing_since;

    for (;;) {
        if (stopping && stopping()) {
            *detail = "stopped";
            return false;
        }
        Sockets sockets;
        if (!sockets.Open(to, kReadyFlows)) {
            *detail = std::string("cannot open a socket: ") + strerror(errno);
            return false;
        }
        const std::vector<int> &fds = sockets.fds;
        const Clock::time_point round_start = Clock::now();
        const Clock::time_point round_end =
            round_start + std::chrono::milliseconds(kReadyPromptMs);
        std::vector<uint16_t> ids(fds.size());
        std::vector<bool> waiting(fds.size(), true);
        size_t answered = 0;
        size_t refused = 0;
        for (size_t i = 0; i < fds.size(); ++i) {
            uint8_t query[64];
            ids[i] = ++id;
            size_t len = BuildVersionQuery(ids[i], query);
            if (send(fds[i], query, len, 0) < 0) {
                waiting[i] = false;
                if (errno == ECONNREFUSED) {
                    ++refused;
                }
            }
        }

        for (;;) {
            std::vector<struct pollfd> polled;
            std::vector<size_t> index;
            for (size_t i = 0; i < fds.size(); ++i) {
                if (waiting[i]) {
                    struct pollfd pfd = { fds[i], POLLIN, 0 };
                    polled.push_back(pfd);
                    index.push_back(i);
                }
            }
            const int left = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    round_end - Clock::now()).count());
            if (polled.empty() || left <= 0) {
                break;
            }
            int n = poll(&polled[0], polled.size(), left);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                break;
            }
            for (size_t k = 0; k < polled.size(); ++k) {
                if (polled[k].revents == 0) {
                    continue;
                }
                const size_t i = index[k];
                int got = ReadAnswers(fds[i], ids[i]);
                if (got > 0) {
                    waiting[i] = false;
                    ++answered;
                } else if (got < 0) {
                    waiting[i] = false;
                    ++refused;
                }
            }
        }

        const Clock::time_point now = Clock::now();
        if (answered == fds.size()) {
            if (++good >= kReadyRounds) {
                return true;
            }
        } else {
            good = 0;
        }
        if (refused == fds.size()) {
            if (!refusing) {
                refusing = true;
                refusing_since = now;
            } else if (now - refusing_since >=
                       std::chrono::milliseconds(kReadyRefusedMs)) {
                std::ostringstream message;
                message << "nothing answers on " << address << ":" << port;
                *detail = message.str();
                return false;
            }
        } else {
            refusing = false;
        }
        if (now >= deadline) {
            std::ostringstream message;
            message << "still slow to answer on " << address << ":" << port
                    << " after " << timeout_ms << " ms";
            *detail = message.str();
            return false;
        }
        const Clock::time_point next =
            round_start + std::chrono::milliseconds(kReadyRoundMs);
        if (next > now) {
            std::this_thread::sleep_until(std::min(next, deadline));
        }
    }
}

void NamedReconfigurer::Log(RollingApplyLevel level,
                            const std::string &message) const {
    if (log_) {
        log_(level, "named reconfig: " + message);
    }
}

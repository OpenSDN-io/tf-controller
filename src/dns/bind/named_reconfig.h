/*
 * Copyright Contributors to the OpenSDN project
 */

#ifndef SRC_DNS_BIND_NAMED_RECONFIG_H_
#define SRC_DNS_BIND_NAMED_RECONFIG_H_

#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include "rolling_apply/rolling_applier.h"

// Runs the command that makes named reload its configuration ("rndc
// reconfig") in this DNS server's turn among the DNS servers of its group.
// named answers no queries while it reconfigures; agents ask every DNS
// server they know, so VMs do not notice while one named at a time is busy.
class NamedReconfigurer {
public:
    typedef std::function<std::string()> CommandFn;
    typedef RollingApplier::WaitFn ReadyFn;
    typedef RollingApplier::LogFn LogFn;

    // Takes ownership of lock. ready may be empty.
    NamedReconfigurer(RollingLock *lock, const std::string &group,
                      const CommandFn &command, const ReadyFn &ready,
                      const LogFn &log);
    ~NamedReconfigurer();

    // Queues in ZooKeeper; the turn is kept until named answers on
    // 127.0.0.1:named_port (0: not checked).
    static NamedReconfigurer *Create(const std::string &zookeeper_servers,
                                     const std::string &group,
                                     const std::string &hostname,
                                     int named_port,
                                     const CommandFn &command,
                                     const LogFn &log);

    // Held while the file is written and Request() is called; the command
    // runs under it too.
    std::mutex &file_mutex() { return file_mutex_; }
    void Request();
    bool IsPending() const;     // any thread

    // True once named at address:port answers promptly again. After "rndc
    // reconfig" returns named stays busy for a while (DNSSEC keys of every
    // view) and reports itself done too early, so it is asked directly:
    // "version.bind" from 16 new sockets every 100 ms (named picks a thread
    // by source port), until three rounds in a row are answered within
    // 100 ms. False after timeout_ms, when nothing listens for 1 s, or once
    // stopping() is true.
    static bool WaitUntilAnswering(const std::string &address, int port,
                                   int timeout_ms,
                                   const std::function<bool()> &stopping,
                                   std::string *detail);

private:
    void Begin();
    void Log(RollingApplyLevel level, const std::string &message) const;

    const CommandFn command_;
    const LogFn log_;
    std::mutex file_mutex_;
    std::unique_ptr<RollingApplier> applier_;   // last: runs Begin()

    NamedReconfigurer(const NamedReconfigurer &);
    NamedReconfigurer &operator=(const NamedReconfigurer &);
};

#endif  // SRC_DNS_BIND_NAMED_RECONFIG_H_

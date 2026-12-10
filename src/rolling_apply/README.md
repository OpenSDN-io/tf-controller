# rolling_apply: one host of a group at a time

Applies a change that takes a service out of action on one host of a group at
a time instead of on all hosts at once. contrail-dns uses it for `rndc
reconfig` (`src/dns/bind/named_reconfig.h`); nothing here knows about DNS.
Needs the ZooKeeper C client (`zookeeper_mt`).

## How it works

1. Every host gets the change and calls `RollingApplier::Request()`.
2. Its thread waits for the host's turn in the queue of its group.
3. With the turn it starts the change (`begin`) and keeps the turn until the
   change is in effect (`wait`), at most `max_apply_ms`.
4. It gives the turn back, and the next host goes.

Requests that come while a host waits are applied in one turn. With
`state_mutex` a change made just as the turn comes is applied once.

The queue is the ZooKeeper lock recipe, polled every 500 ms:

    <path>/<group>/<member>-<sequence>
    /rolling-apply/dns-named-reconfig/default/ctrl1-0000000042

`Lock()` opens a session and creates an ephemeral sequential znode, the
lowest one has the turn, `Unlock()` closes the session. Every group (a
subcluster, say) has its own queue.

## Failures

The turns only spread the changes over time: every host applies its change
whatever happens to them.

| What happens | Effect |
|---|---|
| The change is not in effect within `max_apply_ms` | the host gives the turn back, with a warning |
| The holder dies | its znode goes with its session, `session_timeout_ms` (10 s) later |
| The holder lives but never gives the turn back | the hosts behind take it away after `max_turn_ms` (120 s), with a warning |
| ZooKeeper does not answer | the host goes ahead without the turn after `connect_timeout_ms` (10 s) |

`connect_timeout_ms` is longer than the 2/3 of the session timeout the client
library spends on a server that does not answer, so a dead server of the list
delays a turn but does not lose it. `max_turn_ms` must be the same on all
hosts and longer than any turn that goes well.

## Other services

A service supplies `begin` and `wait`. A control node, say, would reset its
BGP sessions in `begin` and return from `wait` once its peers are back and
have sent End-of-RIB.

/*
 * Copyright (c) 2013 Juniper Networks, Inc. All rights reserved.
 * Copyright Contributors to the OpenSDN project
 */

#include <boost/bind/bind.hpp>
#include <bind/bind_util.h>
#include <base/address_util.h>
#include <bind/bind_resolver.h>

using namespace boost::placeholders;

BindResolver *BindResolver::resolver_;
// Next will prevent ODR-uses the variable in debug (-O0) builds (e.g unit-tests)
// TODO: replace with "static constexpr int" when C++17 std adopded
const int BindResolver::max_pkt_size;

void BindResolver::Init(boost::asio::io_context &io,
                        const std::vector<DnsServer> &dns_servers,
                        uint16_t client_port, Callback cb,
                        uint8_t dscp, uint16_t pool_size) {
    assert(resolver_ == NULL);
    resolver_ = new BindResolver(io, dns_servers, client_port, cb, dscp, pool_size);
}

void BindResolver::Shutdown() {
    if (resolver_) {
        delete resolver_;
        resolver_ = NULL;
    }
}

BindResolver::BindResolver(boost::asio::io_context &io,
                           const std::vector<DnsServer> &dns_servers,
                           uint16_t client_port, Callback cb,
                           uint8_t dscp, uint16_t requested_pool_size)
               : cb_(cb), dscp_value_(dscp) {

    boost::system::error_code ec;
    uint8_t size = (dns_servers.size() > max_dns_servers) ?
                    dns_servers.size() : max_dns_servers;
    dns_ep_.resize(size);
    for (unsigned int i = 0; i < dns_servers.size(); ++i) {
        boost::asio::ip::address dns_address(
            AddressFromString(dns_servers[i].ip_, &ec));
        boost::asio::ip::udp::endpoint *ep =
            new boost::asio::ip::udp::endpoint(dns_address, dns_servers[i].port_);
        assert (ec.value() == 0);
        dns_ep_[i] = ep;
    }

    uint16_t pool_size = (client_port == 0 && requested_pool_size > 1)
                             ? requested_pool_size : 1;

    sockets_.reserve(pool_size);

    for (uint16_t i = 0; i < pool_size; ++i) {
        boost::asio::ip::udp::endpoint local_ep(
            boost::asio::ip::address::from_string("0.0.0.0", ec), client_port);
        auto ctx = std::make_shared<SocketContext>(io, i, max_pkt_size);
        ctx->sock.open(boost::asio::ip::udp::v4(), ec);
        assert(ec.value() == 0);

        ctx->sock.bind(local_ep, ec);
        if (ec.value() != 0) {
            if (i == 0) {
                local_ep.port(0);
                ctx->sock.bind(local_ep, ec);
                assert(ec.value() == 0);
            } else {
                DNS_BIND_TRACE(DnsBindError, "Pool socket bind failed at index "
                               << i << ": " << ec.message());
                break;
            }
        }
        uint16_t actual_idx = sockets_.size();
        ctx->index = actual_idx;
        sockets_.push_back(ctx);
    }
    if (dscp_value_) {
        SetDscpSocketOption();
    }
    for (uint16_t i = 0; i < sockets_.size(); ++i) {
        AsyncRead(i);
    }
}

void BindResolver::SetDscpSocketOption() {
    /* The dscp_value_ field is expected to have DSCP value between 0 and 63 ie
     * in the lower order 6 bits of a byte. However, setsockopt expects DSCP
     * value in upper 6 bits of a byte. Hence left shift the value by 2 digits
     * before passing it to setsockopt */
    uint8_t value = dscp_value_ << 2;
    for (size_t i = 0; i < sockets_.size(); ++i) {
        int retval = setsockopt(sockets_[i]->sock.native_handle(),
                                IPPROTO_IP, IP_TOS,
                                reinterpret_cast<const char *>(&value),
                                sizeof(value));
        if (retval < 0) {
            DNS_BIND_TRACE(DnsBindError, "Setting DSCP bits on socket " << i
                           << " failed for " << dscp_value_ << " with errno "
                           << strerror(errno));
        }
    }
}

void BindResolver::SetDscpValue(uint8_t val) {
    dscp_value_ = val;
    SetDscpSocketOption();
}

uint8_t BindResolver::GetDscpValue() {
    if (sockets_.empty())
        return 0;
    uint8_t dscp = 0;
    unsigned int optlen = sizeof(dscp);
    int retval = getsockopt(sockets_[0]->sock.native_handle(), IPPROTO_IP, IP_TOS,
                            reinterpret_cast<char *>(&dscp),
                            reinterpret_cast<socklen_t *>(&optlen));
    if (retval < 0) {
        DNS_BIND_TRACE(DnsBindError, "Getting DSCP bits on socket failed "
                       "with errno " << strerror(errno));
    }
    return dscp;
}

BindResolver::~BindResolver() {
    boost::system::error_code ec;
    for (size_t i = 0; i < sockets_.size(); ++i) {
        sockets_[i]->sock.cancel(ec);
        sockets_[i]->sock.close(ec);
    }
    sockets_.clear();
    for (unsigned int i = 0; i < dns_ep_.size(); ++i) {
        delete dns_ep_[i];
        dns_ep_[i] = NULL;
    }
    resolver_ = NULL;
}

void BindResolver::SetupResolver(const DnsServer &server, uint8_t idx) {
    if (idx >= max_dns_servers) {
        DNS_BIND_TRACE(DnsBindError, "BindResolver doesnt support more than " <<
                       max_dns_servers << " servers; ignoring request for " <<
                       idx);
        return;
    }

    if (idx < dns_ep_.size() && dns_ep_[idx]) {
        delete dns_ep_[idx];
        dns_ep_[idx] = NULL;
    }

    boost::system::error_code ec;
    boost::asio::ip::udp::endpoint *ep = new boost::asio::ip::udp::endpoint(
        AddressFromString(server.ip_, &ec), server.port_);
    assert (ec.value() == 0);
    dns_ep_[idx] = ep;
}

bool BindResolver::DnsSend(uint8_t *pkt, unsigned int dns_srv_index,
                           std::size_t len, uint16_t socket_index) {
    if (!sockets_.empty() && dns_srv_index < dns_ep_.size() &&
        dns_ep_[dns_srv_index] && len > 0) {
        uint16_t idx = socket_index % sockets_.size();
        sockets_[idx]->sock.async_send_to(
              boost::asio::buffer(pkt, len), *dns_ep_[dns_srv_index],
              boost::bind(&BindResolver::DnsSendHandler, this,
                          boost::asio::placeholders::error,
                          boost::asio::placeholders::bytes_transferred, pkt));
        return true;
    } else {
        DNS_BIND_TRACE(DnsBindError, "Invalid server index: " << dns_srv_index
                       << ";");
        delete [] pkt;
        return false;
    }
}

bool BindResolver::DnsSend(uint8_t *pkt, boost::asio::ip::udp::endpoint ep,
                           std::size_t len, uint16_t socket_index) {
    if (!sockets_.empty() && len > 0) {
        uint16_t idx = socket_index % sockets_.size();
        sockets_[idx]->sock.async_send_to(
            boost::asio::buffer(pkt, len),ep,
            boost::bind(&BindResolver::DnsSendHandler, this,
                        boost::asio::placeholders::error,
                        boost::asio::placeholders::bytes_transferred, pkt));
        return true;
    } else {
        DNS_BIND_TRACE(DnsBindError, "Invalid length of packet: " << len
                       << ";");
        delete [] pkt;
        return false;
    }
}

void BindResolver::DnsSendHandler(const boost::system::error_code &error,
                                  std::size_t length, uint8_t *pkt) {
    if (error)
        DNS_BIND_TRACE(DnsBindError, "Error sending packet to DNS server : " <<
                       boost::system::system_error(error).what() << ";");
    delete [] pkt;
}

void BindResolver::AsyncRead(uint16_t socket_index) {
    auto &ctx = sockets_[socket_index];
    ctx->sock.async_receive(
        boost::asio::buffer(ctx->rx_buf, max_pkt_size),
        boost::bind(&BindResolver::DnsRcvHandler, this,
                    boost::asio::placeholders::error,
                    boost::asio::placeholders::bytes_transferred,
                    socket_index));
}

void BindResolver::DnsRcvHandler(const boost::system::error_code &error,
                                 std::size_t length, uint16_t socket_index) {
    if (!error) {
        if (cb_) {
            uint8_t *pkt = new uint8_t[length];
            memcpy(pkt, sockets_[socket_index]->rx_buf, length);
            cb_(pkt, length, socket_index);
        }
    } else {
        DNS_BIND_TRACE(DnsBindError, "Error receiving DNS response : " <<
                       boost::system::system_error(error).what() << ";");
        if (error.value() == boost::asio::error::operation_aborted) {
            return;
        }
    }
    AsyncRead(socket_index);
}

/*
 * Copyright (c) 2013 Juniper Networks, Inc. All rights reserved.
 * Copyright Contributors to the OpenSDN project
 */

#ifndef __bind_resolver_h__
#define __bind_resolver_h__

#include <iostream>
#include <stdint.h>
#include <vector>
#include <memory>
#include <boost/asio.hpp>
#include <boost/function.hpp>

class BindResolver {
public:
    static constexpr uint16_t kDefaultSocketPoolSize = 64;
    typedef boost::function<void(uint8_t *, std::size_t, uint16_t)> Callback;
    static const int max_pkt_size = 1024;
    static const uint8_t max_dns_servers = 2;
    struct SocketContext {
        uint16_t index;
        boost::asio::ip::udp::socket sock;
        uint8_t *rx_buf;

        SocketContext(boost::asio::io_context &io, uint16_t idx, std::size_t buf_size)
            : index(idx), sock(io), rx_buf(new uint8_t[buf_size]) {}
        ~SocketContext() { delete[] rx_buf; }
    };

    struct DnsServer {
        DnsServer (const std::string &ip, uint16_t port)
            : ip_(ip), port_(port) {}

        std::string ip_;
        uint16_t port_;
    };

    BindResolver(boost::asio::io_context &io,
                 const std::vector<DnsServer> &dns_servers,
                 uint16_t client_port, Callback cb,
                 uint8_t dscp, uint16_t pool_size = 1);
    virtual ~BindResolver();
    void SetupResolver(const DnsServer &server, uint8_t idx);
    bool DnsSend(uint8_t *pkt, unsigned int dns_srv_index,
                 std::size_t len, uint16_t socket_index = 0);
    bool DnsSend(uint8_t *pkt, boost::asio::ip::udp::endpoint ep,
                 std::size_t len, uint16_t socket_index = 0);
    uint16_t GetSocketPoolSize() const { return sockets_.size(); }
    void SetDscpValue(uint8_t val);
    uint8_t GetDscpValue();

    static void Init(boost::asio::io_context &io,
                     const std::vector<DnsServer> &dns_servers,
                     uint16_t client_port, Callback cb,
                     uint8_t dscp = 0, uint16_t pool_size = 1);
    static void Shutdown();
    static BindResolver *Resolver() { return resolver_; }

private:
    void SetDscpSocketOption();
    void AsyncRead(uint16_t socket_index);
    void DnsSendHandler(const boost::system::error_code &error,
                        std::size_t length, uint8_t *pkt);
    void DnsRcvHandler(const boost::system::error_code &error,
                       std::size_t length, uint16_t socket_index);

    Callback cb_;
    std::vector<std::shared_ptr<SocketContext>> sockets_;
    std::vector<boost::asio::ip::udp::endpoint *> dns_ep_;
    uint8_t dscp_value_;
    static BindResolver *resolver_;

    DISALLOW_COPY_AND_ASSIGN(BindResolver);
};

#endif // __bind_resolver_h__

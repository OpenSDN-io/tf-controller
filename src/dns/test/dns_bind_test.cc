/*
 * Copyright (c) 2013 Juniper Networks, Inc. All rights reserved.
 * Copyright Contributors to the OpenSDN project
 */

#include <fstream>
#include <set>
#include <algorithm>
#include <boost/algorithm/string/replace.hpp>
#include <boost/bind/bind.hpp>

#include "base/logging.h"
#include "base/task.h"
#include "base/test/task_test_util.h"
#include "db/db.h"
#include "db/db_graph.h"
#include "db/test/db_test_util.h"
#include "ifmap/ifmap_link_table.h"
#include "ifmap/ifmap_node.h"
#include "ifmap/ifmap_server_table.h"
#include "ifmap/test/ifmap_test_util.h"
#include "io/event_manager.h"
#include "schema/vnc_cfg_types.h"
#include "cmn/dns.h"
#include "bind/bind_util.h"
#include "bind/bind_resolver.h"
#include "cfg/dns_config.h"
#include "cfg/dns_config.h"
#include "cfg/dns_config_parser.h"
#include "testing/gunit.h"
#include "mgr/dns_mgr.h"
#include "bind/named_config.h"
#include "rolling_apply/test/manual_lock.h"

using namespace std;
using namespace boost::placeholders;

class NamedConfigTest : public NamedConfig {
public:
    NamedConfigTest(const std::string &conf_dir, const std::string &conf_file) :
                    NamedConfig(conf_dir, conf_file, "/var/log/named/bind.log",
                                "rndc.conf", "xvysmOR8lnUQRBcunkC6vg==", "100M") {}
    static void Init() {
        assert(singleton_ == NULL);
        singleton_ = new NamedConfigTest(".", "named.conf");
        singleton_->Reset();
    }
    static void Shutdown() {
        delete singleton_;
        singleton_ = NULL;
        remove("./named.conf");
        remove("./rndc.conf");
    }
    virtual void UpdateNamedConf(const VirtualDnsConfig *updated_vdns) {
        CreateNamedConf(updated_vdns);
    }
    std::string GetZoneFileName(const std::string &vdns,
                                const std::string &name) {
        if (name.size() && name.at(name.size() - 1) == '.')
            return (name + "zone");
        else
            return (name + ".zone");
    }
    std::string GetZoneFilePath(const std::string &vdns,
                                const string &name) {
         return (named_config_dir_ + GetZoneFileName("", name));
    }
    std::string GetZoneFilePath(const string &name) {
        return GetZoneFilePath("", name);
    }
    std::string GetResolveFile() { return ""; }
};

// named is reconfigured when the test hands out the turn.
class NamedConfigRollingTest : public NamedConfigTest {
public:
    NamedConfigRollingTest(const std::string &conf_dir,
                           const std::string &conf_file) :
        NamedConfigTest(conf_dir, conf_file), lock_(NULL) {}
    static void Init() {
        assert(singleton_ == NULL);
        NamedConfigRollingTest *config =
            new NamedConfigRollingTest(".", "named.conf");
        singleton_ = config;
        singleton_->Reset();
        config->lock_ = new ManualLock();
        config->EnableRollingReconfig(
            config->lock_,
            std::function<bool(const std::function<bool()> &, int,
                               std::string *)>());
    }
    static void Shutdown() {
        NamedConfigTest::Shutdown();
        remove("./named.conf.told");
    }
    virtual void UpdateNamedConf(const VirtualDnsConfig *updated_vdns) {
        NamedConfig::UpdateNamedConf(updated_vdns);
    }
    // "rndc reconfig": keeps what named would have loaded.
    virtual std::string GetApplyCommand(bool *helper_script) const {
        if (helper_script) {
            *helper_script = false;
        }
        return apply_prefix_ + "cp " + named_config_file() + " " + ToldFile();
    }
    void set_apply_slow() { apply_prefix_ = "sleep 0.2 && "; }
    std::string ToldFile() const { return named_config_file() + ".told"; }
    ManualLock *lock() { return lock_; }

private:
    ManualLock *lock_;
    std::string apply_prefix_;
};

static bool FileExists(const char *file) {
    ifstream f(file);
    if (f.is_open()) {
        return true;
    }
    return false;
}

static string FileRead(const string &filename) {
    ifstream file(filename.c_str());
    string content((istreambuf_iterator<char>(file)),
                   istreambuf_iterator<char>());
    return content;
}

static bool FilesEqual(const char *file1, const char *file2) {
    filebuf *pbuf1, *pbuf2;
    ifstream f1(file1), f2(file2);
    long size1, size2;
    char *buf1, *buf2;
    int a = 0;

    // get pointer to associated buffer object
    pbuf1=f1.rdbuf();
    pbuf2=f2.rdbuf();

    if (f1.is_open()) {
            a++;
    }
    if (f2.is_open()) {
            a++;
    }
    // get file size using buffer's members
    size1=pbuf1->pubseekoff(0,ios::end,ios::in);
    size2=pbuf2->pubseekoff(0,ios::end,ios::in);
    if (size1 != size2) {
        f1.close();
        f2.close();
        return false;
    }
    pbuf1->pubseekpos(0,ios::in);
    pbuf2->pubseekpos(0,ios::in);

    // allocate memory to contain file data
    buf1 = new char[size1];
    buf2 = new char[size2];

    // get file data
    pbuf1->sgetn(buf1, size1);
    pbuf2->sgetn(buf2, size2);

    f1.close();
    f2.close();

    bool ret = false;
    if (memcmp(buf1, buf2, size2) == 0) {
        ret = true;
    }

    delete[] buf1;
    delete[] buf2;
    return ret;
}

class MockDnsEchoServer {
public:
    MockDnsEchoServer(boost::asio::io_context &io)
        : sock_(io), rx_count_(0), last_rx_len_(0) {
        boost::system::error_code ec;
        sock_.open(boost::asio::ip::udp::v4(), ec);
        assert(ec.value() == 0);
        sock_.bind(boost::asio::ip::udp::endpoint(
            boost::asio::ip::address::from_string("127.0.0.1", ec), 0), ec);
        assert(ec.value() == 0);
        port_ = sock_.local_endpoint(ec).port();
        StartReceive();
    }

    ~MockDnsEchoServer() {
        boost::system::error_code ec;
        sock_.cancel(ec);
        sock_.close(ec);
    }

    uint16_t port() const { return port_; }
    size_t rx_count() const { return rx_count_; }
    const std::set<uint16_t> &observed_client_ports() const {
        return client_ports_;
    }

private:
    void StartReceive() {
        sock_.async_receive_from(
            boost::asio::buffer(buf_, sizeof(buf_)), remote_ep_,
            [this](const boost::system::error_code &ec, std::size_t bytes) {
                if (!ec && bytes > 0) {
                    rx_count_++;
                    last_rx_len_ = bytes;
                    client_ports_.insert(remote_ep_.port());
                    // Echo the DNS payload directly back to the sender's UDP port
                    sock_.send_to(boost::asio::buffer(buf_, bytes), remote_ep_);
                }
                if (ec != boost::asio::error::operation_aborted) {
                    StartReceive();
                }
            });
    }

    boost::asio::ip::udp::socket sock_;
    boost::asio::ip::udp::endpoint remote_ep_;
    uint16_t port_;
    uint8_t buf_[1024];
    size_t rx_count_;
    std::size_t last_rx_len_;
    std::set<uint16_t> client_ports_;
};

class DnsBindTest : public ::testing::Test {
protected:

    DnsBindTest() : parser_(&db_) {
    }
    virtual void SetUp() {
        IFMapLinkTable_Init(&db_, &db_graph_);
        vnc_cfg_Server_ModuleInit(&db_, &db_graph_);
        InitNamedConfig();
        Dns::SetDnsManager(&dns_manager_);
        dns_manager_.config_mgr_.Initialize(&db_, &db_graph_);
        dns_manager_.bind_status_.named_pid_ = 0;
        dns_manager_.end_of_config_ = true;
    }
    virtual void TearDown() {
        task_util::WaitForIdle();
        dns_manager_.bind_status_.named_pid_ = -1;
        dns_manager_.Shutdown();
        ShutdownNamedConfig();
        // dns_manager_.GetConfigManager().Terminate();
        task_util::WaitForIdle();
        db_util::Clear(&db_);
    }
    virtual void InitNamedConfig() {
        NamedConfigTest::Init();
    }
    virtual void ShutdownNamedConfig() {
        NamedConfigTest::Shutdown();
    }

    size_t PendingUpdates() const {
        return dns_manager_.pending_map_.size();
    }
    size_t DeportedUpdates() const {
        return dns_manager_.dp_pending_map_.size();
    }
    // Runs the retransmission timer's work n times, the timer stopped.
    void RetransmitPendingUpdates(int times) {
        for (int i = 0; i < times; i++) {
            dns_manager_.ResendRecordsinBatch();
            Dns::GetEventManager()->Poll();
        }
    }
    void SetRetransmission(uint16_t max_retransmissions,
                           uint16_t interval_msec) {
        dns_manager_.named_max_retransmissions_ = max_retransmissions;
        dns_manager_.named_retransmission_interval_ = interval_msec;
    }
    // There is no named, so BindStatus would report it gone every 2 s and
    // reset the configuration in the middle of a test.
    void StopBindStatusTimer() {
        while (!dns_manager_.bind_status_.status_timer_->Cancel()) {
            task_util::WaitForIdle();
        }
    }
    VirtualDnsRecordTraceData GetRecord(std::string vdns_server,
        std::string rec_name) {
        VirtualDnsConfig::DataMap vdns = VirtualDnsConfig::GetVirtualDnsMap();

    std::vector<VirtualDnsRecordTraceData> rec_list_sandesh;
    VirtualDnsConfig::VDnsRec::iterator rec_it;
    VirtualDnsConfig::DataMap::iterator vdns_it = vdns.find(vdns_server);
    VirtualDnsRecordTraceData rec_trace_data;
    if (vdns_it != vdns.end()) {
        VirtualDnsConfig *vdns_config = vdns_it->second;

        for(rec_it = vdns_config->virtual_dns_records_.begin();
             rec_it != vdns_config->virtual_dns_records_.end(); ++rec_it) {
            (*rec_it)->VirtualDnsRecordTrace(rec_trace_data);
            if ( rec_name != rec_trace_data.name )
                continue;
            else
                return rec_trace_data;
            }
        }
    return rec_trace_data;
    }

    bool HasPendingReverseUpdates(const std::string &view) const {
        for (DnsManager::PendingListMap::const_iterator it =
                 dns_manager_.pending_map_.begin();
             it != dns_manager_.pending_map_.end(); ++it) {
            if (it->second.view == view &&
                BindUtil::IsReverseZone(it->second.zone)) {
                return true;
            }
        }
        for (DnsManager::DeportedPendingListMap::const_iterator it =
                 dns_manager_.dp_pending_map_.begin();
             it != dns_manager_.dp_pending_map_.end(); ++it) {
            if (it->second.view == view &&
                BindUtil::IsReverseZone(it->second.zone)) {
                return true;
            }
        }
        return false;
    }

    DB db_;
    DBGraph db_graph_;
    DnsManager dns_manager_;
    DnsConfigParser parser_;
};

class DnsBindRollingTest : public DnsBindTest {
protected:
    // Each test starts with named serving one view.
    virtual void SetUp() {
        StopBindStatusTimer();
        DnsBindTest::SetUp();
        EXPECT_TRUE(parser_.Parse(BaseConfig("config")));
        task_util::WaitForIdle();
        TakeTurn();
        ASSERT_TRUE(ConfHasZone(config()->ToldFile(), "base.juniper.net"));
        ASSERT_EQ(1, config()->lock()->locks());
    }
    virtual void TearDown() {
        EXPECT_TRUE(parser_.Parse(BaseConfig("delete")));
        task_util::WaitForIdle();
        DnsBindTest::TearDown();
    }
    static std::string BaseConfig(const std::string &what) {
        return "<" + what + ">"
            "<virtual-DNS name='base-DNS' domain='default-domain'>"
            "<domain-name>base.juniper.net</domain-name>"
            "<dynamic-records-from-client>0</dynamic-records-from-client>"
            "<record-order>random</record-order>"
            "<default-ttl-seconds>120</default-ttl-seconds>"
            "</virtual-DNS>"
            "</" + what + ">";
    }
    virtual void InitNamedConfig() {
        NamedConfigRollingTest::Init();
    }
    virtual void ShutdownNamedConfig() {
        NamedConfigRollingTest::Shutdown();
    }
    NamedConfigRollingTest *config() {
        return static_cast<NamedConfigRollingTest *>(
            NamedConfig::GetNamedConfigObject());
    }
    void RemoveConfig(std::string content) {
        boost::replace_all(content, "<config>", "<delete>");
        boost::replace_all(content, "</config>", "</delete>");
        EXPECT_TRUE(parser_.Parse(content));
        task_util::WaitForIdle();
    }
    // Hands out the turn; named is reconfigured.
    void TakeTurn() {
        // Otherwise a later change would take it unexpectedly.
        ASSERT_TRUE(config()->IsReconfigPending());
        config()->lock()->Grant();
        TASK_UTIL_EXPECT_FALSE(config()->IsReconfigPending());
        task_util::WaitForIdle();
    }
    bool ConfHasZone(const std::string &file, const std::string &zone) {
        return FileRead(file).find("zone \"" + zone) != string::npos;
    }
};

namespace {

#if 0
TEST_F(DnsBindTest, Config) {
    string content = FileRead("controller/src/dns/testdata/config_test_1.xml");
    EXPECT_TRUE(parser_.Parse(content));
    task_util::WaitForIdle();
    NamedConfigTest *cfg = static_cast<NamedConfigTest *>(NamedConfig::GetNamedConfigObject());

    string dns_domains[] = {
        "contrail.juniper.net",
        "test.example.com",
        "contrail.juniper.com",
        "2.1.1.in-addr.arpa",
        "3.2.1.in-addr.arpa",
        "6.5.4.in-addr.arpa",
        "3.2.2.in-addr.arpa",
    };

    EXPECT_TRUE(FilesEqual(cfg->GetConfFilePath().c_str(),
                "controller/src/dns/testdata/named.conf.1"));
    string s1 = cfg->GetZoneFilePath(dns_domains[0]);
    EXPECT_TRUE(FilesEqual(s1.c_str(),
                "controller/src/dns/testdata/contrail.juniper.net.zone.1"));
    string s2 = cfg->GetZoneFilePath(dns_domains[1]);
    EXPECT_TRUE(FilesEqual(s2.c_str(),
                "controller/src/dns/testdata/test.example.com.zone.1"));
    s1 = cfg->GetZoneFilePath(dns_domains[3]);
    EXPECT_TRUE(FilesEqual(s1.c_str(),
                "controller/src/dns/testdata/2.1.1.in-addr.arpa.zone"));
    for (int i = 0; i < 3; i++) {
        s1 = cfg->GetZoneFilePath(dns_domains[i+4]);
        EXPECT_TRUE(FileExists(s1.c_str()));
    }

    const char config_change[] = "\
<config>\
    <virtual-DNS name='test-DNS' domain='default-domain'>\
        <domain-name>contrail.juniper.com</domain-name>\
        <dynamic-records-from-client>true</dynamic-records-from-client>\
        <record-order>fixed</record-order>\
        <default-ttl-seconds>120</default-ttl-seconds>\
        <next-virtual-DNS>juniper.com</next-virtual-DNS>\
    </virtual-DNS>\
</config>\
";
    EXPECT_TRUE(parser_.Parse(config_change));
    task_util::WaitForIdle();

    EXPECT_TRUE(FilesEqual(cfg->GetConfFilePath().c_str(),
                "controller/src/dns/testdata/named.conf.2"));
    s1 = cfg->GetZoneFilePath(dns_domains[2]);
    EXPECT_TRUE(FilesEqual(s1.c_str(),
                "controller/src/dns/testdata/contrail.juniper.com.zone.1"));
    s2 = cfg->GetZoneFilePath(dns_domains[1]);
    EXPECT_TRUE(FilesEqual(s2.c_str(),
                "controller/src/dns/testdata/test.example.com.zone.1"));

    boost::replace_all(content, "<config>", "<delete>");
    boost::replace_all(content, "</config>", "</delete>");
    EXPECT_TRUE(parser_.Parse(content));
    task_util::WaitForIdle();

    EXPECT_TRUE(FilesEqual(cfg->GetConfFilePath().c_str(),
                "controller/src/dns/testdata/named.conf.3"));
    for (int i = 0; i < 4; i++) {
        s1 = cfg->GetZoneFilePath(dns_domains[i]);
        EXPECT_FALSE(FileExists(s1.c_str()));
    }
}
#endif


// Create a vdns with negative-cache-ttl of 100 sec, verify same is present in zone file
TEST_F(DnsBindTest, SoaRecord) {
    string content = FileRead("controller/src/dns/testdata/config_test_soa.xml");
    EXPECT_TRUE(parser_.Parse(content));
    task_util::WaitForIdle();
    NamedConfigTest *cfg = static_cast<NamedConfigTest *>(NamedConfig::GetNamedConfigObject());
    
    string dns_domains[] = {
        "soa.juniper.net"
    };

    string s1 = cfg->GetZoneFilePath(dns_domains[0]);
    EXPECT_TRUE(FilesEqual(s1.c_str(),
                "controller/src/dns/testdata/soa.juniper.net.zone"));

    boost::replace_all(content, "<config>", "<delete>");
    boost::replace_all(content, "</config>", "</delete>");
    EXPECT_TRUE(parser_.Parse(content));
    task_util::WaitForIdle();

    EXPECT_FALSE(FileExists(s1.c_str()));
}


TEST_F(DnsBindTest, Reordered) {
    string content = FileRead("controller/src/dns/testdata/config_test_2.xml");
    EXPECT_TRUE(parser_.Parse(content));
    task_util::WaitForIdle();
    NamedConfigTest *cfg = static_cast<NamedConfigTest *>(NamedConfig::GetNamedConfigObject());

    const char ptr_record[] = "\
<config>\
    <virtual-DNS-record name='ptr-record' dns='new-DNS'>\
        <record-name>1.2.3.4</record-name>\
        <record-type>PTR</record-type>\
        <record-class>IN</record-class>\
        <record-data>host1</record-data>\
        <record-ttl-seconds>25</record-ttl-seconds>\
    </virtual-DNS-record>\
</config>\
";
    EXPECT_TRUE(parser_.Parse(ptr_record));
    task_util::WaitForIdle();

    string dns_domains[] = {
        "contrail.juniper.net",
        "test.example.com",
        "test.juniper.net",
        "test1.juniper.net",
        "192.1.1.in-addr.arpa",
        "193.1.1.in-addr.arpa",
        "13.2.12.in-addr.arpa",
        "0.3.13.in-addr.arpa",
        "1.3.13.in-addr.arpa",
        "2.3.13.in-addr.arpa",
        "3.3.13.in-addr.arpa",
        "3.2.1.in-addr.arpa",
        "6.5.4.in-addr.arpa",
        "64.3.2.2.in-addr.arpa",
        "65.3.2.2.in-addr.arpa",
        "66.3.2.2.in-addr.arpa",
        "67.3.2.2.in-addr.arpa",
    };

    EXPECT_TRUE(FilesEqual(cfg->named_config_file().c_str(),
                "controller/src/dns/testdata/named.conf.4"));
    for (int i = 0; i < 17; i++) {
        string s1 = cfg->GetZoneFilePath(dns_domains[i]);
        EXPECT_TRUE(FileExists(s1.c_str()));
    }
    EXPECT_EQ("true", GetRecord("new-DNS", "ptr-record").installed);

    EXPECT_TRUE(FileExists("rndc.conf"));
    EXPECT_TRUE(FilesEqual("rndc.conf",
                           "controller/src/dns/testdata/rndc.conf"));

    // change external-visible and reverse_resolution fields to false
    boost::replace_all(content, "true", "false");
    EXPECT_TRUE(parser_.Parse(content));
    task_util::WaitForIdle();
    EXPECT_TRUE(FilesEqual(cfg->named_config_file().c_str(),
                "controller/src/dns/testdata/named.conf.rr_ext_disabled"));
    for (int i = 0; i < 4; i++) {
        string s1 = cfg->GetZoneFilePath(dns_domains[i]);
        EXPECT_TRUE(FileExists(s1.c_str()));
    }
    for (int i = 4; i < 17; i++) {
        string s1 = cfg->GetZoneFilePath(dns_domains[i]);
        EXPECT_FALSE(FileExists(s1.c_str()));
    }
    EXPECT_EQ("false", GetRecord("new-DNS", "ptr-record").installed);
    EXPECT_FALSE(HasPendingReverseUpdates("new-DNS"));

    // change external-visible and reverse_resolution fields to true
    boost::replace_all(content, "false", "true");
    EXPECT_TRUE(parser_.Parse(content));
    task_util::WaitForIdle();
    EXPECT_TRUE(FilesEqual(cfg->named_config_file().c_str(),
                "controller/src/dns/testdata/named.conf.4"));
    for (int i = 0; i < 17; i++) {
        string s1 = cfg->GetZoneFilePath(dns_domains[i]);
        EXPECT_TRUE(FileExists(s1.c_str()));
    }
    EXPECT_EQ("true", GetRecord("new-DNS", "ptr-record").installed);

    string ptr_delete(ptr_record);
    boost::replace_all(ptr_delete, "<config>", "<delete>");
    boost::replace_all(ptr_delete, "</config>", "</delete>");
    EXPECT_TRUE(parser_.Parse(ptr_delete));
    task_util::WaitForIdle();

    const char config_change[] = "\
<config>\
    <virtual-network-network-ipam ipam='ipam2' vn='vn3'> \
        <ipam-subnets> \
            <subnet> \
                <ip-prefix>2.2.3.64</ip-prefix> \
                <ip-prefix-len>30</ip-prefix-len> \
            </subnet> \
            <default-gateway>2.2.3.254</default-gateway> \
        </ipam-subnets> \
        <ipam-subnets> \
            <subnet> \
                <ip-prefix>25.2.3.0</ip-prefix> \
                <ip-prefix-len>24</ip-prefix-len> \
            </subnet> \
            <default-gateway>25.2.3.254</default-gateway> \
        </ipam-subnets> \
    </virtual-network-network-ipam> \
</config>\
";
    EXPECT_TRUE(parser_.Parse(config_change));
    task_util::WaitForIdle();
    for (int i = 0; i < 17; i++) {
        string s1 = cfg->GetZoneFilePath(dns_domains[i]);
        EXPECT_TRUE(FileExists(s1.c_str()));
    }
    string zone = "3.2.25.in-addr.arpa";
    string s1 = cfg->GetZoneFilePath(zone);
    EXPECT_TRUE(FileExists(s1.c_str()));
    EXPECT_TRUE(FilesEqual(cfg->named_config_file().c_str(),
                "controller/src/dns/testdata/named.conf.5"));

    const char config_change_1[] = "\
<config>\
    <virtual-network-network-ipam ipam='ipam1' vn='vn1'> \
        <ipam-subnets> \
            <subnet> \
                <ip-prefix>1.2.3.0</ip-prefix> \
                <ip-prefix-len>24</ip-prefix-len> \
            </subnet> \
            <default-gateway>1.2.3.254</default-gateway> \
        </ipam-subnets> \
    </virtual-network-network-ipam> \
    <virtual-network-network-ipam ipam='ipam4' vn='vn8'> \
        <ipam-subnets> \
            <subnet> \
                <ip-prefix>129.2.3.0</ip-prefix> \
                <ip-prefix-len>24</ip-prefix-len> \
            </subnet> \
            <default-gateway>129.2.3.254</default-gateway> \
        </ipam-subnets> \
        <ipam-subnets> \
            <subnet> \
                <ip-prefix>130.2.3.0</ip-prefix> \
                <ip-prefix-len>24</ip-prefix-len> \
            </subnet> \
            <default-gateway>130.2.3.254</default-gateway> \
        </ipam-subnets> \
    </virtual-network-network-ipam> \
    <virtual-network-network-ipam ipam='ipam2' vn='vn3'> \
        <ipam-subnets> \
            <subnet> \
                <ip-prefix>25.2.3.0</ip-prefix> \
                <ip-prefix-len>24</ip-prefix-len> \
            </subnet> \
            <default-gateway>25.2.3.254</default-gateway> \
        </ipam-subnets> \
    </virtual-network-network-ipam> \
    <virtual-network-network-ipam ipam='ipam4' vn='vn4'> \
        <ipam-subnets> \
            <subnet> \
                <ip-prefix>13.3.0.0</ip-prefix> \
                <ip-prefix-len>22</ip-prefix-len> \
            </subnet> \
            <default-gateway>13.3.13.254</default-gateway> \
        </ipam-subnets> \
    </virtual-network-network-ipam> \
</config>\
";

    string new_dns_domains[] = {
        "3.2.129.in-addr.arpa",
        "3.2.130.in-addr.arpa",
        "3.2.25.in-addr.arpa",
    };

    EXPECT_TRUE(parser_.Parse(config_change_1));
    task_util::WaitForIdle();
    EXPECT_TRUE(FilesEqual(cfg->named_config_file().c_str(),
                "controller/src/dns/testdata/named.conf.6"));
    for (int i = 0; i < 12; i++) {
        string s1 = cfg->GetZoneFilePath(dns_domains[i]);
        EXPECT_TRUE(FileExists(s1.c_str()));
    }
    for (int i = 0; i < 3; i++) {
        string s1 = cfg->GetZoneFilePath(new_dns_domains[i]);
        EXPECT_TRUE(FileExists(s1.c_str()));
    }
    for (int i = 12; i < 17; i++) {
        string s1 = cfg->GetZoneFilePath(dns_domains[i]);
        EXPECT_FALSE(FileExists(s1.c_str()));
    }

    const char config_change_2[] = "\
<delete>\
    <virtual-network-network-ipam ipam='ipam4' vn='vn8'> \
        <ipam-subnets> \
            <subnet> \
                <ip-prefix>129.2.3.0</ip-prefix> \
                <ip-prefix-len>24</ip-prefix-len> \
            </subnet> \
            <default-gateway>129.2.3.254</default-gateway> \
        </ipam-subnets> \
        <ipam-subnets> \
            <subnet> \
                <ip-prefix>130.2.3.0</ip-prefix> \
                <ip-prefix-len>24</ip-prefix-len> \
            </subnet> \
            <default-gateway>130.2.3.254</default-gateway> \
        </ipam-subnets> \
    </virtual-network-network-ipam> \
    <virtual-network-network-ipam ipam='ipam4' vn='vn7'> \
        <ipam-subnets> \
            <subnet> \
                <ip-prefix>12.2.13.0</ip-prefix> \
                <ip-prefix-len>24</ip-prefix-len> \
            </subnet> \
            <default-gateway>12.2.13.254</default-gateway> \
        </ipam-subnets> \
        <ipam-subnets> \
            <subnet> \
                <ip-prefix>13.3.0.0</ip-prefix> \
                <ip-prefix-len>22</ip-prefix-len> \
            </subnet> \
            <default-gateway>13.3.13.254</default-gateway> \
        </ipam-subnets> \
    </virtual-network-network-ipam> \
</delete>\
";

    EXPECT_TRUE(parser_.Parse(config_change_2));
    task_util::WaitForIdle();
    EXPECT_TRUE(FilesEqual(cfg->named_config_file().c_str(),
                "controller/src/dns/testdata/named.conf.7"));

    const char config_change_3[] = "\
<delete>\
    <virtual-network-network-ipam ipam='ipam4' vn='vn4'> \
        <ipam-subnets> \
            <subnet> \
                <ip-prefix>13.3.0.0</ip-prefix> \
                <ip-prefix-len>22</ip-prefix-len> \
            </subnet> \
            <default-gateway>13.3.13.254</default-gateway> \
        </ipam-subnets> \
    </virtual-network-network-ipam> \
    <network-ipam name='ipam4'> \
        <ipam-method>dhcp</ipam-method> \
        <ipam-dns-method>virtual-dns-server</ipam-dns-method> \
        <ipam-dns-server> \
            <virtual-dns-server-name>last-DNS1</virtual-dns-server-name> \
        </ipam-dns-server> \
        <dhcp-option-list></dhcp-option-list> \
    </network-ipam> \
</delete>\
";

    string deleted_domains[] = {
        "3.2.129.in-addr.arpa",
        "3.2.130.in-addr.arpa",
        "13.2.12.in-addr.arpa",
        "0.3.13.in-addr.arpa",
        "1.3.13.in-addr.arpa",
        "2.3.13.in-addr.arpa",
        "3.3.13.in-addr.arpa",
    };

    string remaining_domains[] = {
        "3.2.25.in-addr.arpa",
        "192.1.1.in-addr.arpa",
        "193.1.1.in-addr.arpa",
        "3.2.1.in-addr.arpa",
    };

    EXPECT_TRUE(parser_.Parse(config_change_3));
    task_util::WaitForIdle();
    EXPECT_TRUE(FilesEqual(cfg->named_config_file().c_str(),
                "controller/src/dns/testdata/named.conf.8"));
    for (int i = 0; i < 7; i++) {
        string s1 = cfg->GetZoneFilePath(deleted_domains[i]);
        EXPECT_FALSE(FileExists(s1.c_str()));
    }
    for (int i = 0; i < 4; i++) {
        string s1 = cfg->GetZoneFilePath(remaining_domains[i]);
        EXPECT_TRUE(FileExists(s1.c_str()));
    }

    const char config_change_4[] = "\
<config>\
    <network-ipam name='ipam1'> \
        <ipam-method>dhcp</ipam-method> \
        <ipam-dns-method>virtual-dns-server</ipam-dns-method> \
        <ipam-dns-server> \
            <virtual-dns-server-name>test-DNS</virtual-dns-server-name> \
        </ipam-dns-server> \
        <dhcp-option-list></dhcp-option-list> \
    </network-ipam> \
</config>\
";
    EXPECT_TRUE(parser_.Parse(config_change_4));
    task_util::WaitForIdle();

    boost::replace_all(content, "<config>", "<delete>");
    boost::replace_all(content, "</config>", "</delete>");
    EXPECT_TRUE(parser_.Parse(content));
    task_util::WaitForIdle();

    for (int i = 0; i < 17; i++) {
        string s1 = cfg->GetZoneFilePath(dns_domains[i]);
        EXPECT_FALSE(FileExists(s1.c_str()));
    }
    for (int i = 0; i < 3; i++) {
        string s1 = cfg->GetZoneFilePath(new_dns_domains[i]);
        EXPECT_FALSE(FileExists(s1.c_str()));
    }
}

TEST_F(DnsBindTest, ReorderedExternalReverseResolutionDisabled) {
    string content = FileRead("controller/src/dns/testdata/config_test_2_disable_flags.xml");
    EXPECT_TRUE(parser_.Parse(content));
    task_util::WaitForIdle();
    NamedConfigTest *cfg = static_cast<NamedConfigTest *>(NamedConfig::GetNamedConfigObject());

    string dns_domains[] = {
        "contrail.juniper.net",
        "test.example.com",
        "test.juniper.net",
        "test1.juniper.net",
        "192.1.1.in-addr.arpa",
        "193.1.1.in-addr.arpa",
        "13.2.12.in-addr.arpa",
        "0.3.13.in-addr.arpa",
        "1.3.13.in-addr.arpa",
        "2.3.13.in-addr.arpa",
        "3.3.13.in-addr.arpa",
        "3.2.1.in-addr.arpa",
        "6.5.4.in-addr.arpa",
        "64.3.2.2.in-addr.arpa",
        "65.3.2.2.in-addr.arpa",
        "66.3.2.2.in-addr.arpa",
        "67.3.2.2.in-addr.arpa",
    };

    EXPECT_TRUE(FilesEqual(cfg->named_config_file().c_str(),
                "controller/src/dns/testdata/named.conf.rr_ext_disabled"));
    for (int i = 0; i < 4; i++) {
        string s1 = cfg->GetZoneFilePath(dns_domains[i]);
        EXPECT_TRUE(FileExists(s1.c_str()));
    }
    for (int i = 4; i < 17; i++) {
        string s1 = cfg->GetZoneFilePath(dns_domains[i]);
        EXPECT_FALSE(FileExists(s1.c_str()));
    }

    EXPECT_TRUE(FileExists("rndc.conf"));
    EXPECT_TRUE(FilesEqual("rndc.conf",
                           "controller/src/dns/testdata/rndc.conf"));

    // Case1 : Add subnet to an ipam
    const char config_change[] = "\
<config>\
    <virtual-network-network-ipam ipam='ipam2' vn='vn3'> \
        <ipam-subnets> \
            <subnet> \
                <ip-prefix>2.2.3.64</ip-prefix> \
                <ip-prefix-len>30</ip-prefix-len> \
            </subnet> \
            <default-gateway>2.2.3.254</default-gateway> \
        </ipam-subnets> \
        <ipam-subnets> \
            <subnet> \
                <ip-prefix>25.2.3.0</ip-prefix> \
                <ip-prefix-len>24</ip-prefix-len> \
            </subnet> \
            <default-gateway>25.2.3.254</default-gateway> \
        </ipam-subnets> \
    </virtual-network-network-ipam> \
</config>\
";
    EXPECT_TRUE(parser_.Parse(config_change));
    task_util::WaitForIdle();
    for (int i = 0; i < 4; i++) {
        string s1 = cfg->GetZoneFilePath(dns_domains[i]);
        EXPECT_TRUE(FileExists(s1.c_str()));
    }
    for (int i = 4; i < 17; i++) {
        string s1 = cfg->GetZoneFilePath(dns_domains[i]);
        EXPECT_FALSE(FileExists(s1.c_str()));
    }

    string zone = "3.2.25.in-addr.arpa";
    string s1 = cfg->GetZoneFilePath(zone);
    EXPECT_FALSE(FileExists(s1.c_str()));
    EXPECT_TRUE(FilesEqual(cfg->named_config_file().c_str(),
                "controller/src/dns/testdata/named.conf.rr_ext_disabled"));

    // Case 2: Add and Delete a subnet from an ipam
    const char config_change_1[] = "\
<config>\
    <virtual-network-network-ipam ipam='ipam1' vn='vn1'> \
        <ipam-subnets> \
            <subnet> \
                <ip-prefix>1.2.3.0</ip-prefix> \
                <ip-prefix-len>24</ip-prefix-len> \
            </subnet> \
            <default-gateway>1.2.3.254</default-gateway> \
        </ipam-subnets> \
    </virtual-network-network-ipam> \
    <virtual-network-network-ipam ipam='ipam4' vn='vn8'> \
        <ipam-subnets> \
            <subnet> \
                <ip-prefix>129.2.3.0</ip-prefix> \
                <ip-prefix-len>24</ip-prefix-len> \
            </subnet> \
            <default-gateway>129.2.3.254</default-gateway> \
        </ipam-subnets> \
        <ipam-subnets> \
            <subnet> \
                <ip-prefix>130.2.3.0</ip-prefix> \
                <ip-prefix-len>24</ip-prefix-len> \
            </subnet> \
            <default-gateway>130.2.3.254</default-gateway> \
        </ipam-subnets> \
    </virtual-network-network-ipam> \
    <virtual-network-network-ipam ipam='ipam2' vn='vn3'> \
        <ipam-subnets> \
            <subnet> \
                <ip-prefix>25.2.3.0</ip-prefix> \
                <ip-prefix-len>24</ip-prefix-len> \
            </subnet> \
            <default-gateway>25.2.3.254</default-gateway> \
        </ipam-subnets> \
    </virtual-network-network-ipam> \
    <virtual-network-network-ipam ipam='ipam4' vn='vn4'> \
        <ipam-subnets> \
            <subnet> \
                <ip-prefix>13.3.0.0</ip-prefix> \
                <ip-prefix-len>22</ip-prefix-len> \
            </subnet> \
            <default-gateway>13.3.13.254</default-gateway> \
        </ipam-subnets> \
    </virtual-network-network-ipam> \
</config>\
";

    string new_dns_domains[] = {
        "3.2.129.in-addr.arpa",
        "3.2.130.in-addr.arpa",
    };


    EXPECT_TRUE(parser_.Parse(config_change_1));
    task_util::WaitForIdle();
    EXPECT_TRUE(FilesEqual(cfg->named_config_file().c_str(),
                "controller/src/dns/testdata/named.conf.rr_ext_disabled"));

    for (int i = 0; i < 4; i++) {
        string s1 = cfg->GetZoneFilePath(dns_domains[i]);
        EXPECT_TRUE(FileExists(s1.c_str()));
    }
    for (int i = 4; i < 17; i++) {
        string s1 = cfg->GetZoneFilePath(dns_domains[i]);
        EXPECT_FALSE(FileExists(s1.c_str()));
    }
    for (int i = 0; i < 2; i++) {
        string s1 = cfg->GetZoneFilePath(new_dns_domains[i]);
        EXPECT_FALSE(FileExists(s1.c_str()));
    }

    const char config_change_2[] = "\
<delete>\
    <virtual-network-network-ipam ipam='ipam4' vn='vn8'> \
        <ipam-subnets> \
            <subnet> \
                <ip-prefix>129.2.3.0</ip-prefix> \
                <ip-prefix-len>24</ip-prefix-len> \
            </subnet> \
            <default-gateway>129.2.3.254</default-gateway> \
        </ipam-subnets> \
        <ipam-subnets> \
            <subnet> \
                <ip-prefix>130.2.3.0</ip-prefix> \
                <ip-prefix-len>24</ip-prefix-len> \
            </subnet> \
            <default-gateway>130.2.3.254</default-gateway> \
        </ipam-subnets> \
    </virtual-network-network-ipam> \
    <virtual-network-network-ipam ipam='ipam4' vn='vn7'> \
        <ipam-subnets> \
            <subnet> \
                <ip-prefix>12.2.13.0</ip-prefix> \
                <ip-prefix-len>24</ip-prefix-len> \
            </subnet> \
            <default-gateway>12.2.13.254</default-gateway> \
        </ipam-subnets> \
        <ipam-subnets> \
            <subnet> \
                <ip-prefix>13.3.0.0</ip-prefix> \
                <ip-prefix-len>22</ip-prefix-len> \
            </subnet> \
            <default-gateway>13.3.13.254</default-gateway> \
        </ipam-subnets> \
    </virtual-network-network-ipam> \
</delete>\
";

    EXPECT_TRUE(parser_.Parse(config_change_2));
    task_util::WaitForIdle();

    string deleted_dns_subnets[] = {
        "3.2.129.in-addr.arpa",
        "3.2.130.in-addr.arpa",
        "13.2.12.in-addr.arpa",
    };

    for (int i = 0; i < 3; i++) {
        string s1 = cfg->GetZoneFilePath(deleted_dns_subnets[i]);
        EXPECT_FALSE(FileExists(s1.c_str()));
    }
    EXPECT_TRUE(FilesEqual(cfg->named_config_file().c_str(),
                "controller/src/dns/testdata/named.conf.rr_ext_disabled"));

    const char config_change_3[] = "\
<delete>\
    <virtual-network-network-ipam ipam='ipam4' vn='vn4'> \
        <ipam-subnets> \
            <subnet> \
                <ip-prefix>13.3.0.0</ip-prefix> \
                <ip-prefix-len>22</ip-prefix-len> \
            </subnet> \
            <default-gateway>13.3.13.254</default-gateway> \
        </ipam-subnets> \
    </virtual-network-network-ipam> \
    <network-ipam name='ipam4'> \
        <ipam-method>dhcp</ipam-method> \
        <ipam-dns-method>virtual-dns-server</ipam-dns-method> \
        <ipam-dns-server> \
            <virtual-dns-server-name>last-DNS1</virtual-dns-server-name> \
        </ipam-dns-server> \
        <dhcp-option-list></dhcp-option-list> \
    </network-ipam> \
</delete>\
";

    string deleted_domains[] = {
        "3.2.129.in-addr.arpa",
        "3.2.130.in-addr.arpa",
        "0.3.13.in-addr.arpa",
        "13.2.12.in-addr.arpa",
        "1.3.13.in-addr.arpa",
        "2.3.13.in-addr.arpa",
        "3.3.13.in-addr.arpa",
    };

    string remaining_domains[] = {
        "192.1.1.in-addr.arpa",
        "193.1.1.in-addr.arpa",
        "3.2.1.in-addr.arpa",
        "3.2.25.in-addr.arpa",
    };

    EXPECT_TRUE(parser_.Parse(config_change_3));
    task_util::WaitForIdle();
    EXPECT_TRUE(FilesEqual(cfg->named_config_file().c_str(),
                "controller/src/dns/testdata/named.conf.rr_ext_disabled"));
    for (int i = 0; i < 7; i++) {
        string s1 = cfg->GetZoneFilePath(deleted_domains[i]);
        EXPECT_FALSE(FileExists(s1.c_str()));
    }
    for (int i = 0; i < 4; i++) {
        string s1 = cfg->GetZoneFilePath(remaining_domains[i]);
        EXPECT_FALSE(FileExists(s1.c_str()));
    }

    const char config_change_4[] = "\
<config>\
    <network-ipam name='ipam1'> \
        <ipam-method>dhcp</ipam-method> \
        <ipam-dns-method>virtual-dns-server</ipam-dns-method> \
        <ipam-dns-server> \
            <virtual-dns-server-name>test-DNS</virtual-dns-server-name> \
        </ipam-dns-server> \
        <dhcp-option-list></dhcp-option-list> \
    </network-ipam> \
</config>\
";
    EXPECT_TRUE(parser_.Parse(config_change_4));
    task_util::WaitForIdle();

    boost::replace_all(content, "<config>", "<delete>");
    boost::replace_all(content, "</config>", "</delete>");
    EXPECT_TRUE(parser_.Parse(content));
    task_util::WaitForIdle();

    for (int i = 0; i < 17; i++) {
        string s1 = cfg->GetZoneFilePath(dns_domains[i]);
        EXPECT_FALSE(FileExists(s1.c_str()));
    }
}

TEST_F(DnsBindTest, DnsIp6ReverseZone) {
    string content = FileRead("controller/src/dns/testdata/config_test_ip6.xml");
    EXPECT_TRUE(parser_.Parse(content));
    task_util::WaitForIdle();
    NamedConfigTest *cfg = static_cast<NamedConfigTest *>(NamedConfig::GetNamedConfigObject());

    EXPECT_TRUE(FilesEqual(cfg->named_config_file().c_str(),
                "controller/src/dns/testdata/named.conf.ip6_1"));

    string dns_domains[] = {
        "3.2.1.in-addr.arpa",
        "3.9.a.5.9.9.a.e.7.6.8.e.2.b.d.f.ip6.arpa",
        "test.example.com",
    };
    for (int i = 0; i < 3; i++) {
        string s1 = cfg->GetZoneFilePath(dns_domains[i]);
        EXPECT_TRUE(FileExists(s1.c_str()));
    }

    // XXX: Note it doesn't test that actual DNS updates were sent
    // That's because DnsManager is not easy to test.

    const char config_change_1[] = "\
<config>\
    <virtual-network-network-ipam ipam='ipam1' vn='vn2'> \
        <ipam-subnets> \
            <subnet> \
                <ip-prefix>fd94:b576:5b1d:6aa3::</ip-prefix> \
                <ip-prefix-len>65</ip-prefix-len> \
            </subnet> \
            <default-gateway>fd94:b576:5b1d:6aa3::1</default-gateway> \
        </ipam-subnets> \
    </virtual-network-network-ipam> \
</config>\
";
    EXPECT_TRUE(parser_.Parse(config_change_1));
    task_util::WaitForIdle();

    EXPECT_TRUE(FilesEqual(cfg->named_config_file().c_str(),
                "controller/src/dns/testdata/named.conf.ip6_2"));

    string new_domains[] = {
        "0.3.a.a.6.d.1.b.5.6.7.5.b.4.9.d.f.ip6.arpa.",
        "1.3.a.a.6.d.1.b.5.6.7.5.b.4.9.d.f.ip6.arpa.",
        "2.3.a.a.6.d.1.b.5.6.7.5.b.4.9.d.f.ip6.arpa.",
        "3.3.a.a.6.d.1.b.5.6.7.5.b.4.9.d.f.ip6.arpa.",
        "4.3.a.a.6.d.1.b.5.6.7.5.b.4.9.d.f.ip6.arpa.",
        "5.3.a.a.6.d.1.b.5.6.7.5.b.4.9.d.f.ip6.arpa.",
        "6.3.a.a.6.d.1.b.5.6.7.5.b.4.9.d.f.ip6.arpa.",
        "7.3.a.a.6.d.1.b.5.6.7.5.b.4.9.d.f.ip6.arpa.",
    };
    for (int i = 0; i < 8; i++) {
        string s1 = cfg->GetZoneFilePath(new_domains[i]);
        EXPECT_TRUE(FileExists(s1.c_str()));
    }

    // XXX: Check new domains
    const char config_change_2[] = "\
<delete>\
    <virtual-network-network-ipam ipam='ipam1' vn='vn2'> \
        <ipam-subnets> \
            <subnet> \
                <ip-prefix>fd94:b576:5b1d:6aa3::</ip-prefix> \
                <ip-prefix-len>65</ip-prefix-len> \
            </subnet> \
            <default-gateway>fd94:b576:5b1d:6aa3::1</default-gateway> \
        </ipam-subnets> \
    </virtual-network-network-ipam> \
</delete>\
";
    EXPECT_TRUE(parser_.Parse(config_change_2));
    task_util::WaitForIdle();

    EXPECT_TRUE(FilesEqual(cfg->named_config_file().c_str(),
                "controller/src/dns/testdata/named.conf.ip6_1"));
    for (int i = 0; i < 8; i++) {
        string s1 = cfg->GetZoneFilePath(new_domains[i]);
        EXPECT_FALSE(FileExists(s1.c_str()));
    }

    boost::replace_all(content, "<config>", "<delete>");
    boost::replace_all(content, "</config>", "</delete>");
    EXPECT_TRUE(parser_.Parse(content));
    task_util::WaitForIdle();

    for (int i = 0; i < 3; i++) {
        string s1 = cfg->GetZoneFilePath(dns_domains[i]);
        EXPECT_FALSE(FileExists(s1.c_str()));
    }
}

TEST_F(DnsBindTest, DnsClassTest) {
    std::string cl = BindUtil::DnsClass(4);
    EXPECT_TRUE(cl == "4");
}

#define MAX_ITEMS 3
std::string names[MAX_ITEMS] = {"www.google.com",
                                "www.cnn.com",
                                "test.example.com",
                               };
std::string addresses[MAX_ITEMS] = {"1.2.3.4",
                                    "5.6.7.8",
                                    "1.1.2.2",
                                   };
std::string auth_names[MAX_ITEMS] = {"ns.google.com",
                                     "ns.cnn.com",
                                     "ns1.test.example.com"
                                    };

// Check the parsing of a DNS Request
TEST_F(DnsBindTest, DnsRequestParse) {
    uint8_t buf[1024];
    DnsItems in, out;
    for (int i = 0; i < 3; i++) {
        DnsItem item;
        item.type = DNS_A_RECORD;
        item.name = names[i];
        in.push_back(item);
    }

    dnshdr *dns = (dnshdr *) buf;
    BindUtil::BuildDnsHeader(dns, 0x0102, DNS_QUERY_REQUEST, DNS_OPCODE_QUERY,
                             1, 0, 0, in.size());

    uint16_t len = sizeof(dnshdr);
    uint8_t *ques = (uint8_t *) (dns + 1);
    for (DnsItems::const_iterator it = in.begin(); it != in.end(); ++it) {
        ques = BindUtil::AddQuestionSection(ques, (*it).name, (*it).type,
                                            (*it).eclass, len);
    }

    uint16_t parselen;
    EXPECT_TRUE(BindUtil::ParseDnsQuery(buf, len, &parselen, out));
    EXPECT_TRUE(parselen == len);
    EXPECT_TRUE(in == out);
}

// Check parsing when request has no sections
TEST_F(DnsBindTest, DnsRequestZeroSections) {
    uint8_t buf[1024];
    DnsItems out;

    dnshdr *dns = (dnshdr *) buf;
    BindUtil::BuildDnsHeader(dns, 0x0102, DNS_QUERY_REQUEST, DNS_OPCODE_QUERY,
                             0, 0, 0, 0);

    uint16_t len = sizeof(dnshdr);
    uint16_t parselen;
    // Parsing should fail as there is no data
    EXPECT_FALSE(BindUtil::ParseDnsQuery(buf, len, &parselen, out));
}

// Check the parsing of an error DNS Request
TEST_F(DnsBindTest, DnsRequestErrorParse) {
    uint8_t buf[1024];
    DnsItems in, out;
    for (int i = 0; i < 3; i++) {
        DnsItem item;
        item.type  = DNS_A_RECORD;
        item.name = names[i];
        in.push_back(item);
    }

    dnshdr *dns = (dnshdr *) buf;
    // set the request count to 5000, but dont send that data
    BindUtil::BuildDnsHeader(dns, 0x0102, DNS_QUERY_REQUEST, DNS_OPCODE_QUERY,
                             1, 0, 0, 5000);

    uint16_t len = sizeof(dnshdr);
    uint8_t *ques = (uint8_t *) (dns + 1);
    for (DnsItems::const_iterator it = in.begin(); it != in.end(); ++it) {
        ques = BindUtil::AddQuestionSection(ques, (*it).name, (*it).type,
                                            (*it).eclass, len);
    }

    uint16_t parselen;
    // Parsing should fail as data is not correct
    EXPECT_FALSE(BindUtil::ParseDnsQuery(buf, len, &parselen, out));
}

// Check the parsing of a DNS Response
TEST_F(DnsBindTest, DnsResponseParse) {
    uint8_t buf[1024];
    DnsItems out;
    int count = 3;
    DnsItems ans_in, auth_in, add_in;
    for (int i = 0; i < count; i++) {
        DnsItem item;
        item.eclass = DNS_CLASS_IN;
        item.type = DNS_A_RECORD;
        item.ttl = 100;
        item.name = names[i];
        item.data = addresses[i];
        ans_in.push_back(item);

        item.type = DNS_NS_RECORD;
        item.name = auth_names[i];
        auth_in.push_back(item);
    }

    dnshdr *dns = (dnshdr *) buf;
    BindUtil::BuildDnsHeader(dns, 0x0102, DNS_QUERY_RESPONSE, DNS_OPCODE_QUERY,
                             0, 0, 0, 0);
    dns->ques_rrcount = htons(count);
    dns->ans_rrcount = htons(count);
    dns->auth_rrcount = htons(3);
    dns->add_rrcount = htons(1);
    uint16_t len = sizeof(dnshdr);
    uint8_t *ptr = (uint8_t *) (dns + 1);
    for (int i = 0; i < count; i++)
        ptr = BindUtil::AddQuestionSection(ptr, names[i],
                                           DNS_A_RECORD, DNS_CLASS_IN, len);
    for (DnsItems::iterator it = ans_in.begin(); it != ans_in.end(); it++)
        ptr = BindUtil::AddAnswerSection(ptr, *it, len);

    for (DnsItems::iterator it = auth_in.begin(); it != auth_in.end(); it++)
        ptr = BindUtil::AddAnswerSection(ptr, *it, len);

    DnsItem add_item;
    add_item.eclass = DNS_CLASS_IN;
    add_item.type = DNS_TYPE_SOA;
    add_item.ttl = 2000;
    add_item.soa.primary_ns = auth_names[0];
    add_item.soa.mailbox = "mx" + auth_names[0];
    add_item.soa.serial = 100;
    add_item.soa.refresh = 500;
    add_item.soa.expiry = 1000;
    add_in.push_back(add_item);
    ptr = BindUtil::AddAnswerSection(ptr, add_item, len);

    uint16_t xid;
    dns_flags flags;
    DnsItems ques, ans, auth, add;
    EXPECT_TRUE(BindUtil::ParseDnsResponse(buf, len, xid, flags,
                ques, ans, auth, add));
    EXPECT_TRUE(ans == ans_in);
    EXPECT_TRUE(auth == auth_in);
    EXPECT_TRUE(add == add_in);
}

// Check the parsing of an error DNS Response
TEST_F(DnsBindTest, DnsResponseErrorParse) {
    uint8_t buf[1024];
    int count = 3;
    DnsItems ans_in, auth_in, add_in;
    for (int i = 0; i < count; i++) {
        DnsItem item;
        item.eclass = DNS_CLASS_IN;
        item.type = DNS_A_RECORD;
        item.ttl = 100;
        item.name = names[i];
        item.data = addresses[i];
        ans_in.push_back(item);

        item.type = DNS_NS_RECORD;
        item.name = auth_names[i];
        auth_in.push_back(item);
    }

    dnshdr *dns = (dnshdr *) buf;
    BindUtil::BuildDnsHeader(dns, 0x0102, DNS_QUERY_RESPONSE, DNS_OPCODE_QUERY,
                             0, 0, 0, 0);
    dns->ques_rrcount = htons(count);
    // send wrong count for answer
    dns->ans_rrcount = htons(10);
    dns->auth_rrcount = htons(3);
    dns->add_rrcount = htons(1);
    uint16_t len = sizeof(dnshdr);
    uint8_t *ptr = (uint8_t *) (dns + 1);
    for (int i = 0; i < count; i++)
        ptr = BindUtil::AddQuestionSection(ptr, names[i],
                                           DNS_A_RECORD, DNS_CLASS_IN, len);
    for (DnsItems::iterator it = ans_in.begin(); it != ans_in.end(); it++)
        ptr = BindUtil::AddAnswerSection(ptr, *it, len);

    uint16_t xid;
    dns_flags flags;
    DnsItems ques, ans, auth, add;
    EXPECT_FALSE(BindUtil::ParseDnsResponse(buf, len, xid, flags,
                 ques, ans, auth, add));
}

// Check the parsing of a DNS Update
TEST_F(DnsBindTest, DnsUpdateParse) {
    uint8_t buf[1024];
    int count = 2;
    DnsItems in;
    for (int i = 0; i < count; i++) {
        DnsItem item;
        item.eclass = DNS_CLASS_IN;
        item.type = DNS_A_RECORD;
        item.ttl = 100;
        item.name = names[i];
        item.data = addresses[i];
        in.push_back(item);
    }

    dnshdr *dns = (dnshdr *) buf;
    BindUtil::BuildDnsHeader(dns, 0x0102, DNS_QUERY_REQUEST, DNS_OPCODE_UPDATE,
                             0, 0, 0, 0);
    dns->ques_rrcount = htons(1);
    dns->auth_rrcount = htons(2);
    uint16_t len = sizeof(dnshdr);
    uint8_t *ptr = (uint8_t *) (dns + 1);
    ptr = BindUtil::AddQuestionSection(ptr, "new.zone",
                                       DNS_TYPE_SOA, DNS_CLASS_IN, len);
    for (DnsItems::iterator it = in.begin(); it != in.end(); it++)
        ptr = BindUtil::AddUpdate(ptr, *it, (*it).eclass, (*it).ttl, len);

    DnsUpdateData data;
    EXPECT_TRUE(BindUtil::ParseDnsUpdate(buf, len, data));
    EXPECT_TRUE(data.zone == "new.zone");
    EXPECT_TRUE(data.items == in);
}

// Check the parsing of an erroneous DNS Update
TEST_F(DnsBindTest, DnsUpdateErrorParse) {
    uint8_t buf[1024];
    int count = 2;
    DnsItems in;
    for (int i = 0; i < count; i++) {
        DnsItem item;
        item.eclass = DNS_CLASS_IN;
        item.type = DNS_A_RECORD;
        item.ttl = 100;
        item.name = names[i];
        item.data = addresses[i];
        in.push_back(item);
    }

    dnshdr *dns = (dnshdr *) buf;
    BindUtil::BuildDnsHeader(dns, 0x0102, DNS_QUERY_REQUEST, DNS_OPCODE_UPDATE,
                             0, 0, 0, 0);
    dns->ques_rrcount = htons(1);
    // add auth count as 3, with only 2 added in the packet
    dns->auth_rrcount = htons(3);
    uint16_t len = sizeof(dnshdr);
    uint8_t *ptr = (uint8_t *) (dns + 1);
    ptr = BindUtil::AddQuestionSection(ptr, "new.zone",
                                       DNS_TYPE_SOA, DNS_CLASS_IN, len);
    for (DnsItems::iterator it = in.begin(); it != in.end(); it++)
        ptr = BindUtil::AddUpdate(ptr, *it, (*it).eclass, (*it).ttl, len);

    DnsUpdateData data;
    EXPECT_FALSE(BindUtil::ParseDnsUpdate(buf, len, data));
}

// Check the parsing of a DNS SRV Response
TEST_F(DnsBindTest, DnsResponseSRVParse) {
    uint8_t buf[1024];
    int count = 1;
    DnsItems ans_in, auth_in, add_in;

    DnsItem item;
    item.eclass = DNS_CLASS_IN;
    item.type = DNS_SRV_RECORD;
    item.ttl = 100;
    item.name = "_rubygems._tcp.rubygems.org";
    item.srv.priority = 0;
    item.srv.weight = 1;
    item.srv.port = 80;
    item.srv.hostname = "api.rubygems.org";
    ans_in.push_back(item);

    dnshdr *dns = (dnshdr *) buf;
    BindUtil::BuildDnsHeader(dns, 0x0102, DNS_QUERY_RESPONSE, DNS_OPCODE_QUERY,
                             0, 0, 0, 0);
    dns->ques_rrcount = htons(count);
    dns->ans_rrcount = htons(count);
    dns->auth_rrcount = 0;
    dns->add_rrcount = 0;

    uint16_t len = sizeof(dnshdr);
    uint8_t *ptr = (uint8_t *) (dns + 1);
    for (int i = 0; i < count; i++)
        ptr = BindUtil::AddQuestionSection(ptr, "_rubygems._tcp.rubygems.org",
                                           DNS_SRV_RECORD, DNS_CLASS_IN, len);
    for (DnsItems::iterator it = ans_in.begin(); it != ans_in.end(); it++)
        ptr = BindUtil::AddAnswerSection(ptr, *it, len);

    uint16_t xid;
    dns_flags flags;
    DnsItems ques, ans, auth, add;
    EXPECT_TRUE(BindUtil::ParseDnsResponse(buf, len, xid, flags,
                 ques, ans, auth, add));
    EXPECT_TRUE(ans == ans_in);
}

// Check the parsing of a TXT record
TEST_F(DnsBindTest, DnsResponseTxtParse) {
    uint8_t buf[1024];
    DnsItems ans_in;
    DnsItem item;
    item.eclass = DNS_CLASS_IN;
    item.type = DNS_TXT_RECORD;
    item.ttl = 100;
    item.name = "google.com";
    item.data = "v=spf1 include:_spf.google.com ~all";
    ans_in.push_back(item);

    dnshdr *dns = (dnshdr *) buf;
    BindUtil::BuildDnsHeader(dns, 0x0102, DNS_QUERY_RESPONSE, DNS_OPCODE_QUERY,
                             0, 0, 0, 0);
    dns->ques_rrcount = htons(1);
    dns->ans_rrcount = htons(1);
    dns->auth_rrcount = 0;
    dns->add_rrcount = 0;

    uint16_t len = sizeof(dnshdr);
    uint8_t *ptr = (uint8_t *) (dns + 1);
    ptr = BindUtil::AddQuestionSection(ptr, "google.com",
                                       DNS_TXT_RECORD, DNS_CLASS_IN, len);
    for (DnsItems::iterator it = ans_in.begin(); it != ans_in.end(); it++)
         ptr = BindUtil::AddAnswerSection(ptr, *it, len);

    uint16_t xid;
    dns_flags flags;
    DnsItems ques, ans, auth, add;
    EXPECT_TRUE(BindUtil::ParseDnsResponse(buf, len, xid, flags,
                ques, ans, auth, add));
    EXPECT_TRUE(ans == ans_in);
}

TEST_F(DnsBindTest, RecordMigration) {
    // UT to check record add/del with source name field set in dns record
    // Create vdns: test-DNS with record name: record1
    string content = FileRead("controller/src/dns/testdata/config_test_record_migration.xml");
    EXPECT_TRUE(parser_.Parse(content));
    task_util::WaitForIdle();

    // Verify that record is added with correct record-source-name
    VirtualDnsRecordTraceData rec = GetRecord("test-DNS", "record1");
    EXPECT_EQ("localhost", rec.rec_source_name);

    // Start vm migration, add record request is send by compute where vm is migrated
    DnsItem a_items, update_items;
    a_items.name = "host1";
    a_items.eclass = DNS_CLASS_IN;
    a_items.type = DNS_A_RECORD;
    a_items.ttl = 25;
    a_items.data = "1.2.3.4";
    a_items.source_name = "newhost";
    Dns::GetDnsManager()->ProcessAgentUpdate(BindUtil::ADD_UPDATE, "record1", "test-DNS", a_items);
    task_util::WaitForIdle();

    // On receiving add record1 will be updated, with record-source-name updated to new compute node
    VirtualDnsRecordTraceData rec2 = GetRecord("test-DNS", "record1");
    EXPECT_EQ("newhost", rec2.rec_source_name);

    // Delete is send from compute from where vm is migrated
    update_items.name = "host1";
    update_items.eclass = DNS_CLASS_IN;
    update_items.type = DNS_A_RECORD;
    update_items.ttl = 0;
    update_items.data = "1.2.3.4";
    update_items.source_name = "localhost";
    Dns::GetDnsManager()->ProcessAgentUpdate(BindUtil::DELETE_UPDATE, "record1", "test-DNS", update_items);
    task_util::WaitForIdle();

    // since delete comes from different compute which sent add record is not deleted
    VirtualDnsRecordTraceData rec3 = GetRecord("test-DNS", "record1");
    EXPECT_EQ("newhost", rec3.rec_source_name);

   // Cleanup
    boost::replace_all(content, "<config>", "<delete>");
    boost::replace_all(content, "</config>", "</delete>");
    EXPECT_TRUE(parser_.Parse(content));
    task_util::WaitForIdle();
}

// The file is written at once, named is reconfigured in its turn.
TEST_F(DnsBindRollingTest, NamedIsToldWhenItIsItsTurn) {
    string content = FileRead("controller/src/dns/testdata/config_test_soa.xml");
    EXPECT_TRUE(parser_.Parse(content));
    task_util::WaitForIdle();
    NamedConfigRollingTest *cfg = config();
    const string zone = "soa.juniper.net";
    const string zone_file = cfg->GetZoneFilePath(zone);
    const string reverse_zone_file = cfg->GetZoneFilePath("3.2.1.in-addr.arpa");

    EXPECT_TRUE(cfg->IsReconfigPending());
    EXPECT_TRUE(FileExists(zone_file.c_str()));
    EXPECT_TRUE(FileExists(reverse_zone_file.c_str()));
    EXPECT_TRUE(ConfHasZone(cfg->named_config_file(), zone));
    EXPECT_FALSE(ConfHasZone(cfg->ToldFile(), zone));

    TakeTurn();
    EXPECT_TRUE(ConfHasZone(cfg->ToldFile(), zone));

    RemoveConfig(content);
    EXPECT_TRUE(cfg->IsReconfigPending());
    EXPECT_FALSE(ConfHasZone(cfg->named_config_file(), zone));
    EXPECT_TRUE(ConfHasZone(cfg->ToldFile(), zone));

    TakeTurn();
    EXPECT_FALSE(ConfHasZone(cfg->ToldFile(), zone));
    EXPECT_FALSE(FileExists(zone_file.c_str()));
    EXPECT_FALSE(FileExists(reverse_zone_file.c_str()));
}

// named goes away while waiting for the turn: the reset applies at once, the
// views come back in a turn once named is back.
TEST_F(DnsBindRollingTest, NamedGoesAwayWhileWaitingForTheTurn) {
    string content = FileRead("controller/src/dns/testdata/config_test_soa.xml");
    EXPECT_TRUE(parser_.Parse(content));
    task_util::WaitForIdle();
    NamedConfigRollingTest *cfg = config();
    const string zone = "soa.juniper.net";
    const string zone_file = cfg->GetZoneFilePath(zone);
    EXPECT_TRUE(cfg->IsReconfigPending());
    ASSERT_TRUE(cfg->lock()->WaitUntilAsked());

    cfg->Reset();
    EXPECT_FALSE(FileExists(zone_file.c_str()));
    EXPECT_FALSE(ConfHasZone(cfg->named_config_file(), zone));
    EXPECT_FALSE(ConfHasZone(cfg->ToldFile(), zone));

    TakeTurn();
    EXPECT_FALSE(ConfHasZone(cfg->ToldFile(), zone));

    // named is back: all views (DnsManager::UpdateAll()), in a turn.
    cfg->AddAllViews();
    TakeTurn();
    EXPECT_TRUE(ConfHasZone(cfg->ToldFile(), zone));
    EXPECT_EQ(3, cfg->lock()->locks());

    RemoveConfig(content);
    TakeTurn();
    EXPECT_FALSE(ConfHasZone(cfg->ToldFile(), zone));
    EXPECT_EQ(4, cfg->lock()->locks());
}

// Records of a view named has not loaded yet are kept while the turn takes;
// the retransmission limit applies after that.
TEST_F(DnsBindRollingTest, UpdatesOutlastTheWaitForTheTurn) {
    SetRetransmission(2, 60000);
    string content = FileRead("controller/src/dns/testdata/config_test_soa.xml");
    EXPECT_TRUE(parser_.Parse(content));
    task_util::WaitForIdle();
    NamedConfigRollingTest *cfg = config();
    EXPECT_TRUE(cfg->IsReconfigPending());
    const size_t updates = PendingUpdates();
    EXPECT_GT(updates, 0U);

    RetransmitPendingUpdates(10);
    EXPECT_EQ(updates, PendingUpdates());
    EXPECT_EQ(0U, DeportedUpdates());

    TakeTurn();
    for (int i = 0; i < 100 && PendingUpdates() > 0; i++) {
        RetransmitPendingUpdates(1);
    }
    EXPECT_EQ(0U, PendingUpdates());
    EXPECT_EQ(updates, DeportedUpdates());

    RemoveConfig(content);
    TakeTurn();
}

// Shutdown while the command runs.
TEST_F(DnsBindRollingTest, ShutsDownWhileNamedIsBeingTold) {
    string content = FileRead("controller/src/dns/testdata/config_test_soa.xml");
    EXPECT_TRUE(parser_.Parse(content));
    task_util::WaitForIdle();
    NamedConfigRollingTest *cfg = config();
    ASSERT_TRUE(cfg->lock()->WaitUntilAsked());
    RemoveConfig(content);

    cfg->set_apply_slow();
    cfg->lock()->Grant();
}

// Next Test Validates:
// - Real Kernel Socket Binding: Opens actual UDP sockets on 127.0.0.1 and verifies the kernel assigns distinct ephemeral UDP source ports (observed_client_ports().size() == 9) when client_port == 0.
// - Exact socket_index Demultiplexing: Confirms every echoed UDP packet triggers DnsRcvHandler on the exact socket_index that transmitted it.
// - Memory Cleanup: Frees received buffers via delete [] pkt inside rx_cb, verifying zero leaks under Valgrind/ASan.
TEST_F(DnsBindTest, BindResolverSocketPoolTest) {
    boost::asio::io_context io;
    MockDnsEchoServer server(io);

    std::vector<BindResolver::DnsServer> servers;
    servers.push_back(BindResolver::DnsServer("127.0.0.1", server.port()));

    std::vector<uint16_t> received_indices;
    auto rx_cb = [&received_indices](uint8_t *pkt, std::size_t len, uint16_t sock_idx) {
        received_indices.push_back(sock_idx);
        delete [] pkt;
    };

    // DnsManager constructor in DnsBindTest::SetUp already initialized BindResolver
    BindResolver::Shutdown();

    // 1. Single-socket clamping check: non-zero client_port forces pool_size = 1
    BindResolver::Init(io, servers, 15354, rx_cb, 0, 8);
    ASSERT_TRUE(BindResolver::Resolver() != NULL);
    EXPECT_EQ(1, BindResolver::Resolver()->GetSocketPoolSize());

    uint8_t *pkt1 = new uint8_t[32];
    memset(pkt1, 0xAB, 32);
    // Passing socket_index = 5 must wrap modulo 1 -> index 0
    EXPECT_TRUE(BindResolver::Resolver()->DnsSend(pkt1, 0, 32, 5));

    for (int i = 0; i < 50 && received_indices.empty(); ++i) {
        io.poll();
        usleep(1000);
    }
    EXPECT_EQ(1U, received_indices.size());
    EXPECT_EQ(0U, received_indices[0]);
    EXPECT_EQ(1U, server.observed_client_ports().size());
    BindResolver::Shutdown();

    // 2. Multi-socket pool check: client_port = 0 opens 8 distinct ephemeral sockets
    received_indices.clear();
    const uint16_t kTestPoolSize = 8;
    BindResolver::Init(io, servers, 0, rx_cb, 0, kTestPoolSize);
    ASSERT_TRUE(BindResolver::Resolver() != NULL);
    EXPECT_EQ(kTestPoolSize, BindResolver::Resolver()->GetSocketPoolSize());

    for (uint16_t idx = 0; idx < kTestPoolSize; ++idx) {
        uint8_t *pkt = new uint8_t[32];
        memset(pkt, static_cast<uint8_t>(idx + 1), 32);
        EXPECT_TRUE(BindResolver::Resolver()->DnsSend(pkt, 0, 32, idx));
    }

    for (int i = 0; i < 100 && received_indices.size() < kTestPoolSize; ++i) {
        io.poll();
        usleep(1000);
    }

    EXPECT_EQ(kTestPoolSize, received_indices.size());
    // Verify all 8 sockets used distinct kernel-assigned UDP source ports
    // (1 port from single-socket test + 8 ports from pool = 9 total observed ports)
    EXPECT_EQ(1U + kTestPoolSize, server.observed_client_ports().size());
    for (uint16_t idx = 0; idx < kTestPoolSize; ++idx) {
        EXPECT_NE(received_indices.end(),
                  std::find(received_indices.begin(), received_indices.end(), idx));
    }

    BindResolver::Shutdown();
    // Restore default BindResolver instance expected by DnsManager::Shutdown()
    BindResolver::Init(*Dns::GetEventManager()->io_service(), servers,
                       ContrailPorts::ContrailDnsClientUdpPort(),
                       boost::bind(&DnsManager::HandleUpdateResponse,
                                   &dns_manager_, _1, _2), 0, 1);
}

}  // namespace

int main(int argc, char **argv) {
    Dns::Init();

    // Bind to the client port first so that a new client port is used
    boost::system::error_code ec;
    boost::asio::ip::udp::socket sock(*Dns::GetEventManager()->io_service());
    boost::asio::ip::udp::endpoint ep(boost::asio::ip::address::
                                      from_string("0.0.0.0", ec),
                                      ContrailPorts::ContrailDnsClientUdpPort());
    sock.open(boost::asio::ip::udp::v4(), ec);
    assert(ec.value() == 0);
    sock.bind(ep, ec);

    ::testing::InitGoogleTest(&argc, argv);
    int error = RUN_ALL_TESTS();
    TaskScheduler::GetInstance()->Terminate();
    return error;
}

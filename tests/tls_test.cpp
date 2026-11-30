#include <gtest/gtest.h>

#include <chrono>
#include <optional>
#include <string>
#include <vector>

#include "crawler/async_crawler.h"
#include "fake_server.h"
#include "net/async_http.h"
#include "net/event_loop.h"
#include "net/http_request.h"

namespace {

    using Clock = std::chrono::steady_clock;

    struct Result {
        bool done = false;
        std::optional<mc::HttpResponse> resp;
        std::string err;
    };

    mc::Url https_url(int port, const std::string& path = "/") {
        mc::Url u;
        u.scheme = "https";
        u.host = "127.0.0.1";
        u.port = port;
        u.path = path;
        return u;
    }

    template <typename Done>
    bool run_until(mc::EventLoop& loop, mc::AsyncHttpClient& client, Done done, int limit_ms = 10000) {
        const auto end = Clock::now() + std::chrono::milliseconds(limit_ms);
        while (!done()) {
            if (Clock::now() > end) return false;
            client.tick();
            loop.poll(20);
        }
        return true;
    }

    Result fetch(const mc::Url& url, mc::TlsOptions tls, int timeout_sec = 5) {
        mc::EventLoop loop;
        mc::AsyncHttpClient client(loop, timeout_sec, std::move(tls));
        Result r;
        client.get(url, [&](std::optional<mc::HttpResponse> resp, const std::string& err) {
            r.done = true;
            r.resp = std::move(resp);
            r.err = err;
        });
        if (!run_until(loop, client, [&] { return r.done; })) r.err = "test: no result within the time limit";
        return r;
    }

// 两张自签名证书。静态局部变量：第一次用到时生成，进程结束时删除临时文件
    const TestCert& good_cert() {
        static TestCert c("IP:127.0.0.1,DNS:localhost");
        return c;
    }
    const TestCert& other_cert() {  // 域名对不上，也不是 good_cert 签的
        static TestCert c("DNS:wrong.example");
        return c;
    }

    mc::TlsOptions trust(const TestCert& c) {
        mc::TlsOptions t;
        t.ca_file = c.cert_path();
        return t;
    }

    FakeServer::Handler echo() {
        return [](const std::string& p, std::string* body) {
            *body = "hello " + p;
            return true;
        };
    }

}  // namespace

TEST(TlsTest, GetOverTls) {
FakeServer srv(echo(), 0, false, good_cert().ctx());
auto r = fetch(https_url(srv.port(), "/x"), trust(good_cert()));
ASSERT_TRUE(r.resp) << r.err;
EXPECT_EQ(r.resp->status, 200);
EXPECT_EQ(r.resp->body, "hello /x");
}

TEST(TlsTest, LargeBodySpansManyTlsRecords) {
// 300KB：需要十几条 TLS 记录。如果收尾时漏掉 OpenSSL 内部缓冲的数据，这里就会少几个字节
std::string expected(300000, 'x');
for (size_t i = 0; i < expected.size(); ++i) expected[i] = static_cast<char>('a' + i % 26);
FakeServer srv(
        [&](const std::string&, std::string* body) {
            *body = expected;
            return true;
        },
        0, false, good_cert().ctx());

auto r = fetch(https_url(srv.port()), trust(good_cert()));
ASSERT_TRUE(r.resp) << r.err;
EXPECT_EQ(r.resp->body.size(), expected.size());
EXPECT_TRUE(r.resp->body == expected);
}

TEST(TlsTest, UntrustedCertificateIsRejected) {
FakeServer srv(echo(), 0, false, good_cert().ctx());
// 客户端只信任 other_cert，服务端出示的是 good_cert：证书链不被信任
auto r = fetch(https_url(srv.port()), trust(other_cert()));
EXPECT_FALSE(r.resp);
EXPECT_EQ(r.err.rfind("tls: certificate verify failed", 0), 0u) << r.err;
EXPECT_EQ(srv.total(), 0);  // 握手阶段就失败了，一个 HTTP 请求都没有发出去
}

TEST(TlsTest, HostnameMismatchIsRejected) {
// 证书是客户端信任的（它自己就是信任锚），但只签给了 wrong.example，没有包含 127.0.0.1
FakeServer srv(echo(), 0, false, other_cert().ctx());
auto r = fetch(https_url(srv.port()), trust(other_cert()));
EXPECT_FALSE(r.resp);
EXPECT_EQ(r.err.rfind("tls: certificate verify failed", 0), 0u) << r.err;
EXPECT_NE(r.err.find("mismatch"), std::string::npos) << r.err;
}

TEST(TlsTest, InsecureModeSkipsVerification) {
FakeServer srv(echo(), 0, false, other_cert().ctx());
mc::TlsOptions t;
t.verify = false;
auto r = fetch(https_url(srv.port()), t);
ASSERT_TRUE(r.resp) << r.err;
EXPECT_EQ(r.resp->status, 200);
}

TEST(TlsTest, PlainServerNeverAnswersTheHandshake) {
FakeServer srv(echo());  // 明文服务器：把 ClientHello 当成一个残缺的 HTTP 请求，一直等
const auto t0 = Clock::now();
auto r = fetch(https_url(srv.port()), trust(good_cert()), /*timeout_sec=*/1);
const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();

EXPECT_FALSE(r.resp);
EXPECT_NE(r.err.find("timeout"), std::string::npos) << r.err;
EXPECT_NE(r.err.find("handshake"), std::string::npos) << r.err;
EXPECT_GE(ms, 900);
}

TEST(TlsTest, ManyConcurrentHandshakesOnOneThread) {
FakeServer srv(echo(), /*delay_ms=*/50, false, good_cert().ctx());
mc::EventLoop loop;
mc::AsyncHttpClient client(loop, 8, trust(good_cert()));

const int N = 30;
int ok = 0, finished = 0;
std::string first_err;
for (int i = 0; i < N; ++i) {
client.get(https_url(srv.port(), "/" + std::to_string(i)),
[&](std::optional<mc::HttpResponse> resp, const std::string& err) {
++finished;
if (resp && resp->status == 200) ++ok;
else if (first_err.empty()) first_err = err;
});
}
ASSERT_TRUE(run_until(loop, client, [&] { return finished == N; }, 20000));
EXPECT_EQ(ok, N) << first_err;
EXPECT_GE(srv.max_active(), 10);
}

TEST(TlsTest, HttpsDisabledFailsAsynchronously) {
mc::EventLoop loop;
mc::TlsOptions t;
t.enabled = false;
mc::AsyncHttpClient client(loop, 3, t);
Result r;
client.get(https_url(443), [&](std::optional<mc::HttpResponse> resp, const std::string& err) {
r.done = true;
r.resp = std::move(resp);
r.err = err;
});
EXPECT_FALSE(r.done);  // 即使是立刻失败，也要等 tick() 才回调
ASSERT_TRUE(run_until(loop, client, [&] { return r.done; }));
EXPECT_FALSE(r.resp);
EXPECT_NE(r.err.find("https is disabled"), std::string::npos) << r.err;
}

TEST(TlsTest, HostHeaderUsesTheSchemeDefaultPort) {
auto req = [](const char* scheme, int port) {
    mc::Url u;
    u.scheme = scheme;
    u.host = "example.com";
    u.port = port;
    u.path = "/";
    return mc::build_http_get_request(u);
};
EXPECT_NE(req("https", 443).find("Host: example.com\r\n"), std::string::npos);
EXPECT_NE(req("https", 8443).find("Host: example.com:8443\r\n"), std::string::npos);
EXPECT_NE(req("http", 80).find("Host: example.com\r\n"), std::string::npos);
EXPECT_NE(req("http", 443).find("Host: example.com:443\r\n"), std::string::npos);
}

// ---------- 与爬虫集成 ----------

namespace {

    struct CollectSink : mc::PageSink {
        std::vector<mc::PageRecord> saved;
        bool save(const mc::PageRecord& p, std::string*) override {
            saved.push_back(p);
            return true;
        }
    };

// "/" 链接到 /p/1../p/n
    FakeServer::Handler flat_site(int n) {
        return [n](const std::string& path, std::string* body) {
            if (path == "/") {
                *body = "<html><body>";
                for (int i = 1; i <= n; ++i) *body += "<a href=\"/p/" + std::to_string(i) + "\">x</a>";
                *body += "</body></html>";
                return true;
            }
            if (path.rfind("/p/", 0) == 0) {
                *body = "<html>page " + path.substr(3) + "</html>";
                return true;
            }
            return false;
        };
    }

    mc::CrawlOptions opts() {
        mc::CrawlOptions o;
        o.delay_ms = 0;
        o.concurrency = 8;
        o.max_per_host = 8;
        o.max_depth = 2;
        o.max_pages = 1000;
        o.timeout_sec = 5;
        o.obey_robots = false;
        o.max_retries = 0;
        return o;
    }

    mc::Url seed(const char* scheme, int port) {
        return *mc::parse_url(std::string(scheme) + "://127.0.0.1:" + std::to_string(port) + "/");
    }

}  // namespace

TEST(TlsCrawlerTest, CrawlsAWholeHttpsSite) {
FakeServer srv(flat_site(10), 20, false, good_cert().ctx());
CollectSink sink;
auto opt = opts();
opt.tls_ca_file = good_cert().cert_path();
mc::AsyncCrawler crawler(opt, nullptr, &sink);
auto stats = crawler.run(seed("https", srv.port()));

EXPECT_EQ(stats.fetched, 11u);
EXPECT_EQ(stats.failed, 0u);
ASSERT_EQ(sink.saved.size(), 11u);
for (const auto& p : sink.saved) EXPECT_EQ(p.url.rfind("https://", 0), 0u) << p.url;
EXPECT_EQ(srv.hits("/p/5"), 1);
}

TEST(TlsCrawlerTest, RobotsTxtIsFetchedOverHttpsToo) {
FakeServer srv(
        [](const std::string& p, std::string* b) {
            if (p == "/robots.txt") {
                *b = "User-agent: *\nDisallow: /p/3\n";
                return true;
            }
            return flat_site(5)(p, b);
        },
        0, false, good_cert().ctx());
auto opt = opts();
opt.obey_robots = true;
opt.tls_ca_file = good_cert().cert_path();
mc::AsyncCrawler crawler(opt);
auto stats = crawler.run(seed("https", srv.port()));

EXPECT_EQ(stats.robots_fetched, 1u);
EXPECT_EQ(srv.hits("/robots.txt"), 1);
EXPECT_EQ(stats.skipped_robots, 1u);
EXPECT_EQ(srv.hits("/p/3"), 0);
EXPECT_EQ(stats.fetched, 5u);  // "/" + 5 个页面 - 被禁止的 1 个
}

TEST(TlsCrawlerTest, CertificateErrorsAreNotRetried) {
FakeServer srv(flat_site(3), 0, false, good_cert().ctx());
auto opt = opts();
opt.max_retries = 3;
opt.retry_base_ms = 10;
opt.tls_ca_file = other_cert().cert_path();  // 不信任服务器的证书
mc::AsyncCrawler crawler(opt);
auto stats = crawler.run(seed("https", srv.port()));

EXPECT_EQ(stats.failed, 1u);
EXPECT_EQ(stats.retried, 0u);  // 重试一百次证书也不会变对
EXPECT_EQ(srv.total(), 0);
}

TEST(TlsCrawlerTest, HttpRedirectToHttpsIsFollowed) {
FakeServer tls_srv(
        [](const std::string& p, std::string* b) {
            if (p == "/landing") {
                *b = "<html>landed</html>";
                return true;
            }
            return false;
        },
        0, false, good_cert().ctx());
const std::string target = "https://127.0.0.1:" + std::to_string(tls_srv.port()) + "/landing";
FakeServer plain_srv([&](const std::string&, std::string* b) {
    *b = "@redirect:" + target;
    return true;
});

auto opt = opts();
opt.tls_ca_file = good_cert().cert_path();
mc::AsyncCrawler crawler(opt);
auto stats = crawler.run(seed("http", plain_srv.port()));

EXPECT_EQ(tls_srv.hits("/landing"), 1);
EXPECT_EQ(stats.fetched, 2u);  // 301 本身 + 落地页
EXPECT_EQ(stats.failed, 0u);
}

TEST(TlsCrawlerTest, NoHttpsSkipsHttpsLinks) {
FakeServer srv([](const std::string& p, std::string* b) {
    if (p == "/") {
        *b = R"(<a href="https://127.0.0.1:1/x">s</a><a href="/b">b</a>)";
        return true;
    }
    if (p == "/b") {
        *b = "";
        return true;
    }
    return false;
});
auto opt = opts();
opt.allow_https = false;
mc::AsyncCrawler crawler(opt);
auto stats = crawler.run(seed("http", srv.port()));

EXPECT_EQ(stats.skipped_unsupported, 1u);
EXPECT_EQ(stats.fetched, 2u);
EXPECT_EQ(stats.failed, 0u);
}
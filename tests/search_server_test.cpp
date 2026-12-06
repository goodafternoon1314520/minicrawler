#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "json_check.h"
#include "search/index.h"
#include "search/text_source.h"
#include "server/search_server.h"
#include "search/index_dir.h"
#include "temp_dir.h"

using namespace std::chrono_literals;

namespace {

    constexpr auto npos = std::string::npos;

// ---------- 一个最小的阻塞式 HTTP 客户端 ----------

    struct Reply {
        bool connected = false;
        std::string raw, head, body;
        int status = 0;

        std::string header(const std::string& name) const {
            auto lower = [](std::string s) {
                std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                return s;
            };
            const std::string want = lower(name) + ":";
            size_t pos = head.find("\r\n");
            while (pos != npos) {
                const size_t start = pos + 2;
                const size_t end = head.find("\r\n", start);
                const std::string line = head.substr(start, end == npos ? npos : end - start);
                if (lower(line).rfind(want, 0) == 0) {
                    const size_t b = line.find_first_not_of(' ', want.size());
                    return b == npos ? "" : line.substr(b);
                }
                pos = end;
            }
            return "";
        }
    };

    int connect_to(int port, int timeout_ms) {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return -1;
        timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(static_cast<uint16_t>(port));
        ::inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
            ::close(fd);
            return -1;
        }
        return fd;
    }

// 发送 request，一直读到对方关闭连接
    Reply talk(int port, const std::string& request, int timeout_ms = 5000, bool half_close = false,
               int byte_delay_us = 0) {
        Reply r;
        const int fd = connect_to(port, timeout_ms);
        if (fd < 0) return r;
        r.connected = true;
        size_t off = 0;
        while (off < request.size()) {
            const size_t n = byte_delay_us > 0 ? 1 : request.size() - off;
            const ssize_t w = ::send(fd, request.data() + off, n, MSG_NOSIGNAL);
            if (w <= 0) break;  // 服务器可能已经回复并关闭了（比如 431）：先去读它的回复
            off += static_cast<size_t>(w);
            if (byte_delay_us > 0) std::this_thread::sleep_for(std::chrono::microseconds(byte_delay_us));
        }
        if (half_close) ::shutdown(fd, SHUT_WR);
        char buf[4096];
        while (true) {
            const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
            if (n <= 0) break;
            r.raw.append(buf, static_cast<size_t>(n));
        }
        ::close(fd);

        if (r.raw.size() >= 12 && r.raw.rfind("HTTP/1.1 ", 0) == 0) r.status = std::atoi(r.raw.c_str() + 9);
        const size_t p = r.raw.find("\r\n\r\n");
        if (p != npos) {
            r.head = r.raw.substr(0, p);
            r.body = r.raw.substr(p + 4);
        }
        return r;
    }

    Reply get(int port, const std::string& target) {
        return talk(port, "GET " + target + " HTTP/1.1\r\nHost: t\r\n\r\n");
    }

    long total_of(const std::string& body) {
        const size_t p = body.find("\"total\":");
        return p == npos ? -1 : std::atol(body.c_str() + p + 8);
    }

    template <typename F>
    bool wait_until(F cond, int limit_ms = 3000) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(limit_ms);
        while (!cond()) {
            if (std::chrono::steady_clock::now() > end) return false;
            std::this_thread::sleep_for(10ms);
        }
        return true;
    }

// ---------- 测试用的索引、正文来源、服务器 ----------

    std::shared_ptr<const mc::Index> make_index() {
        auto idx = std::make_shared<mc::Index>();
        idx->add("http://a.com/1", "Hello world", "hello world this is the first document about search engines");
        idx->add("http://a.com/2", "<script>alert(1)</script>", "hello again with a <b>tag</b> inside");
        idx->add("http://a.com/3", "中文文档", "这是一篇关于搜索引擎的文章");
        return idx;
    }

    std::shared_ptr<const mc::Index> single(const std::string& url, const std::string& title, const std::string& text) {
        auto idx = std::make_shared<mc::Index>();
        idx->add(url, title, text);
        return idx;
    }

    mc::SearchServer::TextSourceFactory map_texts() {
        return []() -> std::unique_ptr<mc::TextSource> {
            auto s = std::make_unique<mc::MapTextSource>();
            s->add("http://a.com/1", "hello world this is the first document about search engines");
            s->add("http://a.com/2", "hello again with a <b>tag</b> inside");
            s->add("http://a.com/3", "这是一篇关于搜索引擎的文章");
            return s;
        };
    }

    class SlowSource : public mc::TextSource {
    public:
        explicit SlowSource(int ms) : ms_(ms) {}
        bool get(const std::string&, std::string* text) override {
            std::this_thread::sleep_for(std::chrono::milliseconds(ms_));
            *text = "hello world oldterm here";
            return true;
        }

    private:
        int ms_;
    };

    mc::SearchServer::TextSourceFactory slow_texts(int ms) {
        return [ms]() -> std::unique_ptr<mc::TextSource> { return std::make_unique<SlowSource>(ms); };
    }

    mc::ServerOptions opts() {
        mc::ServerOptions o;
        o.port = 0;  // 让内核挑一个空闲端口
        o.workers = 2;
        o.header_timeout_ms = 500;
        o.work_timeout_ms = 5000;
        o.write_timeout_ms = 3000;
        o.linger_ms = 500;
        o.grace_ms = 3000;
        return o;
    }

    class Running {
    public:
        explicit Running(mc::ServerOptions opt, std::shared_ptr<const mc::Searchable> idx = make_index(),
                         mc::SearchServer::IndexLoader loader = nullptr,
                         mc::SearchServer::TextSourceFactory texts = map_texts())
                : server(std::move(opt), std::move(idx), std::move(loader), std::move(texts)) {
            std::string err;
            ok = server.start(&err);
            EXPECT_TRUE(ok) << err;
            if (ok) thread = std::thread([this] { server.run(); });
        }
        ~Running() { shutdown(); }
        void shutdown() {
            if (thread.joinable()) {
                server.stop();
                thread.join();
            }
        }
        int port() const { return server.port(); }

        mc::SearchServer server;
        std::thread thread;
        bool ok = false;
    };

}  // namespace

// ---------- 基本功能 ----------

TEST(SearchServerTest, HealthAndStandardHeaders) {
    Running s(opts());
    ASSERT_TRUE(s.ok);
    const Reply r = get(s.port(), "/health");
    EXPECT_EQ(r.status, 200);
    EXPECT_EQ(r.body, "ok\n");
    EXPECT_EQ(r.header("Content-Length"), "3");
    EXPECT_EQ(r.header("Connection"), "close");
    EXPECT_EQ(r.header("X-Content-Type-Options"), "nosniff");
}

TEST(SearchServerTest, SearchReturnsValidJsonWithSnippets) {
    Running s(opts());
    ASSERT_TRUE(s.ok);
    const Reply r = get(s.port(), "/search?q=hello");
    ASSERT_EQ(r.status, 200) << r.raw;
    EXPECT_EQ(r.header("Content-Type"), "application/json; charset=utf-8");
    EXPECT_TRUE(jsoncheck::is_valid_json(r.body)) << r.body;
    EXPECT_EQ(total_of(r.body), 2);
    EXPECT_NE(r.body.find("http://a.com/1"), npos);
    EXPECT_NE(r.body.find("[\"hello\",1]"), npos);  // 命中的词是单独一个被标记的片段
    EXPECT_EQ(r.body.find("<script>"), npos);        // 来自别人网页的内容必须被转义
    EXPECT_EQ(r.body.find("<b>"), npos);
    EXPECT_NE(r.body.find("\\u003cscript\\u003e"), npos);
}

TEST(SearchServerTest, PercentEncodedChineseQuery) {
    Running s(opts());
    ASSERT_TRUE(s.ok);
    const Reply r = get(s.port(), "/search?q=%E6%90%9C%E7%B4%A2");  // 搜索
    ASSERT_EQ(r.status, 200) << r.raw;
    EXPECT_TRUE(jsoncheck::is_valid_json(r.body)) << r.body;
    EXPECT_EQ(total_of(r.body), 1);
    EXPECT_NE(r.body.find("中文文档"), npos);
    EXPECT_NE(r.body.find("[\"搜索\",1]"), npos);
}

TEST(SearchServerTest, OrModeAndKLimit) {
    Running s(opts());
    ASSERT_TRUE(s.ok);
    Reply r = get(s.port(), "/search?q=hello+%E6%90%9C%E7%B4%A2&mode=or&k=1");
    ASSERT_EQ(r.status, 200);
    EXPECT_EQ(total_of(r.body), 3);
    EXPECT_NE(r.body.find("\"rank\":1"), npos);
    EXPECT_EQ(r.body.find("\"rank\":2"), npos);
    r = get(s.port(), "/search?q=hello+%E6%90%9C%E7%B4%A2");  // 默认 AND：没有同时含两者的文档
    EXPECT_EQ(total_of(r.body), 0);
}

TEST(SearchServerTest, BadParametersAre400WithoutEchoingInput) {
    Running s(opts());
    ASSERT_TRUE(s.ok);
    for (const char* t : {"/search", "/search?q=", "/search?q=x&k=0", "/search?q=x&k=999", "/search?q=x&k=abc",
                          "/search?q=x&mode=%3Cscript%3E", "/search?q=x&snippets=2", "/search?q=%zz"}) {
        const Reply r = get(s.port(), t);
        EXPECT_EQ(r.status, 400) << t;
        EXPECT_TRUE(jsoncheck::is_valid_json(r.body)) << r.body;
        EXPECT_EQ(r.body.find("script"), npos) << r.body;
    }
}

TEST(SearchServerTest, RoutingAndMethods) {
    Running s(opts());
    ASSERT_TRUE(s.ok);
    EXPECT_EQ(get(s.port(), "/nope").status, 404);

    const Reply post = talk(s.port(), "POST /search HTTP/1.1\r\nHost: t\r\n\r\n");
    EXPECT_EQ(post.status, 405);
    EXPECT_EQ(post.header("Allow"), "GET, HEAD");

    const Reply head = talk(s.port(), "HEAD /health HTTP/1.1\r\nHost: t\r\n\r\n");
    EXPECT_EQ(head.status, 200);
    EXPECT_EQ(head.header("Content-Length"), "3");
    EXPECT_TRUE(head.body.empty());

    const Reply hs = talk(s.port(), "HEAD /search?q=hello HTTP/1.1\r\nHost: t\r\n\r\n");
    EXPECT_EQ(hs.status, 200);
    EXPECT_GT(std::atoi(hs.header("Content-Length").c_str()), 0);
    EXPECT_TRUE(hs.body.empty());
}

TEST(SearchServerTest, StatsEndpoint) {
    Running s(opts());
    ASSERT_TRUE(s.ok);
    get(s.port(), "/search?q=hello");
    const Reply r = get(s.port(), "/stats");
    ASSERT_EQ(r.status, 200);
    EXPECT_TRUE(jsoncheck::is_valid_json(r.body)) << r.body;
    EXPECT_NE(r.body.find("\"docs\":3"), npos);
    EXPECT_NE(r.body.find("\"requests\":"), npos);
    EXPECT_NE(r.body.find("\"queue\":"), npos);
}

TEST(SearchServerTest, DemoPageIsSafeByConstruction) {
    Running s(opts());
    ASSERT_TRUE(s.ok);
    const Reply r = get(s.port(), "/");
    ASSERT_EQ(r.status, 200);
    EXPECT_EQ(r.header("Content-Type").rfind("text/html", 0), 0u);
    EXPECT_NE(r.header("Content-Security-Policy").find("default-src 'none'"), npos);
    EXPECT_NE(r.body.find("textContent"), npos);  // 渲染结果用 textContent
    EXPECT_EQ(r.body.find("innerHTML"), npos);    // 绝不用 innerHTML
    EXPECT_EQ(r.body.find("document.write"), npos);
    EXPECT_EQ(r.body.find("eval("), npos);
}

// ---------- 畸形输入和资源限制 ----------

TEST(SearchServerTest, MalformedRequestsGetErrorsNotCrashes) {
    Running s(opts());
    ASSERT_TRUE(s.ok);
    struct Case {
        std::string raw;
        int status;
    };
    const Case cases[] = {
            {"garbage\r\n\r\n", 400},
            {"GET / HTTP/1.1\nHost: x\r\n\r\n", 400},
            {"GET / HTTP/2.0\r\n\r\n", 505},
            {"GET /health HTTP/1.1\r\nContent-Length: 5\r\n\r\nhello", 400},
            {"GET /" + std::string(5000, 'a') + " HTTP/1.1\r\n\r\n", 414},
            {"GET / HTTP/1.1\r\nX: " + std::string(9000, 'a') + "\r\n\r\n", 431},
    };
    for (const Case& c : cases) {
        const Reply r = talk(s.port(), c.raw);
        EXPECT_EQ(r.status, c.status) << c.raw.substr(0, 40);
        EXPECT_TRUE(jsoncheck::is_valid_json(r.body)) << r.body;
    }
    EXPECT_EQ(get(s.port(), "/health").status, 200);  // 之后服务器照常工作
}

TEST(SearchServerTest, SlowRequestGets408AndIdleConnectionsAreDropped) {
    auto o = opts();
    o.header_timeout_ms = 400;
    Running s(o);
    ASSERT_TRUE(s.ok);

    auto t0 = std::chrono::steady_clock::now();
    const Reply slow = talk(s.port(), "GET /health HT");  // 只发了半个请求，然后什么都不发
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    EXPECT_EQ(slow.status, 408);
    EXPECT_GE(ms, 300);
    EXPECT_LT(ms, 3000);

    t0 = std::chrono::steady_clock::now();
    const Reply idle = talk(s.port(), "");  // 一个字节都不发的连接：静默关闭，没有回复
    ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    EXPECT_TRUE(idle.connected);
    EXPECT_TRUE(idle.raw.empty());
    EXPECT_GE(ms, 300);
    EXPECT_LT(ms, 3000);
}

TEST(SearchServerTest, RequestsArrivingInPiecesOrHalfClosedStillWork) {
    Running s(opts());
    ASSERT_TRUE(s.ok);
    const std::string req = "GET /health HTTP/1.1\r\nHost: t\r\n\r\n";
    EXPECT_EQ(talk(s.port(), req, 5000, false, /*byte_delay_us=*/500).status, 200);  // 一次一个字节
    EXPECT_EQ(talk(s.port(), req, 5000, /*half_close=*/true).status, 200);           // 发完请求就关写方向
}

TEST(SearchServerTest, ClientsThatLeaveEarlyDoNotHurt) {
    Running s(opts());
    ASSERT_TRUE(s.ok);
    for (int i = 0; i < 30; ++i) {
        const int fd = connect_to(s.port(), 2000);
        ASSERT_GE(fd, 0);
        const std::string req = "GET /search?q=hello HTTP/1.1\r\nHost: t\r\n\r\n";
        ::send(fd, req.data(), req.size(), MSG_NOSIGNAL);
        if (i % 2) {  // 一半用 RST 关闭（SO_LINGER 0），一半正常关闭
            linger l{1, 0};
            ::setsockopt(fd, SOL_SOCKET, SO_LINGER, &l, sizeof l);
        }
        ::close(fd);
    }
    EXPECT_TRUE(wait_until([&] { return get(s.port(), "/health").status == 200; }));
}

TEST(SearchServerTest, ConnectionLimitIsEnforced) {
    auto o = opts();
    o.max_connections = 3;
    o.header_timeout_ms = 5000;
    Running s(o);
    ASSERT_TRUE(s.ok);

    std::vector<int> holders;
    for (int i = 0; i < 3; ++i) {
        const int fd = connect_to(s.port(), 2000);
        ASSERT_GE(fd, 0);
        holders.push_back(fd);
    }
    ASSERT_TRUE(wait_until([&] { return s.server.stats().accepted.load() >= 3; }));

    const Reply r = talk(s.port(), "");  // 第 4 个：服务器立刻回 503 然后关闭
    EXPECT_EQ(r.status, 503);
    EXPECT_EQ(r.header("Retry-After"), "1");
    EXPECT_GE(s.server.stats().rejected_conn_limit.load(), 1u);

    for (int fd : holders) ::close(fd);
    EXPECT_TRUE(wait_until([&] { return get(s.port(), "/health").status == 200; }));  // 腾出位置之后恢复
}

TEST(SearchServerTest, ManyConcurrentClients) {
    auto o = opts();
    o.workers = 4;
    Running s(o);
    ASSERT_TRUE(s.ok);
    constexpr int kThreads = 8, kEach = 25;
    std::atomic<int> ok{0}, bad{0};
    std::vector<std::thread> ts;
    for (int t = 0; t < kThreads; ++t)
        ts.emplace_back([&] {
            for (int i = 0; i < kEach; ++i) {
                const Reply r = get(s.port(), "/search?q=hello");
                if (r.status == 200 && total_of(r.body) == 2 && jsoncheck::is_valid_json(r.body)) ++ok;
                else ++bad;
            }
        });
    for (auto& t : ts) t.join();
    EXPECT_EQ(ok.load(), kThreads * kEach);
    EXPECT_EQ(bad.load(), 0);
    EXPECT_GE(s.server.stats().searches.load(), static_cast<uint64_t>(kThreads * kEach));
}

// ---------- 背压、超时 ----------

TEST(SearchServerTest, FullQueueIsAnsweredWith503) {
    auto o = opts();
    o.workers = 1;
    o.max_queue = 2;
    Running s(o, make_index(), nullptr, slow_texts(200));  // 每次搜索要 200ms
    ASSERT_TRUE(s.ok);

    constexpr int kClients = 10;
    std::atomic<bool> go{false};
    std::mutex mu;
    std::vector<Reply> replies;
    std::vector<std::thread> ts;
    for (int i = 0; i < kClients; ++i)
        ts.emplace_back([&] {
            while (!go) std::this_thread::yield();  // 让十个客户端尽量同时发出请求
            Reply r = get(s.port(), "/search?q=world");
            std::lock_guard<std::mutex> lk(mu);
            replies.push_back(std::move(r));
        });
    go = true;
    for (auto& t : ts) t.join();

    int ok = 0, busy = 0;
    for (const Reply& r : replies) {
        if (r.status == 200) {
            ++ok;
        } else if (r.status == 503) {
            ++busy;
            EXPECT_EQ(r.header("Retry-After"), "1");
            EXPECT_TRUE(jsoncheck::is_valid_json(r.body)) << r.body;
        } else {
            ADD_FAILURE() << "unexpected status " << r.status;
        }
    }
    EXPECT_EQ(ok + busy, kClients);
    EXPECT_GE(busy, 1);  // 一个工作线程加两个队列位置，装不下十个
    EXPECT_GE(ok, 1);
    EXPECT_EQ(s.server.stats().rejected_busy.load(), static_cast<uint64_t>(busy));
}

TEST(SearchServerTest, WorkTimeoutGives504AndTheLateResultIsDropped) {
    auto o = opts();
    o.work_timeout_ms = 100;
    Running s(o, make_index(), nullptr, slow_texts(400));
    ASSERT_TRUE(s.ok);

    const Reply r = get(s.port(), "/search?q=world");
    EXPECT_EQ(r.status, 504);
    EXPECT_EQ(s.server.stats().timeouts.load(), 1u);

    std::this_thread::sleep_for(700ms);  // 等工作线程把迟到的结果交回来：它必须被安静地丢弃
    EXPECT_EQ(get(s.port(), "/health").status, 200);
    EXPECT_EQ(s.server.stats().by_class[5].load(), 1u);  // 只有那一个 504
}

// ---------- 热加载 ----------

TEST(SearchServerTest, HotReloadSwapsTheIndex) {
    const auto first = single("http://old/1", "old", "oldterm is here");
    const auto second = single("http://new/1", "new", "newterm is here");
    std::atomic<int> loads{0};
    auto loader = [second, &loads](std::shared_ptr<const mc::Searchable>* out, std::string*) {
        ++loads;
        *out = second;
        return true;
    };
    Running s(opts(), first, loader, nullptr);
    ASSERT_TRUE(s.ok);

    EXPECT_EQ(total_of(get(s.port(), "/search?q=oldterm").body), 1);
    EXPECT_EQ(total_of(get(s.port(), "/search?q=newterm").body), 0);

    s.server.request_reload();
    ASSERT_TRUE(wait_until([&] { return total_of(get(s.port(), "/search?q=newterm").body) == 1; }));
    EXPECT_EQ(total_of(get(s.port(), "/search?q=oldterm").body), 0);
    EXPECT_GE(loads.load(), 1);
    EXPECT_EQ(s.server.stats().reloads_ok.load(), 1u);
}

TEST(SearchServerTest, FailedReloadKeepsTheOldIndex) {
    auto loader = [](std::shared_ptr<const mc::Searchable>*, std::string* err) {
        *err = "boom";
        return false;
    };
    Running s(opts(), single("http://old/1", "old", "oldterm is here"), loader, nullptr);
    ASSERT_TRUE(s.ok);

    s.server.request_reload();
    ASSERT_TRUE(wait_until([&] { return s.server.stats().reloads_failed.load() >= 1; }));
    EXPECT_EQ(total_of(get(s.port(), "/search?q=oldterm").body), 1);  // 旧索引继续服务
    EXPECT_EQ(s.server.stats().reloads_ok.load(), 0u);
}

TEST(SearchServerTest, ThrowingLoaderDoesNotKillTheServer) {
    auto loader = [](std::shared_ptr<const mc::Searchable>*, std::string*) -> bool { throw std::runtime_error("bad file"); };
    Running s(opts(), single("http://old/1", "old", "oldterm is here"), loader, nullptr);
    ASSERT_TRUE(s.ok);

    s.server.request_reload();
    ASSERT_TRUE(wait_until([&] { return s.server.stats().reloads_failed.load() >= 1; }));
    EXPECT_EQ(total_of(get(s.port(), "/search?q=oldterm").body), 1);
}

TEST(SearchServerTest, InFlightRequestsKeepTheirSnapshotAcrossAReload) {
    const auto first = single("http://old/1", "old", "oldterm is here");
    const auto second = single("http://new/1", "new", "newterm is here");
    auto loader = [second](std::shared_ptr<const mc::Searchable>* out, std::string*) {
        *out = second;
        return true;
    };
    Running s(opts(), first, loader, slow_texts(300));  // 摘要要 300ms：请求在这段时间里一直在旧索引上
    ASSERT_TRUE(s.ok);

    Reply inflight;
    std::thread t([&] { inflight = get(s.port(), "/search?q=oldterm"); });
    std::this_thread::sleep_for(80ms);  // 工作线程已经拿到旧索引的快照，正在生成摘要
    s.server.request_reload();
    t.join();

    ASSERT_EQ(inflight.status, 200) << inflight.raw;
    EXPECT_EQ(total_of(inflight.body), 1);  // 旧请求看到的仍然是旧索引

    ASSERT_TRUE(wait_until([&] { return s.server.stats().reloads_ok.load() >= 1; }));
    EXPECT_EQ(total_of(get(s.port(), "/search?q=oldterm").body), 0);  // 新请求用的是新索引
}

// ---------- 优雅关闭 ----------

TEST(SearchServerTest, ShutdownLetsInFlightRequestsFinish) {
    Running s(opts(), make_index(), nullptr, slow_texts(300));
    ASSERT_TRUE(s.ok);

    Reply r;
    std::thread t([&] { r = get(s.port(), "/search?q=world"); });
    std::this_thread::sleep_for(80ms);  // 请求已经交给了工作线程
    s.server.stop();
    t.join();
    EXPECT_EQ(r.status, 200);  // 在途的请求做完了

    s.shutdown();  // run() 已经返回
    EXPECT_LT(connect_to(s.port(), 1000), 0);  // 监听 socket 已关闭：新连接被拒绝
}

TEST(SearchServerTest, PhraseQueriesOverHttp) {
    Running s(opts());
    ASSERT_TRUE(s.ok);
    Reply r = get(s.port(), "/search?q=%22search+engines%22");  // 引号要百分号编码成 %22
    ASSERT_EQ(r.status, 200) << r.raw;
    EXPECT_TRUE(jsoncheck::is_valid_json(r.body)) << r.body;
    EXPECT_EQ(total_of(r.body), 1);
    EXPECT_EQ(total_of(get(s.port(), "/search?q=%22engines+search%22").body), 0);  // 顺序反了
    EXPECT_EQ(total_of(get(s.port(), "/search?q=engines+search").body), 1);        // 不加引号：两个词都在就行

    EXPECT_EQ(get(s.port(), "/search?q=hello&prox=0").status, 200);
    EXPECT_EQ(get(s.port(), "/search?q=hello&prox=2").status, 400);

    const Reply st = get(s.port(), "/stats");
    EXPECT_NE(st.body.find("\"positions\":true"), npos);
}

TEST(SearchServerTest, HotReloadFromASegmentDirectoryReusesUnchangedSegments) {
    TempDir td;
    std::unique_ptr<mc::IndexWriter> w;
    std::string err;
    ASSERT_TRUE(mc::IndexWriter::open(td.path, mc::WriterOptions(), &w, &err)) << err;
    w->add("http://d/1", "one", "oldterm alpha");
    ASSERT_TRUE(w->commit(&err)) << err;

    auto last = std::make_shared<std::shared_ptr<const mc::IndexSnapshot>>();
    auto reused = std::make_shared<std::atomic<size_t>>(0);
    auto loaded = std::make_shared<std::atomic<size_t>>(0);
    auto loader = [dir = td.path, last, reused, loaded](std::shared_ptr<const mc::Searchable>* out, std::string* e) {
        std::shared_ptr<const mc::IndexSnapshot> snap;
        mc::ReloadReport rep;
        if (!mc::read_index_dir(dir, *last, &snap, e, &rep)) return false;
        *last = snap;
        *out = snap;
        *reused += rep.reused;
        *loaded += rep.loaded;
        return true;
    };
    std::shared_ptr<const mc::Searchable> first;
    ASSERT_TRUE(loader(&first, &err)) << err;  // 首次加载：读入 1 个段

    Running s(opts(), first, loader, nullptr);
    ASSERT_TRUE(s.ok);
    EXPECT_EQ(total_of(get(s.port(), "/search?q=oldterm").body), 1);
    EXPECT_NE(get(s.port(), "/stats").body.find("\"segments\":1"), npos);

    w->add("http://d/2", "two", "newterm beta");
    ASSERT_TRUE(w->commit(&err)) << err;  // 多了一个新段，第 1 个段原封不动
    s.server.request_reload();
    ASSERT_TRUE(wait_until([&] { return total_of(get(s.port(), "/search?q=newterm").body) == 1; }));

    EXPECT_EQ(total_of(get(s.port(), "/search?q=oldterm").body), 1);  // 旧文档仍然能搜到
    EXPECT_EQ(reused->load(), 1u);                                      // 第 1 个段直接复用，没有再读文件
    EXPECT_EQ(loaded->load(), 2u);                                      // 首次加载 1 个 + 这次新增的 1 个
    EXPECT_NE(get(s.port(), "/stats").body.find("\"segments\":2"), npos);
}
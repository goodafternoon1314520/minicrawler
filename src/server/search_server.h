// 服务器

#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "net/event_loop.h"
#include "net/fd.h"
#include "search/searchable.h"
#include "search/text_source.h"
#include "server/http_parser.h"
#include "server/http_reply.h"
#include "server/search_api.h"

namespace mc {

    struct ServerOptions {
        std::string bind_addr = "127.0.0.1";  // 只支持 IPv4。没有认证也没有 TLS：不要直接暴露到公网
        int port = 8080;                      // 0：让内核挑一个空闲端口（测试用），之后用 port() 读取
        int workers = 4;
        size_t max_connections = 1024;
        size_t max_queue = 256;               // 等待执行的搜索请求上限，超过就回 503
        int header_timeout_ms = 10000;        // 从连接建立到收完请求头的总时限（防 slowloris）
        int work_timeout_ms = 30000;          // 请求交给工作线程之后，最多等多久（超时回 504）
        int write_timeout_ms = 10000;
        int linger_ms = 1000;                 // 响应发完之后，等对方关闭连接的最长时间
        int grace_ms = 5000;                  // 优雅关闭：停止接受新连接后，最多等多久让在途请求做完
        ParseLimits parse_limits;
        ApiLimits api;
    };

// 全是原子量：任何线程都可以读
    struct ServerStats {
        std::atomic<uint64_t> accepted{0};
        std::atomic<uint64_t> rejected_conn_limit{0};
        std::atomic<uint64_t> requests{0};
        std::atomic<uint64_t> by_class[6]{};  // 下标 = 状态码 / 100
        std::atomic<uint64_t> rejected_busy{0};
        std::atomic<uint64_t> timeouts{0};
        std::atomic<uint64_t> searches{0};
        std::atomic<uint64_t> search_us{0};
        std::atomic<uint64_t> reloads_ok{0};
        std::atomic<uint64_t> reloads_failed{0};
    };

// 线程模型：run() 所在的线程是事件循环线程，独占所有连接；搜索在工作线程里执行；索引加载在另一个临时线程里执行。
// stop() 和 request_reload() 可以从任何线程调用（必须在 start() 成功之后）。
    class SearchServer {
    public:
        using IndexLoader = std::function<bool(std::shared_ptr<const Searchable>* out, std::string* err)>;
        // 每个工作线程各调用一次，所以必须线程安全；返回的对象只被那一个线程使用
        using TextSourceFactory = std::function<std::unique_ptr<TextSource>()>;

        SearchServer(ServerOptions opt, std::shared_ptr<const Searchable> index, IndexLoader loader = nullptr,
                     TextSourceFactory texts = nullptr);
        ~SearchServer();  // 调用时 run() 必须已经返回
        SearchServer(const SearchServer&) = delete;
        SearchServer& operator=(const SearchServer&) = delete;

        bool start(std::string* err);  // 监听并启动工作线程
        void run();                    // 事件循环；stop() 之后等连接清空（或宽限期到）才返回
        void stop();
        void request_reload();         // 调用 loader 加载新索引并原子替换；多次请求会合并
        int port() const { return port_; }
        const ServerStats& stats() const { return stats_; }

    private:
        using Clock = std::chrono::steady_clock;
        enum class State { kReading, kWorking, kWriting, kLingering };

        struct Conn {
            uint64_t id = 0;
            Fd fd;
            State state = State::kReading;
            std::string in, out;
            size_t out_off = 0;
            size_t linger_bytes = 0;
            Clock::time_point deadline{};
        };
        struct Job {
            uint64_t conn = 0;
            SearchParams params;
            bool head = false;
        };
        struct Done {
            uint64_t conn = 0;
            std::string bytes;  // 已经序列化好的完整响应
            int status = 0;
        };

        // ---- 只在事件循环线程里调用 ----
        void on_listen();
        void on_wake();
        void on_conn(uint64_t id, uint32_t events);
        void read_request(uint64_t id);
        void dispatch(uint64_t id, HttpRequest req);
        void submit(uint64_t id, SearchParams sp, bool head);
        void reply(uint64_t id, const ServerResponse& r, bool head);
        void begin_write(uint64_t id, std::string bytes);
        void try_write(uint64_t id);
        void linger_read(uint64_t id);
        void close_conn(uint64_t id);
        void tick();
        void begin_drain();
        void start_reload_if_requested();
        ServerResponse stats_response();
        void count_status(int status);

        // ---- 其他线程 ----
        void worker_main();
        void reload_main();
        void wake();
        std::shared_ptr<const Searchable> current_index() const;
        void stop_workers();

        ServerOptions opt_;
        TextSourceFactory texts_factory_;
        IndexLoader loader_;

        mutable std::mutex index_mu_;
        std::shared_ptr<const Searchable> index_;

        EventLoop loop_;
        Fd listen_fd_, wake_, spare_;
        int port_ = 0;
        bool started_ = false;
        Clock::time_point start_time_{};

        std::unordered_map<uint64_t, std::unique_ptr<Conn>> conns_;
        uint64_t next_id_ = 1;
        bool draining_ = false;
        Clock::time_point grace_deadline_{};

        std::atomic<bool> stop_requested_{false};
        std::atomic<bool> reload_requested_{false};
        std::atomic<bool> reload_running_{false};
        std::thread reload_thread_;

        std::mutex jobs_mu_;
        std::condition_variable jobs_cv_;
        std::deque<Job> jobs_;
        bool workers_stop_ = false;
        std::vector<std::thread> workers_;

        std::mutex done_mu_;
        std::deque<Done> done_;

        ServerStats stats_;
    };

}  // namespace mc
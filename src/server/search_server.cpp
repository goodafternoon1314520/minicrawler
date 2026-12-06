#include "server/search_server.h"

#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <iostream>

namespace mc {
    namespace {

        using std::chrono::milliseconds;

// 连接数超限时，来不及走完整流程，直接发这个
        const char kCanned503[] =
                "HTTP/1.1 503 Service Unavailable\r\nRetry-After: 1\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";

// 内置的演示页面。结果一律用 textContent / createElement 渲染，绝不用 innerHTML：
// 标题、摘要、URL 都来自别人的网页，可以含任何内容。
        const char kPage[] = R"HTML(<!doctype html>
<html lang="zh"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>minicrawler search</title>
<style>
body{font:16px/1.5 system-ui,sans-serif;max-width:760px;margin:2rem auto;padding:0 1rem}
input[type=text]{width:60%;padding:.4rem}button{padding:.4rem .9rem}
.r{margin:1.2rem 0}.t{font-size:1.1rem}.u{color:#555;font-size:.85rem;word-break:break-all}
mark{background:#ffe58a}.m{color:#666;font-size:.85rem;margin-top:.8rem}
</style></head><body>
<h1>minicrawler search</h1>
<form id="f"><input type="text" id="q" autofocus placeholder="keywords">
<button>Search</button> <label><input type="checkbox" id="or"> OR</label></form>
<div id="m" class="m"></div><div id="o"></div>
<script>
"use strict";
const $=id=>document.getElementById(id);
function el(tag,cls,text){const e=document.createElement(tag);if(cls)e.className=cls;if(text!==undefined)e.textContent=text;return e;}
async function run(){
  const q=$("q").value.trim();if(!q)return;
  const mode=$("or").checked?"or":"and";
  history.replaceState(null,"","/?q="+encodeURIComponent(q)+"&mode="+mode);
  $("m").textContent="...";$("o").textContent="";
  let d;
  try{
    const r=await fetch("/search?k=10&mode="+mode+"&q="+encodeURIComponent(q));
    d=await r.json();
    if(!r.ok)throw new Error(d.error||("HTTP "+r.status));
  }catch(e){$("m").textContent="error: "+e.message;return;}
  $("m").textContent=d.total+" results in "+(d.took_us/1000).toFixed(2)+" ms";
  for(const h of d.results){
    const box=el("div","r"),t=el("div","t");
    const title=h.title||"(no title)";
    if(/^https?:\/\//.test(h.url)){const a=el("a",null,title);a.href=h.url;a.rel="noopener noreferrer";t.appendChild(a);}
    else t.textContent=title;
    box.appendChild(t);
    box.appendChild(el("div","u",h.url));
    if(h.snippet){const p=el("div");for(const part of h.snippet){p.appendChild(el(part[1]?"mark":"span",null,part[0]));}box.appendChild(p);}
    $("o").appendChild(box);
  }
}
$("f").addEventListener("submit",e=>{e.preventDefault();run();});
const sp=new URLSearchParams(location.search);
if(sp.get("q")){$("q").value=sp.get("q");$("or").checked=sp.get("mode")==="or";run();}
</script></body></html>
)HTML";

        std::string num(uint64_t v) { return std::to_string(v); }

    }  // namespace

    SearchServer::SearchServer(ServerOptions opt, std::shared_ptr<const Searchable> index, IndexLoader loader,
                               TextSourceFactory texts)
            : opt_(std::move(opt)),
              texts_factory_(std::move(texts)),
              loader_(std::move(loader)),
              index_(std::move(index)) {}

    SearchServer::~SearchServer() {
        stop_requested_ = true;
        stop_workers();
        if (reload_thread_.joinable()) reload_thread_.join();
    }

// ---------- 启动与停止 ----------

    bool SearchServer::start(std::string* err) {
        auto fail = [&](const std::string& what) {
            if (err) *err = what + ": " + std::strerror(errno);
            return false;
        };
        if (!loop_.valid()) return fail("epoll_create1");
        wake_.reset(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));
        if (!wake_) return fail("eventfd");
        spare_.reset(::open("/dev/null", O_RDONLY | O_CLOEXEC));  // 预留一个 fd，fd 用完时救急（见 on_listen）

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<uint16_t>(opt_.port));
        if (::inet_pton(AF_INET, opt_.bind_addr.c_str(), &addr.sin_addr) != 1) {
            if (err) *err = "bad bind address (IPv4 only): " + opt_.bind_addr;
            return false;
        }
        listen_fd_.reset(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
        if (!listen_fd_) return fail("socket");
        int one = 1;
        ::setsockopt(listen_fd_.get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (::bind(listen_fd_.get(), reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) return fail("bind");
        if (::listen(listen_fd_.get(), 512) != 0) return fail("listen");
        socklen_t len = sizeof addr;
        ::getsockname(listen_fd_.get(), reinterpret_cast<sockaddr*>(&addr), &len);
        port_ = ntohs(addr.sin_port);

        if (!loop_.add(listen_fd_.get(), EPOLLIN, [this](uint32_t) { on_listen(); })) return fail("epoll_ctl(listen)");
        if (!loop_.add(wake_.get(), EPOLLIN, [this](uint32_t) { on_wake(); })) return fail("epoll_ctl(eventfd)");

        start_time_ = Clock::now();
        const int n = std::max(1, opt_.workers);
        for (int i = 0; i < n; ++i) workers_.emplace_back([this] { worker_main(); });
        started_ = true;
        return true;
    }

    void SearchServer::stop() {
        stop_requested_ = true;
        if (wake_) wake();
    }

    void SearchServer::request_reload() {
        reload_requested_ = true;
        if (wake_) wake();
    }

    void SearchServer::wake() {
        const uint64_t one = 1;
        const ssize_t r = ::write(wake_.get(), &one, sizeof one);  // 让事件循环里的 epoll_wait 立刻返回
        (void)r;
    }

    void SearchServer::stop_workers() {
        {
            std::lock_guard<std::mutex> lk(jobs_mu_);
            workers_stop_ = true;
            jobs_.clear();  // 没来得及执行的请求直接丢弃：对应的连接马上也会被关掉
        }
        jobs_cv_.notify_all();
        for (std::thread& t : workers_)
            if (t.joinable()) t.join();
        workers_.clear();
    }

// ---------- 事件循环 ----------

    void SearchServer::run() {
        while (true) {
            if (stop_requested_.load() && !draining_) begin_drain();
            tick();
            if (draining_ && (conns_.empty() || Clock::now() >= grace_deadline_)) break;
            loop_.poll(50);
        }
        for (auto& [id, c] : conns_) loop_.del(c->fd.get());  // 宽限期到了还没做完的，直接关掉
        conns_.clear();
        stop_workers();
        if (reload_thread_.joinable()) reload_thread_.join();
    }

    void SearchServer::begin_drain() {
        draining_ = true;
        grace_deadline_ = Clock::now() + milliseconds(opt_.grace_ms);
        if (listen_fd_) {  // 不再接受新连接
            loop_.del(listen_fd_.get());
            listen_fd_.reset();
        }
        std::vector<uint64_t> idle;  // 还没发来任何字节的连接，没有什么要等的
        for (auto& [id, c] : conns_)
            if (c->state == State::kReading && c->in.empty()) idle.push_back(id);
        for (uint64_t id : idle) close_conn(id);
    }

    void SearchServer::on_listen() {
        for (int i = 0; i < 64; ++i) {  // 一次事件最多接受 64 个，别饿死其他连接
            const int fd = ::accept4(listen_fd_.get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (fd < 0) {
                if (errno == EINTR || errno == ECONNABORTED || errno == EPROTO) continue;
                if (errno == EMFILE || errno == ENFILE) {
                    // 进程的 fd 用完了。监听 socket 会一直"可读"，不处理的话事件循环会空转到 100% CPU。
                    // 办法：把预留的 fd 还回去，借它接受这个连接再立刻关掉，然后把预留的 fd 要回来。
                    spare_.reset();
                    const int victim = ::accept4(listen_fd_.get(), nullptr, nullptr, SOCK_CLOEXEC);
                    if (victim >= 0) ::close(victim);
                    spare_.reset(::open("/dev/null", O_RDONLY | O_CLOEXEC));
                    stats_.rejected_conn_limit++;
                    continue;
                }
                return;  // EAGAIN：接受完了
            }
            Fd cfd(fd);
            if (conns_.size() >= opt_.max_connections) {
                stats_.rejected_conn_limit++;
                const ssize_t r = ::send(cfd.get(), kCanned503, sizeof kCanned503 - 1, MSG_NOSIGNAL | MSG_DONTWAIT);
                (void)r;
                continue;  // cfd 析构时关闭
            }
            int one = 1;
            ::setsockopt(cfd.get(), IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);

            auto c = std::make_unique<Conn>();
            c->id = next_id_++;
            c->deadline = Clock::now() + milliseconds(opt_.header_timeout_ms);
            const uint64_t id = c->id;
            if (!loop_.add(cfd.get(), EPOLLIN, [this, id](uint32_t ev) { on_conn(id, ev); })) continue;
            c->fd = std::move(cfd);
            conns_[id] = std::move(c);
            stats_.accepted++;
        }
    }

    void SearchServer::on_conn(uint64_t id, uint32_t ev) {
        auto it = conns_.find(id);
        if (it == conns_.end()) return;  // 同一批事件里，前面的回调已经把它关掉了
        Conn& c = *it->second;

        // 对方已经彻底断开（或出错）：没必要再回复了。kLingering 状态下，这也是"对方也关闭了"的信号。
        if (ev & (EPOLLERR | EPOLLHUP)) {
            close_conn(id);
            return;
        }
        switch (c.state) {
            case State::kReading:
                if (ev & EPOLLIN) read_request(id);
                break;
            case State::kWriting:
                if (ev & EPOLLOUT) try_write(id);
                break;
            case State::kLingering:
                if (ev & EPOLLIN) linger_read(id);
                break;
            case State::kWorking:
                break;  // 不关心任何事件
        }
    }

    void SearchServer::read_request(uint64_t id) {
        auto it = conns_.find(id);
        if (it == conns_.end()) return;
        Conn& c = *it->second;

        char buf[4096];
        const ssize_t n = ::recv(c.fd.get(), buf, sizeof buf, 0);  // 每次事件只读一次，水平触发会再通知
        if (n == 0) {                                              // 对方在发完请求之前就关闭了
            close_conn(id);
            return;
        }
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return;
            close_conn(id);
            return;
        }
        c.in.append(buf, static_cast<size_t>(n));

        ParseResult pr = parse_http_request(c.in, opt_.parse_limits);
        switch (pr.status) {
            case ParseStatus::kNeedMore:
                return;
            case ParseStatus::kError:
                reply(id, error_response(pr.error_status, pr.error), false);
                return;
            case ParseStatus::kOk:
                dispatch(id, std::move(pr.request));
                return;
        }
    }

    void SearchServer::dispatch(uint64_t id, HttpRequest req) {
        stats_.requests++;
        const bool head = req.method == "HEAD";
        if (req.method != "GET" && !head) {
            ServerResponse r = error_response(405, "method not allowed");
            r.headers.emplace_back("Allow", "GET, HEAD");
            reply(id, r, false);
            return;
        }
        if (req.path == "/health") {
            ServerResponse r;
            r.content_type = "text/plain; charset=utf-8";
            r.body = "ok\n";
            reply(id, r, head);
        } else if (req.path == "/") {
            ServerResponse r;
            r.content_type = "text/html; charset=utf-8";
            r.body = kPage;
            r.headers.emplace_back("Content-Security-Policy",
                                   "default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; "
                                   "connect-src 'self'; base-uri 'none'; form-action 'none'; frame-ancestors 'none'");
            reply(id, r, head);
        } else if (req.path == "/stats") {
            reply(id, stats_response(), head);
        } else if (req.path == "/search") {
            SearchParams sp;
            std::string err;
            if (!parse_search_params(req, opt_.api, &sp, &err)) {
                reply(id, error_response(400, err), head);
                return;
            }
            submit(id, std::move(sp), head);
        } else {
            reply(id, error_response(404, "not found"), head);
        }
    }

    void SearchServer::submit(uint64_t id, SearchParams sp, bool head) {
        bool full = false;
        {
            std::lock_guard<std::mutex> lk(jobs_mu_);
            if (jobs_.size() >= opt_.max_queue) full = true;
            else jobs_.push_back(Job{id, std::move(sp), head});
        }
        if (full) {  // 背压：宁可明确地拒绝，也不让队列无限增长、让所有人的延迟一起变大
            stats_.rejected_busy++;
            ServerResponse r = error_response(503, "server is busy, retry shortly");
            r.headers.emplace_back("Retry-After", "1");
            reply(id, r, head);
            return;
        }
        jobs_cv_.notify_one();

        Conn& c = *conns_.at(id);
        c.state = State::kWorking;
        c.deadline = Clock::now() + milliseconds(opt_.work_timeout_ms);
        loop_.mod(c.fd.get(), 0);  // 处理期间不监听读写（出错和挂断仍然会通知）
    }

    void SearchServer::reply(uint64_t id, const ServerResponse& r, bool head) {
        if (conns_.find(id) == conns_.end()) return;
        count_status(r.status);
        begin_write(id, serialize_response(r, head));
    }

    void SearchServer::begin_write(uint64_t id, std::string bytes) {
        auto it = conns_.find(id);
        if (it == conns_.end()) return;
        Conn& c = *it->second;
        c.out = std::move(bytes);
        c.out_off = 0;
        c.state = State::kWriting;
        c.deadline = Clock::now() + milliseconds(opt_.write_timeout_ms);
        loop_.mod(c.fd.get(), EPOLLOUT);
        try_write(id);
    }

    void SearchServer::try_write(uint64_t id) {
        auto it = conns_.find(id);
        if (it == conns_.end()) return;
        Conn& c = *it->second;

        while (c.out_off < c.out.size()) {
            const ssize_t n = ::send(c.fd.get(), c.out.data() + c.out_off, c.out.size() - c.out_off, MSG_NOSIGNAL);
            if (n > 0) {
                c.out_off += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;  // 发送缓冲区满，等 EPOLLOUT
            close_conn(id);                                                  // EPIPE / ECONNRESET：对方已经走了
            return;
        }

        // 发完了。不能直接 close()：如果内核里还躺着对方发来的、我们没读的数据，close 会发 RST，
        // 对方可能连我们的响应都读不到。所以先关写方向（发 FIN），再把对方多发的读掉，等它自己关闭。
        c.out.clear();
        ::shutdown(c.fd.get(), SHUT_WR);
        c.state = State::kLingering;
        c.linger_bytes = 0;
        c.deadline = Clock::now() + milliseconds(opt_.linger_ms);
        loop_.mod(c.fd.get(), EPOLLIN);
    }

    void SearchServer::linger_read(uint64_t id) {
        auto it = conns_.find(id);
        if (it == conns_.end()) return;
        Conn& c = *it->second;
        char buf[4096];
        const ssize_t n = ::recv(c.fd.get(), buf, sizeof buf, 0);
        if (n > 0) {
            c.linger_bytes += static_cast<size_t>(n);
            if (c.linger_bytes > (64u << 10)) close_conn(id);  // 对方还在不停地发：不陪它耗了
            return;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
        close_conn(id);  // EOF 或出错
    }

    void SearchServer::close_conn(uint64_t id) {
        auto it = conns_.find(id);
        if (it == conns_.end()) return;
        loop_.del(it->second->fd.get());  // 先从 epoll 注销，再关闭 fd
        conns_.erase(it);
    }

    void SearchServer::tick() {
        const auto now = Clock::now();
        std::vector<uint64_t> expired;  // O(连接数) 的线性扫描：连接数有上限，够用。上万个连接就该换时间轮
        for (auto& [id, c] : conns_)
            if (now >= c->deadline) expired.push_back(id);

        for (uint64_t id : expired) {
            auto it = conns_.find(id);
            if (it == conns_.end()) continue;
            switch (it->second->state) {
                case State::kReading:
                    stats_.timeouts++;
                    if (it->second->in.empty()) close_conn(id);  // 一个字节都没发的空闲连接：静默关闭
                    else reply(id, error_response(408, "request timeout"), false);
                    break;
                case State::kWorking:
                    stats_.timeouts++;
                    reply(id, error_response(504, "timed out waiting for the search worker"), false);
                    break;  // 之后工作线程交回的结果会因为状态不是 kWorking 而被丢弃
                case State::kWriting:
                case State::kLingering:
                    close_conn(id);
                    break;
            }
        }
    }

    void SearchServer::on_wake() {
        uint64_t v;
        const ssize_t r = ::read(wake_.get(), &v, sizeof v);  // 读出计数，把 eventfd 清零
        (void)r;

        std::deque<Done> done;
        {
            std::lock_guard<std::mutex> lk(done_mu_);
            done.swap(done_);
        }
        for (Done& d : done) {
            // 用连接 id 而不是 fd 来找：处理期间连接可能已经超时关闭，fd 号也可能已经被别的连接复用
            auto it = conns_.find(d.conn);
            if (it == conns_.end() || it->second->state != State::kWorking) continue;
            count_status(d.status);
            begin_write(d.conn, std::move(d.bytes));
        }
        start_reload_if_requested();
    }

    void SearchServer::count_status(int status) {
        stats_.by_class[std::clamp(status / 100, 0, 5)]++;
    }

    ServerResponse SearchServer::stats_response() {
        const std::shared_ptr<const Searchable> idx = current_index();
        size_t pending;
        {
            std::lock_guard<std::mutex> lk(jobs_mu_);
            pending = jobs_.size();
        }
        const uint64_t searches = stats_.searches.load();
        const uint64_t secs = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - start_time_).count());

        std::string b = "{\"uptime_s\":" + num(secs);
        b += ",\"index\":{\"docs\":" + num(idx->num_docs()) + ",\"terms\":" + num(idx->num_terms()) +
             ",\"segments\":" + num(idx->num_segments()) + ",\"positions\":" + (idx->has_positions() ? "true" : "false") + "}";
        b += ",\"connections\":{\"open\":" + num(conns_.size()) + ",\"accepted\":" + num(stats_.accepted) +
             ",\"rejected\":" + num(stats_.rejected_conn_limit) + "}";
        b += ",\"requests\":{\"total\":" + num(stats_.requests) + ",\"2xx\":" + num(stats_.by_class[2]) +
             ",\"4xx\":" + num(stats_.by_class[4]) + ",\"5xx\":" + num(stats_.by_class[5]) +
             ",\"busy_503\":" + num(stats_.rejected_busy) + ",\"timeouts\":" + num(stats_.timeouts) + "}";
        b += ",\"search\":{\"count\":" + num(searches) + ",\"avg_us\":" + num(searches ? stats_.search_us / searches : 0) + "}";
        b += ",\"queue\":{\"pending\":" + num(pending) + ",\"max\":" + num(opt_.max_queue) + "}";
        b += ",\"reload\":{\"ok\":" + num(stats_.reloads_ok) + ",\"failed\":" + num(stats_.reloads_failed) + "}}";

        ServerResponse r;
        r.body = std::move(b);
        return r;
    }

// ---------- 索引的加载与替换 ----------

    std::shared_ptr<const Searchable> SearchServer::current_index() const {
        std::lock_guard<std::mutex> lk(index_mu_);
        return index_;  // 拷贝一份 shared_ptr：调用者手里的这份索引在它用完之前不会被释放
    }

    void SearchServer::start_reload_if_requested() {
        if (!reload_requested_.load()) return;
        if (!loader_) {
            reload_requested_ = false;
            return;
        }
        if (reload_running_.load()) return;  // 正在加载：标志保留，加载线程结束后会叫醒我们再来一次（合并多次请求）
        reload_requested_ = false;
        if (reload_thread_.joinable()) reload_thread_.join();
        reload_running_ = true;
        reload_thread_ = std::thread([this] { reload_main(); });  // 大索引要读几秒，绝不能放在事件循环里做
    }

    void SearchServer::reload_main() {
        std::shared_ptr<const Searchable> fresh;
        std::string err;
        bool ok = false;
        try {
            ok = loader_(&fresh, &err) && fresh;
        } catch (const std::exception& e) {
            err = e.what();
        } catch (...) {
            err = "unknown exception";
        }
        if (ok) {
            {
                std::lock_guard<std::mutex> lk(index_mu_);
                index_ = std::move(fresh);  // 原子替换。旧索引在最后一个持有者放手时才被释放
            }
            stats_.reloads_ok++;
            std::cerr << "[server] index reloaded\n";
        } else {
            stats_.reloads_failed++;
            std::cerr << "[server] reload failed, keeping the old index: " << err << "\n";  // 加载失败：旧索引继续服务
        }
        reload_running_ = false;
        wake();
    }

// ---------- 工作线程 ----------

    void SearchServer::worker_main() {
        std::unique_ptr<TextSource> texts;
        if (texts_factory_) {
            try {
                texts = texts_factory_();
            } catch (...) {
            }
        }
        while (true) {
            Job job;
            {
                std::unique_lock<std::mutex> lk(jobs_mu_);
                jobs_cv_.wait(lk, [this] { return workers_stop_ || !jobs_.empty(); });
                if (workers_stop_) return;
                job = std::move(jobs_.front());
                jobs_.pop_front();
            }

            ServerResponse resp;
            try {
                const std::shared_ptr<const Searchable> idx = current_index();  // 整个请求用同一份快照
                uint64_t took = 0;
                resp.body = render_search_json(*idx, texts.get(), job.params, opt_.api, &took);
                stats_.searches++;
                stats_.search_us += took;
            } catch (...) {
                resp = error_response(500, "internal error");  // 线程里抛出的异常没人接，会让整个进程终止
            }
            Done d{job.conn, serialize_response(resp, job.head), resp.status};
            {
                std::lock_guard<std::mutex> lk(done_mu_);
                done_.push_back(std::move(d));
            }
            wake();
        }
    }

}  // namespace mc
#include "net/async_http.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <openssl/err.h>
#include <openssl/x509v3.h>
#include <sys/epoll.h>

#include <cerrno>
#include <csignal>
#include <cstring>

#include "net/http_request.h"

namespace mc {
    namespace {

        constexpr size_t kMaxResponse = 10 * 1024 * 1024;

        bool is_ip_literal(const std::string& host) {
            in_addr a4;
            in6_addr a6;
            return ::inet_pton(AF_INET, host.c_str(), &a4) == 1 || ::inet_pton(AF_INET6, host.c_str(), &a6) == 1;
        }

// 取出 OpenSSL 错误队列里最早的一条原因，并把队列清空
        std::string openssl_error_text() {
            std::string first;
            while (unsigned long e = ERR_get_error()) {
                if (!first.empty()) continue;
                const char* r = ERR_reason_error_string(e);
                first = r ? r : "unknown openssl error";
            }
            return first;
        }

    }  // namespace

    AsyncHttpClient::AsyncHttpClient(EventLoop& loop, int timeout_sec, TlsOptions tls)
            : loop_(loop), timeout_sec_(timeout_sec), tls_(std::move(tls)) {
        // OpenSSL 用 write() 而不是 send(MSG_NOSIGNAL) 往 socket 里写。对端已经断开时，
        // 内核会给进程发 SIGPIPE，默认动作是让整个进程直接退出。
        std::signal(SIGPIPE, SIG_IGN);
    }

// ---------- 域名解析 ----------

    bool AsyncHttpClient::resolve(const Url& url, Resolved* out, std::string* err) {
        auto it = dns_cache_.find(url.host);
        if (it == dns_cache_.end()) {
            addrinfo hints{};
            hints.ai_family = AF_UNSPEC;
            hints.ai_socktype = SOCK_STREAM;
            // 真实网站大多同时有 A 和 AAAA 记录。机器没有可用的 IPv6 时，不要把 IPv6 地址排在前面。
            if (!is_ip_literal(url.host)) hints.ai_flags = AI_ADDRCONFIG;
            addrinfo* res = nullptr;
            // 注意：getaddrinfo 是阻塞的！这里靠缓存缓解（同一站点只解析一次）。
            int rc = ::getaddrinfo(url.host.c_str(), nullptr, &hints, &res);
            if (rc != 0) {
                *err = std::string("getaddrinfo: ") + ::gai_strerror(rc);
                return false;
            }
            std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> guard(res, ::freeaddrinfo);
            Resolved r;
            r.family = res->ai_family;
            r.len = res->ai_addrlen;
            std::memcpy(&r.ss, res->ai_addr, res->ai_addrlen);
            it = dns_cache_.emplace(url.host, r).first;
        }
        *out = it->second;
        if (out->family == AF_INET)
            reinterpret_cast<sockaddr_in*>(&out->ss)->sin_port = htons(static_cast<uint16_t>(url.port));
        else if (out->family == AF_INET6)
            reinterpret_cast<sockaddr_in6*>(&out->ss)->sin6_port = htons(static_cast<uint16_t>(url.port));
        return true;
    }

// ---------- TLS 准备 ----------

    bool AsyncHttpClient::ensure_ctx(std::string* err) {
        if (ctx_) return true;
        if (!tls_.enabled) {
            *err = "tls: https is disabled";
            return false;
        }
        if (ctx_failed_) {
            *err = ctx_error_;
            return false;
        }
        auto fail = [&](const std::string& what) {
            ctx_failed_ = true;
            ctx_error_ = "tls: cannot " + what;
            *err = ctx_error_;
            return false;
        };

        ERR_clear_error();
        std::unique_ptr<SSL_CTX, CtxDeleter> ctx(SSL_CTX_new(TLS_client_method()));
        if (!ctx) return fail("create TLS context");

        SSL_CTX_set_min_proto_version(ctx.get(), TLS1_2_VERSION);
#ifdef SSL_OP_IGNORE_UNEXPECTED_EOF
        // 服务器不发 close_notify 就关连接时，当作正常结束。响应是否完整由 HTTP 层判断（Content-Length / chunked）。
        SSL_CTX_set_options(ctx.get(), SSL_OP_IGNORE_UNEXPECTED_EOF);
#endif
        // 部分写入也算成功；同一份数据的缓冲区地址变了也接受（我们的 request 字符串不会变，保险起见）
        SSL_CTX_set_mode(ctx.get(), SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);

        if (tls_.verify) {
            const bool loaded = tls_.ca_file.empty()
                                ? SSL_CTX_set_default_verify_paths(ctx.get()) == 1
                                : SSL_CTX_load_verify_locations(ctx.get(), tls_.ca_file.c_str(), nullptr) == 1;
            if (!loaded) return fail("load CA certificates" + (tls_.ca_file.empty() ? std::string() : " from " + tls_.ca_file));
            SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_PEER, nullptr);
        } else {
            SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_NONE, nullptr);
        }
        ctx_ = std::move(ctx);
        return true;
    }

    AsyncHttpClient::SslPtr AsyncHttpClient::make_ssl(const std::string& host, std::string* err) {
        if (!ensure_ctx(err)) return nullptr;
        ERR_clear_error();
        SslPtr ssl(SSL_new(ctx_.get()));
        if (!ssl) {
            *err = "tls: cannot create SSL object";
            return nullptr;
        }
        SSL_set_connect_state(ssl.get());

        if (is_ip_literal(host)) {
            // IP 地址：不发 SNI；校验时要求证书的 subjectAltName 里有这个 IP
            if (tls_.verify && X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl.get()), host.c_str()) != 1) {
                *err = "tls: cannot set expected IP address";
                return nullptr;
            }
        } else {
            // SNI：告诉服务器我们要访问的域名，同一个 IP 上有多个站点时服务器靠它选证书
            SSL_set_tlsext_host_name(ssl.get(), host.c_str());
            // 证书链被信任还不够，还要确认这张证书确实是签给这个域名的
            if (tls_.verify && SSL_set1_host(ssl.get(), host.c_str()) != 1) {
                *err = "tls: cannot set expected host name";
                return nullptr;
            }
        }
        return ssl;
    }

// ---------- 发起请求 ----------

    void AsyncHttpClient::get(const Url& url, Callback cb) {
        auto fail = [&](const std::string& msg) { deferred_.emplace_back(std::move(cb), msg); };

        const bool https = url.scheme == "https";
        if (!https && url.scheme != "http") return fail("unsupported scheme: " + url.scheme);

        Resolved addr;
        std::string err;
        if (!resolve(url, &addr, &err)) return fail(err);

        Fd fd(::socket(addr.family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
        if (!fd) return fail(std::string("socket: ") + std::strerror(errno));

        SslPtr ssl;  // 声明在 fd 之后：提前返回时先释放 SSL 再关 fd
        if (https) {
            ssl = make_ssl(url.host, &err);
            if (!ssl) return fail(err);
            if (SSL_set_fd(ssl.get(), fd.get()) != 1) return fail("tls: SSL_set_fd failed");
        }

        // 非阻塞 connect：几乎总是返回 -1 且 errno == EINPROGRESS，表示"正在连"
        if (::connect(fd.get(), reinterpret_cast<sockaddr*>(&addr.ss), addr.len) != 0 && errno != EINPROGRESS)
            return fail(std::string("connect: ") + std::strerror(errno));

        auto c = std::make_unique<Conn>();
        c->state = State::kConnecting;
        c->request = build_http_get_request(url);
        c->deadline = Clock::now() + std::chrono::seconds(timeout_sec_);  // 总超时：连接 + 握手 + 收发

        const int fdnum = fd.get();
        if (!loop_.add(fdnum, EPOLLOUT, [this, fdnum](uint32_t ev) { on_event(fdnum, ev); }))
            return fail(std::string("epoll_ctl: ") + std::strerror(errno));

        c->fd = std::move(fd);
        c->ssl = std::move(ssl);
        c->cb = std::move(cb);
        conns_[fdnum] = std::move(c);
    }

// ---------- 状态机 ----------

    void AsyncHttpClient::on_event(int fd, uint32_t ev) {
        auto it = conns_.find(fd);
        if (it == conns_.end()) return;
        Conn& c = *it->second;

        if (c.state == State::kConnecting) {
            // 可写不等于连接成功：必须用 SO_ERROR 取出 connect 的真实结果
            int soerr = 0;
            socklen_t len = sizeof soerr;
            ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &len);
            if (soerr != 0) return finish(fd, std::nullopt, std::string("connect: ") + std::strerror(soerr));
            if (!(ev & EPOLLOUT)) return finish(fd, std::nullopt, "connect: connection closed");
            c.state = c.ssl ? State::kHandshaking : State::kSending;
        }
        if (c.state == State::kHandshaking && !handshake(fd, c)) return;
        if (c.state == State::kSending && !send_pending(fd, c)) return;
        // 不再按事件类型过滤：TLS 下读可能因为"需要先写"而被 EPOLLOUT 唤醒；明文下多读一次只会得到 EAGAIN
        if (c.state == State::kReceiving) recv_some(fd, c);
    }

    bool AsyncHttpClient::handshake(int fd, Conn& c) {
        ERR_clear_error();  // 错误队列是线程局部的，同一线程里别的连接留下的错误会干扰 SSL_get_error
        const int rc = SSL_do_handshake(c.ssl.get());
        if (rc == 1) {
            c.state = State::kSending;
            return true;
        }
        const int e = SSL_get_error(c.ssl.get(), rc);
        if (e == SSL_ERROR_WANT_READ) {
            loop_.mod(fd, EPOLLIN | EPOLLRDHUP);
            return true;
        }
        if (e == SSL_ERROR_WANT_WRITE) {
            loop_.mod(fd, EPOLLOUT);
            return true;
        }
        finish(fd, std::nullopt, tls_failure(c, e, "handshake"));
        return false;
    }

    bool AsyncHttpClient::send_pending(int fd, Conn& c) {
        while (c.sent < c.request.size()) {
            const size_t left = c.request.size() - c.sent;
            if (c.ssl) {
                ERR_clear_error();
                const int w = SSL_write(c.ssl.get(), c.request.data() + c.sent, static_cast<int>(left));
                if (w > 0) {
                    c.sent += static_cast<size_t>(w);
                    continue;
                }
                const int e = SSL_get_error(c.ssl.get(), w);
                if (e == SSL_ERROR_WANT_WRITE) {
                    loop_.mod(fd, EPOLLOUT);
                    return true;
                }
                if (e == SSL_ERROR_WANT_READ) {
                    loop_.mod(fd, EPOLLIN | EPOLLRDHUP);
                    return true;
                }
                finish(fd, std::nullopt, tls_failure(c, e, "write"));
                return false;
            }
            const ssize_t n = ::send(fd, c.request.data() + c.sent, left, MSG_NOSIGNAL);
            if (n > 0) {
                c.sent += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return true;  // 发送缓冲区满，等下次可写
            finish(fd, std::nullopt, std::string("send: ") + std::strerror(errno));
            return false;
        }
        // 请求发完，改为只关注"可读"，否则 EPOLLOUT 会一直触发空转
        c.state = State::kReceiving;
        loop_.mod(fd, EPOLLIN | EPOLLRDHUP);
        return true;
    }

    bool AsyncHttpClient::recv_some(int fd, Conn& c) {
        char buf[16384];

        if (c.ssl) {
            do {
                ERR_clear_error();
                const int n = SSL_read(c.ssl.get(), buf, sizeof buf);
                if (n > 0) {
                    c.raw.append(buf, static_cast<size_t>(n));
                    if (c.raw.size() > kMaxResponse) {
                        finish(fd, std::nullopt, "response too large");
                        return false;
                    }
                    continue;  // 跳到循环条件：OpenSSL 内部可能还留着已解密的数据
                }
                const int e = SSL_get_error(c.ssl.get(), n);
                if (e == SSL_ERROR_WANT_READ) {
                    loop_.mod(fd, EPOLLIN | EPOLLRDHUP);
                    return true;
                }
                if (e == SSL_ERROR_WANT_WRITE) {
                    loop_.mod(fd, EPOLLOUT);
                    return true;
                }
                // 对端发了 close_notify（ZERO_RETURN），或者直接断开了连接（旧版 OpenSSL 表现为 SYSCALL 且返回 0）：
                // 都当作"响应结束"，完整性交给 HTTP 层检查
                if (e == SSL_ERROR_ZERO_RETURN || (e == SSL_ERROR_SYSCALL && n == 0)) return finish_response(fd, c);
                finish(fd, std::nullopt, tls_failure(c, e, "read"));
                return false;
                // 为什么要看 SSL_pending：一条 TLS 记录最长 16KB，解密后的数据会留在 OpenSSL 内部缓冲区里。
                // socket 本身已经读空了，epoll 就不会再通知我们。只读一次的话，响应的尾巴会永远留在里面。
            } while (SSL_pending(c.ssl.get()) > 0);
            return true;
        }

        const ssize_t n = ::recv(fd, buf, sizeof buf, 0);  // 每次事件只读一次，水平触发会再通知
        if (n > 0) {
            c.raw.append(buf, static_cast<size_t>(n));
            if (c.raw.size() > kMaxResponse) {
                finish(fd, std::nullopt, "response too large");
                return false;
            }
            return true;
        }
        if (n == 0) return finish_response(fd, c);  // 对端关闭 = 响应结束（我们发了 Connection: close）
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return true;
        finish(fd, std::nullopt, std::string("recv: ") + std::strerror(errno));
        return false;
    }

    bool AsyncHttpClient::finish_response(int fd, Conn& c) {
        auto resp = parse_http_response(c.raw);
        if (resp) finish(fd, std::move(resp), "");
        else finish(fd, std::nullopt, "malformed http response");
        return false;
    }

    std::string AsyncHttpClient::tls_failure(Conn& c, int ssl_err, const char* what) {
        // 证书校验失败要单独报告：这是用户最需要看到、也最需要看懂的错误
        if (tls_.verify) {
            const long vr = SSL_get_verify_result(c.ssl.get());
            if (vr != X509_V_OK) {
                ERR_clear_error();
                return std::string("tls: certificate verify failed (") + X509_verify_cert_error_string(vr) + ")";
            }
        }
        const int saved_errno = errno;
        std::string detail = openssl_error_text();
        if (detail.empty()) {
            if (ssl_err == SSL_ERROR_SYSCALL) detail = saved_errno != 0 ? std::strerror(saved_errno) : "connection closed";
            else if (ssl_err == SSL_ERROR_ZERO_RETURN) detail = "connection closed";
            else detail = "error " + std::to_string(ssl_err);
        }
        return std::string("tls: ") + what + ": " + detail;
    }

    void AsyncHttpClient::finish(int fd, std::optional<HttpResponse> resp, const std::string& err) {
        auto it = conns_.find(fd);
        if (it == conns_.end()) return;
        Callback cb = std::move(it->second->cb);
        loop_.del(fd);     // 先从 epoll 注销
        conns_.erase(it);  // 再析构 Conn：先 SSL_free，后 close(fd)
        // 最后才调回调：回调里可能再次 get()，此时内部状态已经是一致的
        if (cb) cb(std::move(resp), err);
    }

    void AsyncHttpClient::tick() {
        auto pending = std::move(deferred_);
        deferred_.clear();
        for (auto& [cb, err] : pending)
            if (cb) cb(std::nullopt, err);

        // 超时扫描：O(连接数)。几百个连接完全够用，上万个时应换成按 deadline 排序的堆/时间轮
        const auto now = Clock::now();
        std::vector<std::pair<int, bool>> expired;  // (fd, 是否还卡在 TLS 握手)
        for (auto& [fd, c] : conns_)
            if (now >= c->deadline) expired.emplace_back(fd, c->state == State::kHandshaking);
        for (auto& [fd, in_handshake] : expired)
            finish(fd, std::nullopt, in_handshake ? "timeout (tls handshake)" : "timeout");
    }

}  // namespace mc
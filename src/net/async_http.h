#pragma once
#include <openssl/ssl.h>
#include <sys/socket.h>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "net/event_loop.h"
#include "net/fd.h"
#include "net/http_response.h"
#include "util/url.h"

namespace mc {

    struct TlsOptions {
        bool enabled = true;   // false：https:// 请求直接失败
        bool verify = true;    // 校验证书链和主机名。关掉就等于没有加密保护，只用于自己的测试服务器
        std::string ca_file;   // 非空：只信任这个 PEM 文件；空：使用系统 CA 库
    };

    class AsyncHttpClient {
    public:
        using Callback = std::function<void(std::optional<HttpResponse>, const std::string& error)>;

        explicit AsyncHttpClient(EventLoop& loop, int timeout_sec = 10, TlsOptions tls = {});

        // 发起请求，立即返回；回调一定会被调用恰好一次，且一定发生在 get() 返回之后
        void get(const Url& url, Callback cb);

        // 由主循环每轮调用：交付延迟的失败、处理超时
        void tick();

        bool has_deferred() const { return !deferred_.empty(); }
        size_t active() const { return conns_.size(); }

    private:
        using Clock = std::chrono::steady_clock;
        enum class State { kConnecting, kHandshaking, kSending, kReceiving };

        struct SslDeleter {
            void operator()(SSL* s) const { SSL_free(s); }
        };
        struct CtxDeleter {
            void operator()(SSL_CTX* c) const { SSL_CTX_free(c); }
        };
        using SslPtr = std::unique_ptr<SSL, SslDeleter>;

        struct Conn {
            Fd fd;
            SslPtr ssl;  // 必须声明在 fd 之后：成员按相反顺序析构，这样先 SSL_free 再 close(fd)
            State state = State::kConnecting;
            std::string request;
            size_t sent = 0;
            std::string raw;
            Clock::time_point deadline{};
            Callback cb;
        };
        struct Resolved {
            int family = 0;
            sockaddr_storage ss{};
            socklen_t len = 0;
        };

        bool resolve(const Url& url, Resolved* out, std::string* err);
        bool ensure_ctx(std::string* err);
        SslPtr make_ssl(const std::string& host, std::string* err);

        void on_event(int fd, uint32_t events);
        // 下面四个返回 false 表示连接已经结束并被销毁，调用方不能再碰 Conn
        bool handshake(int fd, Conn& c);
        bool send_pending(int fd, Conn& c);
        bool recv_some(int fd, Conn& c);
        bool finish_response(int fd, Conn& c);

        std::string tls_failure(Conn& c, int ssl_err, const char* what);
        void finish(int fd, std::optional<HttpResponse> resp, const std::string& err);

        EventLoop& loop_;
        int timeout_sec_;
        TlsOptions tls_;
        std::unique_ptr<SSL_CTX, CtxDeleter> ctx_;  // 第一次用到 https 时才创建；声明在 conns_ 之前
        bool ctx_failed_ = false;
        std::string ctx_error_;
        std::unordered_map<int, std::unique_ptr<Conn>> conns_;
        std::unordered_map<std::string, Resolved> dns_cache_;
        std::vector<std::pair<Callback, std::string>> deferred_;
    };

}  // namespace mc
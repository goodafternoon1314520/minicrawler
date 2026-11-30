#pragma once
#include <arpa/inet.h>
#include <netinet/in.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

// 一张内存里生成的自签名证书（EC P-256，有效期一天）。
//  san: subjectAltName 的内容，例如 "IP:127.0.0.1,DNS:localhost"
//  cert_path(): 同一张证书的 PEM 文件，可以作为客户端的 --ca-file（自签名证书自己就是信任锚）
//  ctx(): 装好这张证书和私钥的服务端 SSL_CTX
class TestCert {
public:
    explicit TestCert(const std::string& san) {
        EVP_PKEY* pkey = EVP_EC_gen("P-256");  // OpenSSL 3.0+
        X509* x = X509_new();
        if (!pkey || !x) throw std::runtime_error("TestCert: cannot allocate key/cert");

        X509_set_version(x, 2);  // v3
        ASN1_INTEGER_set(X509_get_serialNumber(x), 1);
        X509_gmtime_adj(X509_getm_notBefore(x), -60);
        X509_gmtime_adj(X509_getm_notAfter(x), 24 * 3600);
        X509_set_pubkey(x, pkey);
        X509_NAME* name = X509_get_subject_name(x);
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                   reinterpret_cast<const unsigned char*>("minicrawler-test"), -1, -1, 0);
        X509_set_issuer_name(x, name);  // 颁发者 = 自己

        X509V3_CTX v3{};
        X509V3_set_ctx(&v3, x, x, nullptr, nullptr, 0);
        X509_EXTENSION* ext = X509V3_EXT_conf_nid(nullptr, &v3, NID_subject_alt_name, san.c_str());
        if (!ext) throw std::runtime_error("TestCert: bad subjectAltName: " + san);
        X509_add_ext(x, ext, -1);
        X509_EXTENSION_free(ext);
        if (X509_sign(x, pkey, EVP_sha256()) <= 0) throw std::runtime_error("TestCert: sign failed");

        ctx_.reset(SSL_CTX_new(TLS_server_method()));
        if (!ctx_ || SSL_CTX_use_certificate(ctx_.get(), x) != 1 || SSL_CTX_use_PrivateKey(ctx_.get(), pkey) != 1)
            throw std::runtime_error("TestCert: cannot build server context");

        char path[] = "/tmp/mc_test_cert_XXXXXX";
        int fd = ::mkstemp(path);
        FILE* f = fd >= 0 ? ::fdopen(fd, "w") : nullptr;
        if (!f) throw std::runtime_error("TestCert: cannot create temp file");
        PEM_write_X509(f, x);
        std::fclose(f);
        path_ = path;

        X509_free(x);
        EVP_PKEY_free(pkey);
    }
    ~TestCert() {
        if (!path_.empty()) ::unlink(path_.c_str());
    }
    TestCert(const TestCert&) = delete;
    TestCert& operator=(const TestCert&) = delete;

    SSL_CTX* ctx() const { return ctx_.get(); }
    const std::string& cert_path() const { return path_; }

private:
    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> ctx_{nullptr, SSL_CTX_free};
    std::string path_;
};

// 测试用 HTTP(S) 服务器：每个连接一个线程。
//  delay_ms: 读到请求后先等多久再回复；hang: 读到请求后永不回复（测超时）
//  tls_ctx:  非空则在这个端口上说 TLS
class FakeServer {
public:
    // 返回 true -> 200 并填充 body；返回 false -> 404
    // body 以 "@redirect:<URL>" 开头 -> 301；以 "@status:<码>[:<Retry-After 秒>]" 开头 -> 该状态码
    using Handler = std::function<bool(const std::string& path, std::string* body)>;

    explicit FakeServer(Handler h, int delay_ms = 0, bool hang = false, SSL_CTX* tls_ctx = nullptr)
            : handler_(std::move(h)), delay_ms_(delay_ms), hang_(hang), tls_ctx_(tls_ctx) {
        std::signal(SIGPIPE, SIG_IGN);  // OpenSSL 用 write() 写 socket，对端先断开会收到 SIGPIPE
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        int one = 1;
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        ::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr);
        ::listen(listen_fd_, 512);
        socklen_t len = sizeof addr;
        ::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len);
        port_ = ntohs(addr.sin_port);
        acceptor_ = std::thread([this] { accept_loop(); });
    }

    ~FakeServer() {
        stop_ = true;
        acceptor_.join();
        for (auto& t : workers_) t.join();
        ::close(listen_fd_);
    }

    int port() const { return port_; }
    int max_active() const { return max_active_.load(); }  // 同时"处理中"的请求峰值
    int total() const { return total_.load(); }
    int hits(const std::string& path) {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = hits_.find(path);
        return it == hits_.end() ? 0 : it->second;
    }

private:
    void accept_loop() {
        while (!stop_) {
            pollfd p{listen_fd_, POLLIN, 0};
            if (::poll(&p, 1, 50) <= 0) continue;
            int c = ::accept(listen_fd_, nullptr, nullptr);
            if (c < 0) continue;
            workers_.emplace_back([this, c] { serve(c); });  // 只有 acceptor 线程碰 workers_
        }
    }

    void serve(int c) {
        SSL* ssl = nullptr;
        if (tls_ctx_) {
            ssl = SSL_new(tls_ctx_);
            SSL_set_fd(ssl, c);
            if (SSL_accept(ssl) <= 0) {  // 客户端不接受我们的证书时会在这里失败
                SSL_free(ssl);
                ::close(c);
                return;
            }
        }
        auto rd = [&](char* b, size_t n) -> ssize_t {
            return ssl ? SSL_read(ssl, b, static_cast<int>(n)) : ::recv(c, b, n, 0);
        };
        auto wr = [&](const char* b, size_t n) -> ssize_t {
            return ssl ? SSL_write(ssl, b, static_cast<int>(n)) : ::send(c, b, n, MSG_NOSIGNAL);
        };
        auto done = [&] {
            if (ssl) {
                SSL_shutdown(ssl);
                SSL_free(ssl);
            }
            ::close(c);
        };

        std::string req;
        char buf[4096];
        while (req.find("\r\n\r\n") == std::string::npos) {
            ssize_t n = rd(buf, sizeof buf);
            if (n <= 0) { done(); return; }
            req.append(buf, static_cast<size_t>(n));
        }
        std::string path = "/";
        size_t sp1 = req.find(' ');
        size_t sp2 = (sp1 == std::string::npos) ? sp1 : req.find(' ', sp1 + 1);
        if (sp2 != std::string::npos) path = req.substr(sp1 + 1, sp2 - sp1 - 1);

        int now = ++active_;
        int prev = max_active_.load();
        while (now > prev && !max_active_.compare_exchange_weak(prev, now)) {}
        {
            std::lock_guard<std::mutex> lk(mu_);
            ++hits_[path];
        }
        ++total_;

        for (int waited = 0; !stop_ && (hang_ || waited < delay_ms_); waited += 10)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));

        // 先减计数再发送：客户端收到响应时，这个请求在服务端一定已经"不活跃"
        --active_;
        if (hang_) { done(); return; }

        std::string body;
        bool ok = handler_(path, &body);
        std::string status_line = ok ? "HTTP/1.1 200 OK" : "HTTP/1.1 404 Not Found";
        std::string extra_headers;
        if (ok && body.rfind("@redirect:", 0) == 0) {
            status_line = "HTTP/1.1 301 Moved Permanently";
            extra_headers = "Location: " + body.substr(10) + "\r\n";
            body.clear();
        } else if (ok && body.rfind("@status:", 0) == 0) {
            status_line = "HTTP/1.1 " + std::to_string(std::atoi(body.c_str() + 8)) + " Error";
            if (size_t colon = body.find(':', 8); colon != std::string::npos)
                extra_headers += "Retry-After: " + body.substr(colon + 1) + "\r\n";
            body.clear();
        }
        std::string resp = status_line + "\r\nContent-Type: text/html\r\n" + extra_headers +
                           "Content-Length: " + std::to_string(body.size()) +
                           "\r\nConnection: close\r\n\r\n" + body;
        size_t off = 0;
        while (off < resp.size()) {
            ssize_t n = wr(resp.data() + off, resp.size() - off);
            if (n <= 0) break;
            off += static_cast<size_t>(n);
        }
        done();
    }

    Handler handler_;
    int delay_ms_;
    bool hang_;
    SSL_CTX* tls_ctx_;
    int listen_fd_ = -1;
    int port_ = 0;
    std::atomic<bool> stop_{false};
    std::atomic<int> active_{0}, max_active_{0}, total_{0};
    std::mutex mu_;
    std::map<std::string, int> hits_;
    std::vector<std::thread> workers_;
    std::thread acceptor_;
};
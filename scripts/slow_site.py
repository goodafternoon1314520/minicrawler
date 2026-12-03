#!/usr/bin/env python3
"""本地慢速站点: / 链接到 /p/1../p/N，每个响应延迟 DELAY 秒。
用法: slow_site.py [N=100] [DELAY=0.2] [PORT=8000]
环境变量:
  ROBOTS_FILE=路径    把这个文件作为 /robots.txt 提供（默认 404）
  ROBOTS_STATUS=500   /robots.txt 一律返回这个状态码（模拟服务器出错）
  FLAKY=N             每个 /p/ 页面的前 N 次请求返回 503，之后正常
  RETRY_AFTER=秒      503 时附带 Retry-After 头
  LOG=1               每个请求打印一行 "<到达时间> <路径>"
  LOG_STATUS=1        日志行末尾追加响应状态码
  TLS_CERT=证书.pem TLS_KEY=私钥.pem  用 HTTPS 提供服务（自签名证书见 README）"""
import os
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

N = int(sys.argv[1]) if len(sys.argv) > 1 else 100
DELAY = float(sys.argv[2]) if len(sys.argv) > 2 else 0.2
PORT = int(sys.argv[3]) if len(sys.argv) > 3 else 8000
ROBOTS = open(os.environ["ROBOTS_FILE"], "rb").read() if os.environ.get("ROBOTS_FILE") else None
ROBOTS_STATUS = int(os.environ["ROBOTS_STATUS"]) if os.environ.get("ROBOTS_STATUS") else None
FLAKY = int(os.environ.get("FLAKY", "0"))
RETRY_AFTER = os.environ.get("RETRY_AFTER")
LOG = os.environ.get("LOG") == "1"
LOG_STATUS = os.environ.get("LOG_STATUS") == "1"

lock = threading.Lock()
hits = {}
GBK = os.environ.get("GBK") == "1"
RICH = os.environ.get("RICH") == "1" or GBK

def html_page(title, body):
    """带导航和页脚噪音的中文页面：GBK=1时整页用GBK编码，头和meta都声明gbk"""
    doc = (f"<html><head><title>{title}</title></head><body><nav>首页 | 新闻 | 关于</nav>"
        f"<h1>{title}</h1>{body}<footer>版权所有 &copy; 示例站点</footer></body></html>")
    if GBK:
        return doc.replace("<head>", '<head><meta charset="gbk">').encode("gbk"), "text/html; charset=gbk"
    return doc.encode("utf-8"), "text/html; charset=utf-8"

class Handler(BaseHTTPRequestHandler):
    def reply(self, status, data, ctype="text/html", extra=None):
        if LOG:
            line = f"{self._t0:.3f} {self.path}"
            if LOG_STATUS:
                line += f" {status}"
            print(line, flush=True)
        self.send_response(status)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Connection", "close")
        for k, v in (extra or {}).items():
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        self._t0 = time.time()
        if self.path == "/robots.txt":
            if ROBOTS_STATUS is not None:
                return self.reply(ROBOTS_STATUS, b"oops", "text/plain")
            if ROBOTS is not None:
                return self.reply(200, ROBOTS, "text/plain")
            return self.reply(404, b"not found")

        time.sleep(DELAY)
        if FLAKY and self.path.startswith("/p/"):
            with lock:
                n = hits.get(self.path, 0)
                hits[self.path] = n + 1
            if n < FLAKY:
                extra = {"Retry-After": RETRY_AFTER} if RETRY_AFTER else None
                return self.reply(503, b"busy", extra=extra)

        if self.path == "/":
            if RICH:
                links = "".join(f'<a href="/p/{i}">第{i}页</a>\n' for i in range(1, N + 1))
                data, ctype = html_page("示例站点首页", f"<p>欢迎来到示例站点。</p>{links}")
                self.reply(200, data, ctype)
            else:
                links = "".join(f'<a href="/p/{i}">p{i}</a>\n' for i in range(1, N + 1))
                self.reply(200, f"<html><body>{links}</body></html>".encode())
        elif self.path.startswith("/p/"):
            if RICH:
                n = self.path[3:]
                data, ctype = html_page(f"第{n}页", f"<p>这是第 {n} 页的正文。&amp; 更多内容。</p>")
                self.reply(200, data, ctype)
            else:
                self.reply(200, f"<html><body>page {self.path}</body></html>".encode())
        else:
            self.reply(404, b"not found")

    def log_message(self, *args):
        pass


class Server(ThreadingHTTPServer):
    # 默认只有 5：几百个连接同时到达时 SYN 会被丢弃，客户端要等 1 秒重传，压测数字会被凭空拉低
    request_queue_size = 1024


server = Server((os.environ.get("BIND", "127.0.0.1"), PORT), Handler)
if os.environ.get("TLS_CERT"):
    import ssl

    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(os.environ["TLS_CERT"], os.environ["TLS_KEY"])
    server.socket = ctx.wrap_socket(server.socket, server_side=True)
server.serve_forever()
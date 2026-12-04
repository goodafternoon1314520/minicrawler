// 响应与JSON

#pragma once
#include <string>
#include <utility>
#include <vector>

namespace mc {

    struct ServerResponse {
        int status = 200;
        std::string content_type = "application/json; charset=utf-8";
        std::string body;
        std::vector<std::pair<std::string, std::string>> headers;  // 额外的头
    };

    const char* reason_phrase(int status);

// 固定带 Content-Type、Content-Length、Connection: close、Cache-Control: no-store、X-Content-Type-Options: nosniff。
// head_only：不发 body，但 Content-Length 仍然是 body 的长度（HEAD 的语义）。
// 头的名和值里的 CR / LF / NUL 会被换成空格，防止头注入。
    std::string serialize_response(const ServerResponse& r, bool head_only);

// {"error":"..."}；message 应当是我们自己写的常量，不要把用户输入放进去
    ServerResponse error_response(int status, const std::string& message);

}  // namespace mc
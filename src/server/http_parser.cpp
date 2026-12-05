#include "server/http_parser.h"

#include <algorithm>
#include <cctype>
#include <cstring>

namespace mc {
    namespace {

        constexpr auto npos = std::string_view::npos;

// RFC 9110 的 tchar：头名只能由这些字符组成
        bool is_tchar(unsigned char c) {
            if (std::isalnum(c)) return true;
            return c != 0 && std::strchr("!#$%&'*+-.^_`|~", c) != nullptr;
        }

        std::string_view trim(std::string_view s) {
            while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
            while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
            return s;
        }

        std::string lower(std::string_view s) {
            std::string out(s);
            std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return out;
        }

    }  // namespace

    ParseResult parse_http_request(std::string_view buf, const ParseLimits& lim) {
        ParseResult r;
        auto fail = [&](int status, const char* why) {
            r.status = ParseStatus::kError;
            r.error_status = status;
            r.error = why;
            return r;
        };

        // 1) 行结束符必须是 CRLF。裸 LF 或裸 CR 是请求走私的常见入口：不同的服务器对它们的理解不一样。
        const size_t term = buf.find("\r\n\r\n");
        const size_t seen = (term == npos) ? buf.size() : term + 4;
        for (size_t i = 0; i < seen; ++i) {
            if (buf[i] == '\n' && (i == 0 || buf[i - 1] != '\r')) return fail(400, "bare LF in request");
            if (buf[i] == '\r' && i + 1 < buf.size() && buf[i + 1] != '\n') return fail(400, "bare CR in request");
        }

        // 2) 请求行
        const size_t line_end = buf.find("\r\n");
        if (line_end == npos) {
            if (buf.size() > lim.max_request_line) return fail(414, "request line too long");  // 还没收到换行就已经太长
            return r;
        }
        if (line_end > lim.max_request_line) return fail(414, "request line too long");

        const std::string_view line = buf.substr(0, line_end);
        const size_t sp1 = line.find(' ');
        const size_t sp2 = (sp1 == npos) ? npos : line.find(' ', sp1 + 1);
        if (sp1 == npos || sp2 == npos || line.find(' ', sp2 + 1) != npos) return fail(400, "malformed request line");
        const std::string_view method = line.substr(0, sp1);
        const std::string_view target = line.substr(sp1 + 1, sp2 - sp1 - 1);
        const std::string_view version = line.substr(sp2 + 1);

        if (method.empty() || method.size() > 16 ||
            !std::all_of(method.begin(), method.end(), [](unsigned char c) { return c >= 'A' && c <= 'Z'; }))
            return fail(400, "invalid method");
        if (target.empty() || target[0] != '/') return fail(400, "request target must start with '/'");
        for (char ch : target) {  // 空格和控制字符不能出现；>= 0x80 的字节放行（curl 会直接发原始 UTF-8），当作数据处理
            const unsigned char u = static_cast<unsigned char>(ch);
            if (u <= 0x20 || u == 0x7F) return fail(400, "invalid character in request target");
        }
        if (version == "HTTP/1.1") r.request.minor_version = 1;
        else if (version == "HTTP/1.0") r.request.minor_version = 0;
        else if (version.rfind("HTTP/", 0) == 0) return fail(505, "unsupported HTTP version");
        else return fail(400, "malformed HTTP version");

        // 3) 头部是否收完
        if (term == npos) {
            // 没有终止符、而且已经到了上限：即使再来几个字节收完，头部也必然超限
            if (buf.size() >= lim.max_header_bytes) return fail(431, "request header too large");
            return r;
        }
        if (term + 4 > lim.max_header_bytes) return fail(431, "request header too large");

        // 4) 头部。到这里 [line_end + 2, term + 2) 之间是若干行，每行以 CRLF 结尾，没有空行
        size_t pos = line_end + 2;
        const size_t end = term + 2;
        size_t count = 0;
        while (pos < end) {
            const size_t e = buf.find("\r\n", pos);  // 一定存在，且不会超过 term
            const std::string_view hline = buf.substr(pos, e - pos);
            pos = e + 2;
            if (hline.empty()) return fail(400, "empty header line");
            if (hline[0] == ' ' || hline[0] == '\t') return fail(400, "obsolete line folding");
            const size_t colon = hline.find(':');
            if (colon == npos || colon == 0) return fail(400, "malformed header");
            const std::string_view name = hline.substr(0, colon);  // 冒号前有空格会被 is_tchar 拒绝
            for (char ch : name)
                if (!is_tchar(static_cast<unsigned char>(ch))) return fail(400, "invalid header name");
            const std::string_view value = trim(hline.substr(colon + 1));
            for (char ch : value) {
                const unsigned char u = static_cast<unsigned char>(ch);
                if ((u < 0x20 && u != '\t') || u == 0x7F) return fail(400, "invalid header value");
            }
            if (++count > lim.max_headers) return fail(431, "too many headers");
            auto [it, inserted] = r.request.headers.emplace(lower(name), std::string(value));
            if (!inserted) {
                it->second += ", ";
                it->second.append(value.data(), value.size());
            }
        }

        // 5) 我们不要请求体：带 body 的请求一律拒绝，就不存在"body 到哪里结束"的歧义
        if (r.request.headers.count("transfer-encoding")) return fail(400, "transfer-encoding is not supported");
        const auto cl = r.request.headers.find("content-length");
        if (cl != r.request.headers.end() && cl->second != "0") return fail(400, "request bodies are not supported");

        // 6) 请求目标：路径解码（不把 '+' 当空格），查询串解析
        r.request.method = std::string(method);
        r.request.target = std::string(target);
        const size_t q = target.find('?');
        const std::string_view raw_path = target.substr(0, q);
        const std::string_view raw_query = (q == npos) ? std::string_view() : target.substr(q + 1);
        if (!percent_decode(raw_path, false, &r.request.path)) return fail(400, "bad percent-encoding in path");
        if (r.request.path.find('\0') != std::string::npos) return fail(400, "NUL in path");
        if (!parse_query(raw_query, lim.max_query_params, &r.request.query)) return fail(400, "bad query string");

        r.status = ParseStatus::kOk;
        r.consumed = term + 4;
        return r;
    }

}  // namespace mc
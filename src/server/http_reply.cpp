#include "server/http_reply.h"

#include "server/json.h"

namespace mc {
    namespace {

        std::string clean(const std::string& s) {
            std::string out = s;
            for (char& c : out)
                if (c == '\r' || c == '\n' || c == '\0') c = ' ';
            return out;
        }

    }  // namespace

    const char* reason_phrase(int status) {
        switch (status) {
            case 200: return "OK";
            case 400: return "Bad Request";
            case 404: return "Not Found";
            case 405: return "Method Not Allowed";
            case 408: return "Request Timeout";
            case 414: return "URI Too Long";
            case 431: return "Request Header Fields Too Large";
            case 500: return "Internal Server Error";
            case 503: return "Service Unavailable";
            case 504: return "Gateway Timeout";
            case 505: return "HTTP Version Not Supported";
            default: return "Unknown";
        }
    }

    std::string serialize_response(const ServerResponse& r, bool head_only) {
        std::string out = "HTTP/1.1 " + std::to_string(r.status) + " " + reason_phrase(r.status) + "\r\n";
        out += "Content-Type: " + clean(r.content_type) + "\r\n";
        out += "Content-Length: " + std::to_string(r.body.size()) + "\r\n";
        out += "Connection: close\r\n";
        out += "Cache-Control: no-store\r\n";
        out += "X-Content-Type-Options: nosniff\r\n";
        for (const auto& [name, value] : r.headers) out += clean(name) + ": " + clean(value) + "\r\n";
        out += "\r\n";
        if (!head_only) out += r.body;
        return out;
    }

    ServerResponse error_response(int status, const std::string& message) {
        ServerResponse r;
        r.status = status;
        r.body = "{\"error\":";
        json_escape_append(&r.body, message);
        r.body += "}";
        return r;
    }

}  // namespace mc
// 请求解析

#pragma once
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "server/url_codec.h"

namespace mc {

    struct HttpRequest {
        std::string method;                          // "GET"
        std::string target;                          // 原始请求目标，例如 "/search?q=%E4%B8%AD"
        std::string path;                            // 已解码，不含查询串
        std::vector<QueryParam> query;               // 已解码
        int minor_version = 1;                       // HTTP/1.x 的 x
        std::map<std::string, std::string> headers;  // 键小写；重复的头用 ", " 合并

        const std::string* param(const std::string& key) const {
            for (const QueryParam& p : query)
                if (p.key == key) return &p.value;  // 同名参数取第一个
            return nullptr;
        }
    };

    struct ParseLimits {
        size_t max_header_bytes = 8192;  // 请求行 + 全部头部 + 结尾空行
        size_t max_request_line = 4096;
        size_t max_headers = 64;
        size_t max_query_params = 32;
    };

    enum class ParseStatus { kNeedMore, kOk, kError };

    struct ParseResult {
        ParseStatus status = ParseStatus::kNeedMore;
        int error_status = 0;  // kError 时应该回复的状态码：400 / 414 / 431 / 505
        std::string error;     // 给日志看的原因
        size_t consumed = 0;   // kOk：请求（到空行为止）占了多少字节
        HttpRequest request;
    };

// 增量解析：每次拿"到目前为止收到的全部字节"调用。数据不够返回 kNeedMore。
// 结构性错误（裸 LF、请求行太长……）在字节到达时立刻报告，不用等整个请求收完。
// 只接受 origin-form 的请求目标；不接受带 body 的请求。
    ParseResult parse_http_request(std::string_view buf, const ParseLimits& lim = ParseLimits());

}  // namespace mc
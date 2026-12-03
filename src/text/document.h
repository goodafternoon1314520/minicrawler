// 把三步串起来

#pragma once
#include <cstdint>
#include <string>

namespace mc {

    struct Document {
        std::string charset;         // 规范名
        std::string charset_source;  // bom | header | meta | utf8 | guess | default
        bool charset_supported = true;  // false: 这台机器的 iconv 不支持，文本是有损的
        std::string title;
        std::string text;
        bool truncated = false;
        std::string content_hash;  // sha256(text)，32 字节
        uint64_t simhash = 0;
    };

// content_type 是响应头里的原始值；body 是原始字节
    Document build_document(const std::string& content_type, const std::string& body);

// Content-Type 是不是 HTML（text/html、application/xhtml+xml）
    bool looks_like_html(const std::string& content_type);

}  // namespace mc
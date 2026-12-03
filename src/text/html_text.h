#pragma once
#include <cstddef>
#include <string>
#include <string_view>

namespace mc {
    struct ExtractOptions {
        size_t max_text_bytes = 1 << 20;                // 正文最多保留多少字节（按UTF-8字符边界截断）
        size_t max_title_bytes = 500;
    };

    struct ExtractedText {
        std::string title;
        std::string text;                               // 段落之间用'\n'分隔，段内空自己压缩成单个空格
        size_t html_bytes = 0;
        bool truncated = false;
    };

    // 输入必须是合法的UTF-8（先过to_utf8），输出也一定是合法UTF-8
    ExtractedText extract_text(const std::string& html_utf8, const ExtractOptions& opt = ExtractOptions());

    // 解码字符实体：&amp; &lt; &#65; &#x4e2d; 等，非法的数字实体变成U+FFFD，不认识的实体原样保留
    std::string decode_entities(std::string_view s);
}
#pragma once
#include <string>
#include <string_view>

namespace mc {

// 把 s 作为 JSON 字符串（带引号）追加到 *out。输出永远是合法的 JSON 字符串、合法的 UTF-8：
//  - 引号、反斜杠、控制字符按规则转义；
//  - 非法的 UTF-8 字节换成 \ufffd；
//  - < > & 也转义成 \u003c \u003e \u0026，U+2028/2029 转义：就算有人把响应嵌进 HTML 或 <script>，也没有注入面。
    void json_escape_append(std::string* out, std::string_view s);

}  // namespace mc
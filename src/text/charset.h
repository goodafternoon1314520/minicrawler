#pragma once
#include <string>
#include <string_view>

namespace mc {
    // 字符集标签（"GBK", "utf8", "latin1"...）-> 规范名：认不出来返回空串
    // 规范名：utf-8 utf-16le utf-16be gb18030 big5 shift_jis euc-kr windows-1252 windows-1251
    // 沿用HTML标准的约定：gb2312/gbk按超集gb18030解码，latin1/iso-8859-1/ascii按windows-1252解码
    std::string normalize_charset(const std::string &label);

    struct CharsetGuess {
        std::string name;                   // 规范名
        std::string source;                 // bom | header | meta | utf8 | guess | default
    };

    // 优先级：BOM > HTTP头 > <meta>（只看前4KB）> 内容恰好是合法的UTF-8 > 能严格按GB18030解码 > windows-1252
    CharsetGuess detect_charset(const std::string &content_type, const std::string &body);

    bool is_valid_utf8(std::string_view s);

    // 把in按charset（规范名）转成UTF-8，输出永远是合法UTF-8：非法字节变成U+FFFD，开头的BOM会被去掉
    // 返回false表示这台机器的iconv不支持该字符集，此时out是保守的有损结果（高位字节全变成U+FFFD）
    bool to_utf8(const std::string &in, const std::string &charset, std::string *out);

    // 这台机器能不能转换这个字符集（测试用他在缺少gconv模块的环境里跳过，而不是误报失败
    bool charset_supported(const std::string &charset);

    // 在 p 处（最多看 left 个字节）读一个严格合法的 UTF-8 序列，返回长度 1~4；非法返回 0。left 至少为 1。
    size_t utf8_sequence_length(const unsigned char *p, size_t left);
}
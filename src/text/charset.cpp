#include "text/charset.h"

#include <iconv.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <unordered_map>

namespace mc {
    namespace {

        constexpr auto npos = std::string::npos;
        constexpr const char* kReplacement = "\xEF\xBF\xBD";  // U+FFFD
        const iconv_t kBadIconv = reinterpret_cast<iconv_t>(static_cast<intptr_t>(-1));

        std::string lower(std::string s) {
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return s;
        }

        std::string trim_label(const std::string& s) {
            size_t b = 0, e = s.size();
            auto junk = [](char c) { return std::isspace(static_cast<unsigned char>(c)) || c == '"' || c == '\''; };
            while (b < e && junk(s[b])) ++b;
            while (e > b && junk(s[e - 1])) --e;
            return s.substr(b, e - b);
        }

// 规范名 -> iconv 认识的名字
        const char* iconv_name(const std::string& cs) {
            if (cs == "utf-8") return "UTF-8";
            if (cs == "utf-16le") return "UTF-16LE";
            if (cs == "utf-16be") return "UTF-16BE";
            if (cs == "gb18030") return "GB18030";
            if (cs == "big5") return "BIG5";
            if (cs == "shift_jis") return "CP932";  // HTML 标准里的 Shift_JIS 实际是 windows-31j
            if (cs == "euc-jp") return "EUC-JP";
            if (cs == "euc-kr") return "CP949";     // HTML 标准里的 EUC-KR 实际是 windows-949
            if (cs == "windows-1252") return "CP1252";
            if (cs == "windows-1251") return "CP1251";
            return nullptr;
        }

// 严格的 UTF-8 校验：拒绝过长编码、代理区码点、超过 U+10FFFF 的码点。
// 返回 p 处合法序列的长度（1~4），非法返回 0。
        size_t utf8_seq_len(const unsigned char* p, size_t left) {
            const unsigned char c = p[0];
            auto cont = [&](size_t k, unsigned char lo = 0x80, unsigned char hi = 0xBF) {
                return k < left && p[k] >= lo && p[k] <= hi;
            };
            if (c < 0x80) return 1;
            if (c >= 0xC2 && c <= 0xDF) return cont(1) ? 2 : 0;
            if (c == 0xE0) return (cont(1, 0xA0, 0xBF) && cont(2)) ? 3 : 0;
            if (c == 0xED) return (cont(1, 0x80, 0x9F) && cont(2)) ? 3 : 0;  // 排除代理区 D800-DFFF
            if (c >= 0xE1 && c <= 0xEF) return (cont(1) && cont(2)) ? 3 : 0;
            if (c == 0xF0) return (cont(1, 0x90, 0xBF) && cont(2) && cont(3)) ? 4 : 0;
            if (c >= 0xF1 && c <= 0xF3) return (cont(1) && cont(2) && cont(3)) ? 4 : 0;
            if (c == 0xF4) return (cont(1, 0x80, 0x8F) && cont(2) && cont(3)) ? 4 : 0;
            return 0;
        }

        void sanitize_utf8(std::string_view in, std::string* out) {
            const auto* p = reinterpret_cast<const unsigned char*>(in.data());
            size_t i = 0;
            while (i < in.size()) {
                const size_t n = utf8_seq_len(p + i, in.size() - i);
                if (n == 0) {
                    out->append(kReplacement, 3);
                    ++i;
                } else {
                    out->append(in.data() + i, n);
                    i += n;
                }
            }
        }

        void lossy_ascii(std::string_view in, std::string* out) {
            for (unsigned char c : in) {
                if (c < 0x80) out->push_back(static_cast<char>(c));
                else out->append(kReplacement, 3);
            }
        }

// 从 "text/html; charset=GBK" 或一整个 <meta ...> 标签里取出 charset 的值（已转小写）
        std::string charset_param(const std::string& text) {
            const std::string lo = lower(text);
            size_t p = 0;
            while ((p = lo.find("charset", p)) != npos) {
                size_t q = p + 7;
                while (q < lo.size() && std::isspace(static_cast<unsigned char>(lo[q]))) ++q;
                if (q < lo.size() && lo[q] == '=') {
                    ++q;
                    while (q < lo.size() && std::isspace(static_cast<unsigned char>(lo[q]))) ++q;
                    if (q < lo.size() && (lo[q] == '"' || lo[q] == '\'')) ++q;
                    size_t e = q;
                    while (e < lo.size() && !std::strchr(";\"' \t\r\n>/", lo[e])) ++e;
                    return lo.substr(q, e - q);
                }
                p = q;  // "charset" 后面不是 '='（比如出现在 content="... charset encoding ..." 里），继续找
            }
            return "";
        }

// <meta charset=x> 和 <meta http-equiv=... content="...; charset=x"> 都能识别。
// 只看前 4KB：HTML 标准也只看文档开头，而且 meta 必须出现在那里才有意义。
        std::string meta_charset(const std::string& body) {
            const std::string head = lower(body.substr(0, std::min<size_t>(body.size(), 4096)));
            size_t p = 0;
            while ((p = head.find("<meta", p)) != npos) {
                const size_t e = head.find('>', p);
                if (e == npos) break;
                std::string cs = charset_param(head.substr(p, e - p));
                if (!cs.empty()) return cs;
                p = e;
            }
            return "";
        }

// 严格检查 in（最多看前 limit 字节）能否被 iconv 无错误地解码
        bool iconv_strict(const std::string& in, const char* name, size_t limit) {
            iconv_t cd = iconv_open("UTF-8", name);
            if (cd == kBadIconv) return false;
            const bool truncated = in.size() > limit;
            size_t left = std::min(in.size(), limit);
            char* ip = const_cast<char*>(in.data());
            char buf[8192];
            bool ok = true;
            while (left > 0) {
                char* op = buf;
                size_t oleft = sizeof buf;
                if (iconv(cd, &ip, &left, &op, &oleft) != static_cast<size_t>(-1)) break;
                if (errno == E2BIG) continue;
                // 被截断的输入末尾可能停在一个多字节字符中间，这不算错
                ok = (errno == EINVAL && truncated);
                break;
            }
            iconv_close(cd);
            return ok;
        }

    }  // namespace

    std::string normalize_charset(const std::string& label) {
        static const std::unordered_map<std::string, std::string> kLabels = {
                {"utf-8", "utf-8"},          {"utf8", "utf-8"},           {"unicode-1-1-utf-8", "utf-8"},
                {"utf-16le", "utf-16le"},    {"utf-16", "utf-16le"},      {"utf-16be", "utf-16be"},
                {"gb2312", "gb18030"},       {"gbk", "gb18030"},          {"gb18030", "gb18030"},
                {"x-gbk", "gb18030"},        {"big5", "big5"},            {"big5-hkscs", "big5"},
                {"x-x-big5", "big5"},        {"shift_jis", "shift_jis"},  {"shift-jis", "shift_jis"},
                {"sjis", "shift_jis"},       {"x-sjis", "shift_jis"},     {"windows-31j", "shift_jis"},
                {"ms_kanji", "shift_jis"},   {"euc-jp", "euc-jp"},        {"euc-kr", "euc-kr"},
                {"ks_c_5601-1987", "euc-kr"}, {"windows-949", "euc-kr"},  {"iso-8859-1", "windows-1252"},
                {"latin1", "windows-1252"},  {"l1", "windows-1252"},      {"us-ascii", "windows-1252"},
                {"ascii", "windows-1252"},   {"windows-1252", "windows-1252"}, {"cp1252", "windows-1252"},
                {"windows-1251", "windows-1251"}, {"cp1251", "windows-1251"},
        };
        auto it = kLabels.find(lower(trim_label(label)));
        return it == kLabels.end() ? "" : it->second;
    }

    bool is_valid_utf8(std::string_view s) {
        const auto* p = reinterpret_cast<const unsigned char*>(s.data());
        size_t i = 0;
        while (i < s.size()) {
            const size_t n = utf8_seq_len(p + i, s.size() - i);
            if (n == 0) return false;
            i += n;
        }
        return true;
    }

    bool charset_supported(const std::string& charset) {
        if (charset == "utf-8") return true;
        const char* name = iconv_name(charset);
        if (!name) return false;
        iconv_t cd = iconv_open("UTF-8", name);
        if (cd == kBadIconv) return false;
        iconv_close(cd);
        return true;
    }

    CharsetGuess detect_charset(const std::string& content_type, const std::string& body) {
        auto starts = [&](const char* bom, size_t n) { return body.size() >= n && std::memcmp(body.data(), bom, n) == 0; };
        if (starts("\xEF\xBB\xBF", 3)) return {"utf-8", "bom"};
        if (starts("\xFF\xFE", 2)) return {"utf-16le", "bom"};
        if (starts("\xFE\xFF", 2)) return {"utf-16be", "bom"};

        std::string cs = normalize_charset(charset_param(content_type));
        if (!cs.empty()) return {cs, "header"};  // 头里写了就信它，和浏览器一致（即使它写错了）

        cs = normalize_charset(meta_charset(body));
        if (!cs.empty()) {
            // 我们是靠 ASCII 方式读到 meta 的，所以页面不可能真的是 UTF-16；HTML 标准也这样规定
            if (cs == "utf-16le" || cs == "utf-16be") cs = "utf-8";
            return {cs, "meta"};
        }

        if (is_valid_utf8(body)) return {"utf-8", "utf8"};  // 纯 ASCII 也走这里
        if (charset_supported("gb18030") && iconv_strict(body, "GB18030", 256 * 1024)) return {"gb18030", "guess"};
        return {"windows-1252", "default"};
    }

    bool to_utf8(const std::string& in, const std::string& charset, std::string* out) {
        out->clear();
        std::string_view src = in;

        if (charset == "utf-8") {
            if (src.size() >= 3 && src.substr(0, 3) == "\xEF\xBB\xBF") src.remove_prefix(3);
            out->reserve(src.size());
            sanitize_utf8(src, out);
            return true;
        }

        const char* name = iconv_name(charset);
        iconv_t cd = name ? iconv_open("UTF-8", name) : kBadIconv;
        if (cd == kBadIconv) {
            lossy_ascii(src, out);
            return false;
        }

        out->reserve(in.size() + in.size() / 2);
        char* ip = const_cast<char*>(src.data());
        size_t left = src.size();
        char buf[8192];
        while (left > 0) {
            char* op = buf;
            size_t oleft = sizeof buf;
            const size_t r = iconv(cd, &ip, &left, &op, &oleft);
            out->append(buf, sizeof buf - oleft);  // 不管成败，已经转好的部分先收下
            if (r != static_cast<size_t>(-1)) break;
            if (errno == E2BIG) continue;          // 输出缓冲区满了，接着转
            if (errno == EILSEQ) {                 // 遇到非法字节：写一个替换符，跳过它，重新同步
                out->append(kReplacement, 3);
                ++ip;
                --left;
                iconv(cd, nullptr, nullptr, nullptr, nullptr);  // 复位转换状态
                continue;
            }
            out->append(kReplacement, 3);  // EINVAL：输入末尾是不完整的多字节序列
            break;
        }
        iconv_close(cd);

        if (out->compare(0, 3, "\xEF\xBB\xBF") == 0) out->erase(0, 3);  // UTF-16 的 BOM 转换后会留下 U+FEFF
        return true;
    }

    size_t utf8_sequence_length(const unsigned char* p, size_t left) { return utf8_seq_len(p, left); }

}  // namespace mc
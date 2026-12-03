#include "text/html_text.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <unordered_set>

namespace mc {
    namespace {
        constexpr auto npos = std::string::npos;

        bool is_alpha(char c) { return std::isalpha(static_cast<unsigned char>(c)) != 0; }
        bool is_alnum(char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0; }
        bool is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }

        std::string lower(std::string s) {
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return s;
        }

        // 不区分大小写的字串查找
        size_t ifind(const std::string& s, const std::string& needle, size_t from) {
            if (from > s.size())
                return npos;
            auto it = std::search(s.begin() + static_cast<std::ptrdiff_t>(from), s.end(), needle.begin(), needle.end(),
                                    [](char a, char b) {
                                                return std::tolower(static_cast<unsigned char>(a)) ==
                                                       std::tolower(static_cast<unsigned char>(b));
            });
            return it == s.end() ? npos : static_cast<size_t>(it - s.begin());
        }

        // 不超过n字节，且不把一个UTF-8字符截成两半的最大长度
        size_t utf8_cut(const std::string& s, size_t n) {
            if (n >= s.size())
                return s.size();
            while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80)
                --n;
            return n;
        }

        void append_utf8(std::string* out, uint32_t cp) {
            if (cp < 0x80)
                out->push_back(static_cast<char>(cp));
            else if (cp < 0x800) {
                out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
                out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
            else if (cp < 0x10000) {
                out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
                out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
            else {
                out->push_back(static_cast<char>(0xF0 | (cp >> 18)));
                out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
        }

        int digit_value(char c, int base) {
            int v;
            if (c >= '0' && c <= '9')
                v = c - '0';
            else if (c >= 'a' && c <= 'f')
                v = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F')
                v = c - 'A' + 10;
            else
                return -1;
            return v < base ? v : -1;
        }

        struct Entity {
            const char* name;
            const char* utf8;
        };

        const Entity kEntities[] = {
                {"amp", "&"},           {"lt", "<"},            {"gt", ">"},            {"quot", "\""},
                {"apos", "'"},          {"nbsp", "\xC2\xA0"},   {"copy", "\xC2\xA9"},   {"reg", "\xC2\xAE"},
                {"trade", "\xE2\x84\xA2"}, {"hellip", "\xE2\x80\xA6"}, {"mdash", "\xE2\x80\x94"}, {"ndash", "\xE2\x80\x93"},
                {"laquo", "\xC2\xAB"},  {"raquo", "\xC2\xBB"},  {"ldquo", "\xE2\x80\x9C"}, {"rdquo", "\xE2\x80\x9D"},
                {"lsquo", "\xE2\x80\x98"}, {"rsquo", "\xE2\x80\x99"}, {"bull", "\xE2\x80\xA2"}, {"middot", "\xC2\xB7"},
                {"times", "\xC3\x97"},  {"divide", "\xC3\xB7"}, {"deg", "\xC2\xB0"},    {"plusmn", "\xC2\xB1"},
                {"euro", "\xE2\x82\xAC"}, {"pound", "\xC2\xA3"}, {"yen", "\xC2\xA5"},   {"cent", "\xC2\xA2"},
                {"sect", "\xC2\xA7"},   {"eacute", "\xC3\xA9"}, {"egrave", "\xC3\xA8"}, {"agrave", "\xC3\xA0"},
                {"aacute", "\xC3\xA1"}, {"ouml", "\xC3\xB6"},   {"uuml", "\xC3\xBC"},   {"auml", "\xC3\xA4"},
                {"szlig", "\xC3\x9F"},  {"ccedil", "\xC3\xA7"}, {"ntilde", "\xC3\xB1"},
        };

        // 一行文字的累加器：空白压缩成一个空格，首尾空白丢弃，NUL 当作空白。
        class LineBuilder {
        public:
            void add(std::string_view s) {
                for (size_t k = 0; k < s.size();) {
                    const unsigned char c = static_cast<unsigned char>(s[k]);
                    auto at = [&](size_t off) { return k + off < s.size() ? static_cast<unsigned char>(s[k + off]) : 0; };
                    if (is_space(static_cast<char>(c)) || c == 0) { pending_ = true; ++k; continue; }
                    if (c == 0xC2 && at(1) == 0xA0) { pending_ = true; k += 2; continue; }                  // U+00A0 不换行空格
                    if (c == 0xE3 && at(1) == 0x80 && at(2) == 0x80) { pending_ = true; k += 3; continue; }  // U+3000 全角空格
                    if (c == 0xE2 && at(1) == 0x80 && at(2) == 0x8B) { k += 3; continue; }                  // U+200B 零宽空格：丢弃
                    if (c == 0xEF && at(1) == 0xBB && at(2) == 0xBF) { k += 3; continue; }                  // U+FEFF：丢弃
                    if (pending_ && !line_.empty()) line_.push_back(' ');
                    pending_ = false;
                    line_.push_back(static_cast<char>(c));
                    ++k;
                }
            }
            void space() { pending_ = true; }
            std::string take() {
                std::string out;
                out.swap(line_);
                pending_ = false;
                return out;
            }

        private:
            std::string line_;
            bool pending_ = false;
        };

        struct Tag {
            bool ok = false;
            bool closing = false;
            bool self_closing = false;
            std::string name;  // 小写
            size_t end = 0;    // '>' 之后的位置
        };

// h[i] == '<'。不是标签（比如 "a < b"）时返回 ok=false。
// 属性值里的引号只在前面紧跟 '=' 时才算引号，所以 <p don't> 里的撇号不会吞掉后面的内容。
        Tag read_tag(const std::string& h, size_t i) {
            Tag t;
            const size_t n = h.size();
            size_t p = i + 1;
            if (p < n && h[p] == '/') {
                t.closing = true;
                ++p;
            }
            if (p >= n || !is_alpha(h[p])) return t;
            const size_t s = p;
            while (p < n && (is_alnum(h[p]) || h[p] == '-' || h[p] == ':')) ++p;
            t.name = lower(h.substr(s, p - s));

            char quote = 0;
            char prev = 0;  // 上一个非空白字符
            for (; p < n; ++p) {
                const char c = h[p];
                if (quote) {
                    if (c == quote) quote = 0;
                    continue;
                }
                if ((c == '"' || c == '\'') && prev == '=') {
                    quote = c;
                    prev = c;
                    continue;
                }
                if (c == '>') break;
                if (!is_space(c)) prev = c;
            }
            t.end = (p >= n) ? n : p + 1;
            t.self_closing = (p < n && p > i && h[p - 1] == '/');
            t.ok = true;
            return t;
        }

// 内容是原始文本、不含标记的元素；跳过它们要靠找 </name>，而不是数嵌套
        const std::unordered_set<std::string>& raw_text_tags() {
            static const std::unordered_set<std::string> s = {"script", "style", "textarea", "iframe", "xmp"};
            return s;
        }

// 页面噪音：整段跳过（要数嵌套层数）。
// 注意没有 form：ASP.NET 站点常常用一个 <form> 包住整个页面。
        const std::unordered_set<std::string>& noise_tags() {
            static const std::unordered_set<std::string> s = {"noscript", "template", "svg",    "nav",
                                                              "footer",   "aside",    "select", "button", "canvas"};
            return s;
        }

// 会让文字另起一行的元素
        const std::unordered_set<std::string>& block_tags() {
            static const std::unordered_set<std::string> s = {
                    "p",  "div", "section", "article", "main", "header", "h1", "h2", "h3", "h4", "h5", "h6", "ul",
                    "ol", "li",  "dl",      "dt",      "dd",   "tr",     "table", "thead", "tbody", "tfoot", "br",
                    "hr", "blockquote", "pre", "figure", "figcaption", "address", "details", "summary", "body",
                    "html", "form", "fieldset", "caption", "legend", "center", "menu"};
            return s;
        }

// from 在 <name ...> 之后。跳到 </name> 之后；找不到就跳到文档末尾。
        size_t skip_raw(const std::string& h, size_t from, const std::string& name) {
            const size_t e = ifind(h, "</" + name, from);
            if (e == npos) return h.size();
            const size_t gt = h.find('>', e);
            return gt == npos ? h.size() : gt + 1;
        }

// 跳过一个会嵌套的噪音元素：数同名标签的层数，直到配平。
        size_t skip_nested(const std::string& h, size_t from, const std::string& name) {
            const size_t n = h.size();
            size_t i = from;
            int depth = 1;
            while (i < n) {
                const size_t lt = h.find('<', i);
                if (lt == npos) return n;
                if (h.compare(lt, 4, "<!--") == 0) {
                    const size_t e = h.find("-->", lt + 4);
                    i = (e == npos) ? n : e + 3;
                    continue;
                }
                Tag t = read_tag(h, lt);
                if (!t.ok) {
                    i = lt + 1;
                    continue;
                }
                i = t.end;
                // 区域里的 <script> 字符串可能含有 "<nav>" 之类的字样，不能让它们干扰层数
                if (!t.closing && !t.self_closing && raw_text_tags().count(t.name)) {
                    i = skip_raw(h, i, t.name);
                    continue;
                }
                if (t.name == name) {
                    if (t.closing) {
                        if (--depth == 0) return i;
                    } else if (!t.self_closing) {
                        ++depth;
                    }
                }
            }
            return n;
        }
    }

    std::string decode_entities(std::string_view s) {
        std::string out;
        out.reserve(s.size());
        size_t i = 0;
        while (i < s.size()) {
            if (s[i] != '&') {
                out.push_back(s[i++]);
                continue;
            }
            const size_t semi = s.find(';', i + 1);
            if (semi == std::string_view::npos || semi - i > 33 || semi == i + 1) {
                out.push_back('&');
                ++i;
                continue;
            }
            const std::string_view name = s.substr(i + 1, semi - i - 1);

            if (name[0] == '#') {
                size_t k = 1;
                int base = 10;
                if (k < name.size() && (name[k] == 'x' || name[k] == 'X')) {
                    base = 16;
                    ++k;
                }
                bool ok = k < name.size() && name.size() - k <= 8;
                uint64_t v = 0;
                for (; ok && k < name.size(); ++k) {
                    const int d = digit_value(name[k], base);
                    if (d < 0) ok = false;
                    else v = v * static_cast<uint64_t>(base) + static_cast<uint64_t>(d);
                }
                if (!ok) {
                    out.push_back('&');
                    ++i;
                    continue;
                }
                uint32_t cp = static_cast<uint32_t>(v);
                if (v == 0 || v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) cp = 0xFFFD;
                append_utf8(&out, cp);
                i = semi + 1;
                continue;
            }

            const Entity* hit = nullptr;
            for (const Entity& e : kEntities) {
                if (name == e.name) {
                    hit = &e;
                    break;
                }
            }
            if (!hit) {  // 不认识的实体原样保留，只吃掉一个 '&'，让后面的内容继续被扫描
                out.push_back('&');
                ++i;
                continue;
            }
            out += hit->utf8;
            i = semi + 1;
        }
        return out;
    }

    ExtractedText extract_text(const std::string& h, const ExtractOptions& opt) {
        ExtractedText r;
        r.html_bytes = h.size();
        const size_t n = h.size();

        LineBuilder lb;
        std::string chunk;  // 还没解码的文本片段
        bool done = false;

        auto flush_text = [&] {
            if (chunk.empty()) return;
            lb.add(decode_entities(chunk));
            chunk.clear();
        };
        auto emit_line = [&] {
            std::string l = lb.take();
            if (l.empty()) return;
            const size_t sep = r.text.empty() ? 0 : 1;
            if (r.text.size() + sep >= opt.max_text_bytes) {
                r.truncated = true;
                done = true;
                return;
            }
            const size_t room = opt.max_text_bytes - r.text.size() - sep;
            if (l.size() > room) {
                l.resize(utf8_cut(l, room));
                r.truncated = true;
                done = true;
            }
            if (l.empty()) return;
            if (sep) r.text.push_back('\n');
            r.text += l;
        };

        size_t i = 0;
        while (i < n && !done) {
            const size_t lt = h.find('<', i);
            if (lt == npos) {
                chunk.append(h, i, n - i);
                break;
            }
            chunk.append(h, i, lt - i);

            if (h.compare(lt, 4, "<!--") == 0) {  // 注释
                const size_t e = h.find("-->", lt + 4);
                i = (e == npos) ? n : e + 3;
                continue;
            }
            Tag t = read_tag(h, lt);
            if (!t.ok) {
                if (lt + 1 < n && (h[lt + 1] == '!' || h[lt + 1] == '?')) {  // <!DOCTYPE ...> / <?xml ...?>
                    const size_t e = h.find('>', lt);
                    i = (e == npos) ? n : e + 1;
                } else {  // 单独的 '<'，比如 "1 < 2"：它就是文字
                    chunk.push_back('<');
                    i = lt + 1;
                }
                continue;
            }

            flush_text();
            i = t.end;
            const std::string& name = t.name;

            if (name == "title" && !t.closing) {
                const size_t e = ifind(h, "</title", i);
                if (e != npos) {  // 没有结束标签就当它不存在，别吞掉后面的内容
                    if (r.title.empty()) {
                        LineBuilder tb;
                        tb.add(decode_entities(h.substr(i, e - i)));
                        std::string title = tb.take();
                        title.resize(utf8_cut(title, opt.max_title_bytes));
                        r.title = std::move(title);
                    }
                    const size_t gt = h.find('>', e);
                    i = (gt == npos) ? n : gt + 1;
                }
            } else if (!t.closing && !t.self_closing && raw_text_tags().count(name)) {
                i = skip_raw(h, i, name);
            } else if (!t.closing && !t.self_closing && noise_tags().count(name)) {
                i = skip_nested(h, i, name);
            } else if (block_tags().count(name)) {
                emit_line();
            } else if (name == "td" || name == "th") {
                lb.space();
            }
        }
        if (!done) {
            flush_text();
            emit_line();
        }

        if (r.title.empty() && !r.text.empty()) {  // 没有 <title>：用正文第一行
            std::string first = r.text.substr(0, r.text.find('\n'));
            first.resize(utf8_cut(first, std::min<size_t>(opt.max_title_bytes, 120)));
            r.title = std::move(first);
        }
        return r;
    }
}
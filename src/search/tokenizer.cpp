#include "search/tokenizer.h"

#include <cstdint>

namespace mc {
    namespace {

        struct Decoded {
            uint32_t cp;
            size_t len;
            bool valid;
        };

// 解码 s[i] 处的一个码点。非法序列（过长编码、代理区、超范围、被截断）返回 valid=false，长度 1，
// 调用方跳过一个字节后重新同步。
        Decoded decode(std::string_view s, size_t i) {
            const size_t left = s.size() - i;
            auto b = [&](size_t k) { return static_cast<uint32_t>(static_cast<unsigned char>(s[i + k])); };
            auto cont = [&](size_t k) { return k < left && (b(k) & 0xC0) == 0x80; };
            const uint32_t c = b(0);

            if (c < 0x80) return {c, 1, true};
            if (c >= 0xC2 && c <= 0xDF && cont(1)) return {((c & 0x1F) << 6) | (b(1) & 0x3F), 2, true};
            if (c >= 0xE0 && c <= 0xEF && cont(1) && cont(2)) {
                const uint32_t cp = ((c & 0x0F) << 12) | ((b(1) & 0x3F) << 6) | (b(2) & 0x3F);
                if (cp >= 0x800 && !(cp >= 0xD800 && cp <= 0xDFFF)) return {cp, 3, true};
            } else if (c >= 0xF0 && c <= 0xF4 && cont(1) && cont(2) && cont(3)) {
                const uint32_t cp = ((c & 0x07) << 18) | ((b(1) & 0x3F) << 12) | ((b(2) & 0x3F) << 6) | (b(3) & 0x3F);
                if (cp >= 0x10000 && cp <= 0x10FFFF) return {cp, 4, true};
            }
            return {0, 1, false};
        }

        void append_utf8(std::string* out, uint32_t cp) {
            if (cp < 0x80) {
                out->push_back(static_cast<char>(cp));
            } else if (cp < 0x800) {
                out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
                out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            } else if (cp < 0x10000) {
                out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
                out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            } else {
                out->push_back(static_cast<char>(0xF0 | (cp >> 18)));
                out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
        }

        enum class Kind { kSep, kWord, kCjk };
        struct Cls {
            Kind kind;
            uint32_t cp;  // 折叠之后的码点
        };

        bool in(uint32_t cp, uint32_t lo, uint32_t hi) { return cp >= lo && cp <= hi; }

        Cls classify(uint32_t cp) {
            const Cls sep{Kind::kSep, 0};

            if (cp < 0x80) {
                if (cp >= 'a' && cp <= 'z') return {Kind::kWord, cp};
                if (cp >= 'A' && cp <= 'Z') return {Kind::kWord, cp + 32};
                if (cp >= '0' && cp <= '9') return {Kind::kWord, cp};
                return sep;
            }
            // 全角字母数字折叠成半角
            if (in(cp, 0xFF10, 0xFF19)) return {Kind::kWord, '0' + (cp - 0xFF10)};
            if (in(cp, 0xFF21, 0xFF3A)) return {Kind::kWord, 'a' + (cp - 0xFF21)};
            if (in(cp, 0xFF41, 0xFF5A)) return {Kind::kWord, 'a' + (cp - 0xFF41)};

            // 汉字、假名、谚文
            if (in(cp, 0x3400, 0x4DBF) || in(cp, 0x4E00, 0x9FFF) || in(cp, 0xF900, 0xFAFF) || in(cp, 0x20000, 0x2FA1F) ||
                in(cp, 0x3041, 0x309F) || (in(cp, 0x30A1, 0x30FF) && cp != 0x30FB) || in(cp, 0xAC00, 0xD7AF) || cp == 0x3005)
                return {Kind::kCjk, cp};

            // 标点、符号、控制字符、表情、私用区、全角标点……统统是分隔符
            if (in(cp, 0x80, 0xBF) && cp != 0xAA && cp != 0xB5 && cp != 0xBA) return sep;
            if (cp == 0xD7 || cp == 0xF7) return sep;
            if (in(cp, 0x2000, 0x2BFF) || in(cp, 0x2E00, 0x2E7F) || in(cp, 0x3000, 0x303F) || in(cp, 0xE000, 0xF8FF) ||
                in(cp, 0xFE00, 0xFE6F) || in(cp, 0xFF00, 0xFFFF) || in(cp, 0x1F000, 0x1FFFF) || in(cp, 0xE0000, 0xEFFFF))
                return sep;

            // 其余当作字母，做最简单的大小写折叠（Latin-1、希腊、西里尔）
            if (in(cp, 0xC0, 0xDE)) return {Kind::kWord, cp + 0x20};
            if (in(cp, 0x391, 0x3A9) && cp != 0x3A2) return {Kind::kWord, cp + 0x20};
            if (in(cp, 0x410, 0x42F)) return {Kind::kWord, cp + 0x20};
            if (in(cp, 0x400, 0x40F)) return {Kind::kWord, cp + 0x50};
            return {Kind::kWord, cp};
        }

// 把码点流变成词。两个状态：正在拼的一个"字母词"，和正在进行的一段 CJK。
        class Splitter {
        public:
            explicit Splitter(std::vector<std::string>* out) : out_(out) {}

            void sep() {
                end_word();
                end_cjk();
            }
            void word(uint32_t cp) {
                end_cjk();
                if (overflow_) return;
                append_utf8(&word_, cp);
                if (word_.size() > kMaxTermBytes) {  // 太长：不再累积，整个词最后丢弃（不让一个巨大的 base64 串吃光内存）
                    overflow_ = true;
                    word_.clear();
                }
            }
            void cjk(uint32_t cp) {
                end_word();
                std::string c;
                append_utf8(&c, cp);
                if (cjk_run_ >= 1) out_->push_back(prev_ + c);  // 和上一个字符组成二元组
                prev_ = std::move(c);
                ++cjk_run_;
            }
            void finish() { sep(); }

        private:
            void end_word() {
                if (!word_.empty() && !overflow_) out_->push_back(std::move(word_));
                word_.clear();
                overflow_ = false;
            }
            void end_cjk() {
                if (cjk_run_ == 1) out_->push_back(prev_);  // 孤立的单个 CJK 字符本身就是一个词
                prev_.clear();
                cjk_run_ = 0;
            }

            std::vector<std::string>* out_;
            std::string word_;
            bool overflow_ = false;
            std::string prev_;
            size_t cjk_run_ = 0;
        };

    }  // namespace

    std::vector<std::string> tokenize(std::string_view text) {
        std::vector<std::string> out;
        Splitter sp(&out);
        size_t i = 0;
        while (i < text.size()) {
            const Decoded d = decode(text, i);
            i += d.len;
            if (!d.valid) {
                sp.sep();
                continue;
            }
            const Cls c = classify(d.cp);
            switch (c.kind) {
                case Kind::kSep: sp.sep(); break;
                case Kind::kWord: sp.word(c.cp); break;
                case Kind::kCjk: sp.cjk(c.cp); break;
            }
        }
        sp.finish();
        return out;
    }

}  // namespace mc
#pragma once
#include <cctype>
#include <cstring>
#include <string>
#include <string_view>

#include "text/charset.h"

namespace jsoncheck {

    class Parser {
    public:
        explicit Parser(std::string_view s) : s_(s) {}
        bool parse() {
            ws();
            if (!value(0)) return false;
            ws();
            return i_ == s_.size();
        }

    private:
        void ws() {
            while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\t' || s_[i_] == '\n' || s_[i_] == '\r')) ++i_;
        }
        bool lit(const char* w) {
            const std::string_view v(w);
            if (s_.substr(i_, v.size()) != v) return false;
            i_ += v.size();
            return true;
        }
        bool value(int depth) {
            if (depth > 64 || i_ >= s_.size()) return false;
            switch (s_[i_]) {
                case '{': return object(depth);
                case '[': return array(depth);
                case '"': return string();
                case 't': return lit("true");
                case 'f': return lit("false");
                case 'n': return lit("null");
                default: return number();
            }
        }
        bool object(int depth) {
            ++i_;
            ws();
            if (i_ < s_.size() && s_[i_] == '}') { ++i_; return true; }
            while (true) {
                ws();
                if (!string()) return false;
                ws();
                if (i_ >= s_.size() || s_[i_] != ':') return false;
                ++i_;
                ws();
                if (!value(depth + 1)) return false;
                ws();
                if (i_ >= s_.size()) return false;
                if (s_[i_] == ',') { ++i_; continue; }
                if (s_[i_] == '}') { ++i_; return true; }
                return false;
            }
        }
        bool array(int depth) {
            ++i_;
            ws();
            if (i_ < s_.size() && s_[i_] == ']') { ++i_; return true; }
            while (true) {
                ws();
                if (!value(depth + 1)) return false;
                ws();
                if (i_ >= s_.size()) return false;
                if (s_[i_] == ',') { ++i_; continue; }
                if (s_[i_] == ']') { ++i_; return true; }
                return false;
            }
        }
        bool string() {
            if (i_ >= s_.size() || s_[i_] != '"') return false;
            ++i_;
            while (i_ < s_.size()) {
                const unsigned char c = static_cast<unsigned char>(s_[i_++]);
                if (c == '"') return true;
                if (c < 0x20) return false;  // JSON 字符串里不允许出现裸控制字符
                if (c == '\\') {
                    if (i_ >= s_.size()) return false;
                    const char e = s_[i_++];
                    if (e == 'u') {
                        for (int k = 0; k < 4; ++k) {
                            if (i_ >= s_.size() || !std::isxdigit(static_cast<unsigned char>(s_[i_]))) return false;
                            ++i_;
                        }
                    } else if (e == 0 || !std::strchr("\"\\/bfnrt", e)) {
                        return false;
                    }
                }
            }
            return false;
        }
        bool digits(size_t* n) {
            *n = 0;
            while (i_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[i_]))) { ++i_; ++*n; }
            return *n > 0;
        }
        bool number() {
            if (i_ < s_.size() && s_[i_] == '-') ++i_;
            size_t n;
            if (!digits(&n)) return false;
            if (i_ < s_.size() && s_[i_] == '.') { ++i_; if (!digits(&n)) return false; }
            if (i_ < s_.size() && (s_[i_] == 'e' || s_[i_] == 'E')) {
                ++i_;
                if (i_ < s_.size() && (s_[i_] == '+' || s_[i_] == '-')) ++i_;
                if (!digits(&n)) return false;
            }
            return true;
        }

        std::string_view s_;
        size_t i_ = 0;
    };

// 整份文档必须是合法的 UTF-8，并且是一个合法的 JSON 值
    inline bool is_valid_json(const std::string& s) { return mc::is_valid_utf8(s) && Parser(s).parse(); }

}  // namespace jsoncheck
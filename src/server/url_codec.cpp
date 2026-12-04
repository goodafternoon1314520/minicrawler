#include "server/url_codec.h"

namespace mc {
    namespace {

        constexpr auto npos = std::string_view::npos;

        int hex_value(char c) {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        }

    }  // namespace

    bool percent_decode(std::string_view in, bool plus_as_space, std::string* out) {
        out->clear();
        out->reserve(in.size());
        for (size_t i = 0; i < in.size(); ++i) {
            const char c = in[i];
            if (c == '%') {
                if (i + 2 >= in.size()) return false;  // 后面不够两个字符
                const int hi = hex_value(in[i + 1]);
                const int lo = hex_value(in[i + 2]);
                if (hi < 0 || lo < 0) return false;
                out->push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
            } else if (c == '+' && plus_as_space) {
                out->push_back(' ');
            } else {
                out->push_back(c);
            }
        }
        return true;
    }

    bool parse_query(std::string_view qs, size_t max_params, std::vector<QueryParam>* out) {
        out->clear();
        size_t pos = 0;
        while (pos <= qs.size()) {
            const size_t amp = qs.find('&', pos);
            const std::string_view piece = qs.substr(pos, amp == npos ? npos : amp - pos);
            pos = (amp == npos) ? qs.size() + 1 : amp + 1;
            if (piece.empty()) continue;
            if (out->size() >= max_params) return false;
            const size_t eq = piece.find('=');
            QueryParam p;
            if (!percent_decode(piece.substr(0, eq), true, &p.key)) return false;
            if (eq != npos && !percent_decode(piece.substr(eq + 1), true, &p.value)) return false;
            out->push_back(std::move(p));
        }
        return true;
    }

}  // namespace mc
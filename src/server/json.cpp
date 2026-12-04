#include "server/json.h"

#include "text/charset.h"

namespace mc {

    void json_escape_append(std::string* out, std::string_view s) {
        static const char* kHex = "0123456789abcdef";
        auto u00 = [&](unsigned v) {
            out->append("\\u00");
            out->push_back(kHex[v >> 4]);
            out->push_back(kHex[v & 0xF]);
        };

        out->push_back('"');
        const auto* p = reinterpret_cast<const unsigned char*>(s.data());
        size_t i = 0;
        while (i < s.size()) {
            const unsigned char c = p[i];
            if (c < 0x80) {
                switch (c) {
                    case '"': out->append("\\\""); break;
                    case '\\': out->append("\\\\"); break;
                    case '\n': out->append("\\n"); break;
                    case '\r': out->append("\\r"); break;
                    case '\t': out->append("\\t"); break;
                    case '\b': out->append("\\b"); break;
                    case '\f': out->append("\\f"); break;
                    case '<': out->append("\\u003c"); break;
                    case '>': out->append("\\u003e"); break;
                    case '&': out->append("\\u0026"); break;
                    default:
                        if (c < 0x20 || c == 0x7F) u00(c);
                        else out->push_back(static_cast<char>(c));
                }
                ++i;
                continue;
            }
            const size_t n = utf8_sequence_length(p + i, s.size() - i);
            if (n == 0) {  // 非法字节
                out->append("\\ufffd");
                ++i;
                continue;
            }
            if (n == 3 && c == 0xE2 && p[i + 1] == 0x80 && (p[i + 2] == 0xA8 || p[i + 2] == 0xA9)) {
                out->append(p[i + 2] == 0xA8 ? "\\u2028" : "\\u2029");
                i += 3;
                continue;
            }
            out->append(s.data() + i, n);
            i += n;
        }
        out->push_back('"');
    }

}  // namespace mc
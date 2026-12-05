#include "search/query.h"

#include <algorithm>
#include <unordered_set>

#include "search/tokenizer.h"

namespace mc {

    ParsedQuery parse_query(std::string_view q) {
        ParsedQuery out;
        std::unordered_set<std::string> seen;

        auto add_term = [&](const std::string& t) {
            if (out.terms.size() < kMaxQueryTerms && seen.insert(t).second) out.terms.push_back(t);
        };
        auto add_phrase = [&](std::string_view text) {
            std::vector<PosToken> toks = tokenize_positions(text);
            if (toks.empty()) return;
            if (toks.size() == 1) {  // 一个词的"短语"就是这个词
                add_term(toks[0].term);
                return;
            }
            if (toks.size() > kMaxPhraseTokens) toks.resize(kMaxPhraseTokens);
            Phrase ph;
            for (const PosToken& t : toks) {
                ph.terms.push_back(t.term);
                ph.offsets.push_back(t.pos - toks[0].pos);
            }
            for (const Phrase& p : out.phrases)
                if (p.terms == ph.terms && p.offsets == ph.offsets) return;  // 重复的短语
            if (out.phrases.size() < kMaxPhrases) out.phrases.push_back(std::move(ph));
        };

        // 按双引号把查询切成"外、内、外、内……"的片段
        size_t pos = 0;
        bool inside = false;
        while (pos <= q.size()) {
            const size_t quote = q.find('"', pos);
            const std::string_view seg = q.substr(pos, quote == std::string_view::npos ? std::string_view::npos : quote - pos);
            if (inside) add_phrase(seg);
            else
                for (const std::string& t : tokenize(seg)) add_term(t);
            if (quote == std::string_view::npos) break;
            inside = !inside;
            pos = quote + 1;
        }
        std::sort(out.terms.begin(), out.terms.end());
        return out;
    }

}  // namespace mc
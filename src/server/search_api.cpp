#include "server/search_api.h"

#include <algorithm>
#include <chrono>
#include <cstdio>

#include "search/snippet.h"
#include "server/json.h"
#include "search/fold.h"

namespace mc {
    namespace {

        bool all_digits(const std::string& s) {
            return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) { return c >= '0' && c <= '9'; });
        }

    }  // namespace

    bool parse_search_params(const HttpRequest& req, const ApiLimits& lim, SearchParams* out, std::string* error) {
        SearchParams p;
        p.k = std::min<size_t>(10, lim.max_k);

        const std::string* q = req.param("q");
        if (!q || q->empty()) {
            *error = "missing query parameter q";
            return false;
        }
        if (q->size() > lim.max_query_bytes) {
            *error = "query too long (max " + std::to_string(lim.max_query_bytes) + " bytes)";
            return false;
        }
        p.q = *q;

        if (const std::string* k = req.param("k")) {
            if (k->size() > 6 || !all_digits(*k)) {
                *error = "k must be a positive integer";
                return false;
            }
            const size_t v = static_cast<size_t>(std::stoul(*k));
            if (v < 1 || v > lim.max_k) {
                *error = "k must be between 1 and " + std::to_string(lim.max_k);
                return false;
            }
            p.k = v;
        }
        if (const std::string* m = req.param("mode")) {
            if (*m == "and") p.mode = QueryMode::kAnd;
            else if (*m == "or") p.mode = QueryMode::kOr;
            else {
                *error = "mode must be 'and' or 'or'";
                return false;
            }
        }
        if (const std::string* s = req.param("snippets")) {
            if (*s == "1") p.snippets = true;
            else if (*s == "0") p.snippets = false;
            else {
                *error = "snippets must be 0 or 1";
                return false;
            }
        }
        if (const std::string* s = req.param("prox")) {
            if (*s == "1")
                p.proximity = true;
            else if (*s == "0")
                p.proximity = false;
            else {
                *error = "prox must be 0 or 1";
                return false;
            }
        }
        if (const std::string* f = req.param("fold")) {
            if (*f == "1")
                p.fold = true;
            else if (*f == "0")
                p.fold = false;
            else {
                *error = "fold must be 0 or 1";
                return false;
            }
        }
        *out = std::move(p);
        return true;
    }

    std::string render_search_json(const Searchable& idx, TextSource* texts, const SearchParams& p, const ApiLimits& lim,
                                   uint64_t* took_us) {
        const auto t0 = std::chrono::steady_clock::now();
        // 折叠要多取一些：前 k 个命中里可能有很多是同一篇文章的副本。只在这些候选里折叠，不保证"整个结果集"里的重复都被找到
        const size_t fetch = p.fold ? std::min<size_t>(p.k * 5, 500) : p.k;
        const SearchResult r = idx.search(p.q, fetch, p.mode, p.proximity);
        const uint64_t took = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
        if (took_us) *took_us = took;

        std::vector<FoldedGroup> groups;
        if (p.fold) {
            groups = fold_near_duplicates(idx, r.hits, p.k, lim.fold_distance);
        } else {
            for (const Hit& h : r.hits) groups.push_back(FoldedGroup{h, 0, {}});
        }
        size_t folded = 0;
        for (const FoldedGroup& g : groups) folded += g.dup_count;

        std::string out;
        out.reserve(256 + groups.size() * 512);
        out += "{\"query\":";
        json_escape_append(&out, p.q);
        out += ",\"mode\":\"";
        out += (p.mode == QueryMode::kAnd) ? "and" : "or";
        out += "\",\"k\":" + std::to_string(p.k);
        out += ",\"total\":" + std::to_string(r.total);
        if (p.fold) out += ",\"folded\":" + std::to_string(folded);
        out += ",\"took_us\":" + std::to_string(took);
        if (r.degraded)
            out += ",\"warning\":\"phrase queries are not supported by this index (rebuild it with mc-index); "
                   "phrases were treated as plain terms\"";
        out += ",\"results\":[";

        int rank = 0;
        for (const FoldedGroup& g : groups) {
            if (rank) out += ',';
            ++rank;
            const DocInfo& d = idx.doc(g.rep.doc);
            char score[32];
            std::snprintf(score, sizeof score, "%.6f", g.rep.score);
            out += "{\"rank\":" + std::to_string(rank) + ",\"doc\":" + std::to_string(g.rep.doc) + ",\"score\":" + score;
            out += ",\"title\":";
            json_escape_append(&out, d.title);
            out += ",\"url\":";
            json_escape_append(&out, d.url);
            if (g.dup_count > 0) {
                out += ",\"duplicates\":" + std::to_string(g.dup_count) + ",\"duplicate_urls\":[";
                for (size_t i = 0; i < g.dup_docs.size(); ++i) {
                    if (i) out += ',';
                    json_escape_append(&out, idx.doc(g.dup_docs[i]).url);
                }
                out += ']';
            }
            if (p.snippets && texts) {
                std::string text;
                if (texts->get(d.url, &text)) {
                    const Snippet s = make_snippet(text, p.q, lim.snippet_bytes);
                    out += ",\"snippet\":[";
                    for (size_t i = 0; i < s.parts.size(); ++i) {
                        if (i) out += ',';
                        out += '[';
                        json_escape_append(&out, s.parts[i].first);
                        out += s.parts[i].second ? ",1]" : ",0]";
                    }
                    out += ']';
                } else {
                    out += ",\"snippet\":null";
                }
            }
            out += '}';
        }
        out += "]}";
        return out;
    }

}  // namespace mc
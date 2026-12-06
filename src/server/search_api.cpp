#include "server/search_api.h"

#include <algorithm>
#include <chrono>
#include <cstdio>

#include "search/snippet.h"
#include "server/json.h"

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
        *out = std::move(p);
        return true;
    }

    std::string render_search_json(const Searchable& idx, TextSource* texts, const SearchParams& p, const ApiLimits& lim,
                                   uint64_t* took_us) {
        const auto t0 = std::chrono::steady_clock::now();
        const SearchResult r = idx.search(p.q, p.k, p.mode, p.proximity);
        const uint64_t took = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
        if (took_us) *took_us = took;

        std::string out;
        out.reserve(256 + r.hits.size() * 512);
        out += "{\"query\":";
        json_escape_append(&out, p.q);
        out += ",\"mode\":\"";
        out += (p.mode == QueryMode::kAnd) ? "and" : "or";
        out += "\",\"k\":" + std::to_string(p.k);
        out += ",\"total\":" + std::to_string(r.total);
        if (r.degraded)
            out += ",\"warning\":\"phrase queries are not supported by this index (rebuild it with mc-index); "
                   "phrases were treated as plain terms\"";
        out += ",\"took_us\":" + std::to_string(took);
        out += ",\"results\":[";

        int rank = 0;
        for (const Hit& h : r.hits) {
            if (rank) out += ',';
            ++rank;
            const DocInfo& d = idx.doc(h.doc);
            char score[32];
            std::snprintf(score, sizeof score, "%.6f", h.score);
            out += "{\"rank\":" + std::to_string(rank) + ",\"doc\":" + std::to_string(h.doc) + ",\"score\":" + score;
            out += ",\"title\":";
            json_escape_append(&out, d.title);
            out += ",\"url\":";
            json_escape_append(&out, d.url);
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
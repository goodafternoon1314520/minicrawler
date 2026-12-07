#pragma once
#include <string>
#include <vector>

#include "search/searchable.h"

class FakeSearchable : public mc::Searchable {
public:
    std::vector<mc::DocInfo> docs;
    std::vector<bool> live;       // 空 = 全部活着
    std::vector<mc::Hit> canned;  // search() 原样返回（total = canned.size()，受 k 限制）

    uint32_t add(const std::string& url, uint64_t simhash, const std::string& title = "") {
        mc::DocInfo d;
        d.url = url;
        d.title = title;
        d.simhash = simhash;
        docs.push_back(d);
        return static_cast<uint32_t>(docs.size() - 1);
    }
    mc::SearchResult search(const std::string&, size_t k, mc::QueryMode, bool) const override {
        mc::SearchResult r;
        r.total = canned.size();
        for (size_t i = 0; i < canned.size() && i < k; ++i) r.hits.push_back(canned[i]);
        return r;
    }
    const mc::DocInfo& doc(uint32_t id) const override { return docs.at(id); }
    size_t num_docs() const override { return docs.size(); }
    size_t num_terms() const override { return 0; }
    bool has_positions() const override { return true; }
    uint32_t doc_slots() const override { return static_cast<uint32_t>(docs.size()); }
    bool is_live(uint32_t id) const override { return id < docs.size() && (live.empty() || live[id]); }
};
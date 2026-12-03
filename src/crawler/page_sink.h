#pragma once

#include <string>
#include <vector>

namespace mc {

    struct PageRecord {
        std::string url;  // 最终 URL（重定向之后）
        int depth = 0;
        int status = 0;
        std::string content_type;
        std::string body;  // 原始字节，不假设是 UTF-8
    };

    class PageSink {
    public:
        virtual ~PageSink() = default;
        virtual bool save(const PageRecord& page, std::string* err) = 0;
    };

// 一份页面送给多个去处（比如同时存原始字节和提取后的文档）。
// 每个都会被调用，即使前面的失败了；有任何一个失败就返回 false，err 是第一个失败的原因。
    class TeeSink : public PageSink {
    public:
        void add(PageSink* s) { sinks_.push_back(s); }
        bool save(const PageRecord& page, std::string* err) override {
            bool ok = true;
            for (PageSink* s : sinks_) {
                std::string e;
                if (!s->save(page, &e)) {
                    if (ok && err) *err = e;
                    ok = false;
                }
            }
            return ok;
        }

    private:
        std::vector<PageSink*> sinks_;
    };

}  // namespace mc
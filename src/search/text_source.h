// 按URL取正文

#pragma once
#include <string>
#include <unordered_map>

namespace mc {

// 索引里不存正文，生成摘要时按 URL 去别处取。不要求线程安全：每个工作线程用自己的实例。
    class TextSource {
    public:
        virtual ~TextSource() = default;
        // 取出这个 URL 对应文档的 UTF-8 正文。找不到或出错返回 false。
        virtual bool get(const std::string& url, std::string* text) = 0;
    };

// 内存里的 URL -> 正文（测试用）
    class MapTextSource : public TextSource {
    public:
        void add(const std::string& url, const std::string& text) { map_[url] = text; }
        bool get(const std::string& url, std::string* text) override {
            auto it = map_.find(url);
            if (it == map_.end()) return false;
            *text = it->second;
            return true;
        }

    private:
        std::unordered_map<std::string, std::string> map_;
    };

// 读取 file:// URL 对应的文件（mc-index --from-dir 建出来的索引就是这种 URL），并且**只允许 root 目录之内**的文件。
// 路径先 canonical（解开 ".." 和符号链接）再判断：索引文件不可信时，不能借它读 /etc/passwd。
    class DirTextSource : public TextSource {
    public:
        explicit DirTextSource(const std::string& root);
        bool get(const std::string& url, std::string* text) override;

    private:
        std::string root_;  // 规范化后的绝对路径；空表示 root 无效，什么都不读
    };

}  // namespace mc
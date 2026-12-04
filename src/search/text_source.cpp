#include "search/text_source.h"

#include <algorithm>
#include <filesystem>
#include <fstream>

#include "text/charset.h"

namespace fs = std::filesystem;

namespace mc {

    DirTextSource::DirTextSource(const std::string& root) {
        std::error_code ec;
        const fs::path p = fs::canonical(root, ec);
        if (!ec && fs::is_directory(p, ec) && !ec) root_ = p.string();
    }

    bool DirTextSource::get(const std::string& url, std::string* text) {
        constexpr uintmax_t kMaxBytes = 4u << 20;
        if (root_.empty() || url.rfind("file://", 0) != 0) return false;

        std::error_code ec;
        const fs::path p = fs::canonical(url.substr(7), ec);
        if (ec) return false;
        const std::string s = p.string();
        // 必须在 root 之内，且在 '/' 处对齐：否则 /data/root2/x 会被 /data/root 的前缀误放行
        if (s.size() <= root_.size() || s.compare(0, root_.size(), root_) != 0 || s[root_.size()] != '/') return false;
        if (!fs::is_regular_file(p, ec) || ec) return false;

        const uintmax_t size = fs::file_size(p, ec);
        if (ec) return false;
        std::ifstream f(p, std::ios::binary);
        if (!f) return false;
        std::string raw(static_cast<size_t>(std::min(size, kMaxBytes)), '\0');
        f.read(&raw[0], static_cast<std::streamsize>(raw.size()));
        raw.resize(static_cast<size_t>(f.gcount()));

        to_utf8(raw, detect_charset("", raw).name, text);  // 目录里的文本可能是 GBK，和网页一样处理
        return true;
    }

}  // namespace mc
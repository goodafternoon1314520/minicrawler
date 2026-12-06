// 周边：语料读取，命令行工具，接口替换

#pragma once
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

#include "text/charset.h"

namespace mc {

    using CorpusCallback = std::function<void(const std::string& url, const std::string& title, const std::string& text)>;

// 读一个 .txt：第一个非空行是标题，其余是正文；GBK 等编码和网页一样转成 UTF-8。URL 是 file:// 加绝对路径。
    inline bool read_txt_file(const std::filesystem::path& p, const CorpusCallback& cb) {
        std::ifstream f(p, std::ios::binary);
        if (!f) return false;
        std::ostringstream ss;
        ss << f.rdbuf();
        const std::string raw = ss.str();
        std::string text;
        to_utf8(raw, detect_charset("", raw).name, &text);

        auto trim = [](const std::string& s) {
            const size_t b = s.find_first_not_of(" \t\r\n");
            if (b == std::string::npos) return std::string();
            return s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
        };
        size_t pos = 0;
        std::string title;
        while (pos < text.size()) {
            const size_t nl = text.find('\n', pos);
            const std::string line = trim(text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
            pos = (nl == std::string::npos) ? text.size() : nl + 1;
            if (!line.empty()) {
                title = line;
                break;
            }
        }
        std::error_code ec;
        cb("file://" + std::filesystem::absolute(p, ec).string(), title, text.substr(pos));
        return true;
    }

// 递归读取目录下所有 .txt，按路径排序（顺序固定：同样的输入得到同样的结果）
    inline bool for_each_txt(const std::string& dir, const CorpusCallback& cb, std::string* err) {
        namespace fs = std::filesystem;
        std::vector<fs::path> files;
        try {
            for (const auto& e : fs::recursive_directory_iterator(dir))
                if (e.is_regular_file() && e.path().extension() == ".txt") files.push_back(e.path());
        } catch (const fs::filesystem_error& e) {
            *err = e.what();
            return false;
        }
        std::sort(files.begin(), files.end());
        for (const fs::path& p : files)
            if (!read_txt_file(p, cb)) *err = "skipped (cannot read): " + p.string();
        return true;
    }

}  // namespace mc
// 用法: mc-extract [--content-type "text/html; charset=gbk"] [文件]    没有文件时读标准输入
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#include "text/document.h"
#include "text/fingerprint.h"

int main(int argc, char** argv) {
    std::string content_type, path;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--content-type" && i + 1 < argc) {
            content_type = argv[++i];
        } else if (path.empty() && (a.empty() || a[0] != '-')) {
            path = a;
        } else {
            std::cerr << "usage: mc-extract [--content-type TYPE] [FILE]\n";
            return 1;
        }
    }

    std::ostringstream ss;
    if (path.empty()) {
        ss << std::cin.rdbuf();
    } else {
        std::ifstream f(path, std::ios::binary);
        if (!f) {
            std::cerr << "cannot open " << path << "\n";
            return 1;
        }
        ss << f.rdbuf();
    }

    const mc::Document d = mc::build_document(content_type, ss.str());
    std::cout << "charset:  " << d.charset << " (" << d.charset_source << ")"
              << (d.charset_supported ? "" : "  [no iconv support: lossy]") << "\n"
              << "title:    " << d.title << "\n"
              << "text:     " << d.text.size() << " bytes" << (d.truncated ? " (truncated)" : "") << "\n"
              << "sha256:   " << mc::to_hex(d.content_hash) << "\n"
              << "simhash:  " << mc::to_hex(mc::u64_be(d.simhash)) << "\n"
              << "----\n"
              << d.text << "\n";
}
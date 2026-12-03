#include "text/document.h"

#include <algorithm>
#include <cctype>

#include "text/charset.h"
#include "text/fingerprint.h"
#include "text/html_text.h"

namespace mc {

    bool looks_like_html(const std::string& content_type) {
        std::string v = content_type;
        std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return v.find("html") != std::string::npos;
    }

    Document build_document(const std::string& content_type, const std::string& body) {
        Document d;
        const CharsetGuess guess = detect_charset(content_type, body);
        d.charset = guess.name;
        d.charset_source = guess.source;

        std::string utf8;
        d.charset_supported = to_utf8(body, guess.name, &utf8);

        ExtractedText ex = extract_text(utf8);
        d.title = std::move(ex.title);
        d.text = std::move(ex.text);
        d.truncated = ex.truncated;
        d.content_hash = sha256_bytes(d.text);
        d.simhash = simhash64(d.text);
        return d;
    }

}  // namespace mc
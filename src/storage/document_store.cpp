#include "storage/document_store.h"

#include <algorithm>
#include <iostream>

#include "text/document.h"
#include "text/fingerprint.h"

namespace mc {
    namespace {

// url 列是 ascii，所以入库前要求 URL 只含可见 ASCII（和 mysql_store.cpp 里的同名辅助函数一致）
        bool storable_url(const std::string& s) {
            if (s.empty() || s.size() > 2048) return false;
            return std::all_of(s.begin(), s.end(), [](unsigned char c) { return c >= 0x21 && c <= 0x7E; });
        }

        const char* kCreateDocuments =
                "CREATE TABLE IF NOT EXISTS documents ("
                "  id           BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,"
                "  url_hash     BINARY(16) NOT NULL,"
                "  url          VARCHAR(2048) CHARACTER SET ascii NOT NULL,"
                "  title        VARCHAR(512) NOT NULL,"
                "  body_text    MEDIUMTEXT NOT NULL,"
                "  charset      VARCHAR(32) CHARACTER SET ascii NOT NULL,"
                "  text_bytes   INT UNSIGNED NOT NULL,"
                "  content_hash BINARY(32) NOT NULL,"
                "  simhash      BINARY(8) NOT NULL,"
                "  fetched_at   TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,"
                "  PRIMARY KEY (id),"
                "  UNIQUE KEY uk_url_hash (url_hash),"
                "  KEY idx_content_hash (content_hash),"
                "  KEY idx_fetched (fetched_at, id)"
                ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4";

    }  // namespace

    bool ensure_document_schema(Db& db, std::string* err) { return db.exec(kCreateDocuments, err); }

    bool MysqlDocumentSink::save(const PageRecord& p, std::string* err) {
        if (p.status != 200 || !looks_like_html(p.content_type)) {
            ++skipped_;
            return true;
        }
        if (!storable_url(p.url)) {
            if (err) *err = "url not storable";
            return false;
        }

        const Document d = build_document(p.content_type, p.body);
        if (!d.charset_supported)
            std::cerr << "[doc] " << p.url << ": no iconv support for " << d.charset << " here, text is lossy\n";

        // text 和 title 是我们自己产出的合法 UTF-8，所以 utf8mb4 列不会拒收
        const bool ok = db_.execute(
                "INSERT INTO documents (url_hash, url, title, body_text, charset, text_bytes, content_hash, simhash) "
                "VALUES (UNHEX(MD5(?)), ?, ?, ?, ?, ?, ?, ?) "
                "ON DUPLICATE KEY UPDATE title = VALUES(title), body_text = VALUES(body_text), "
                "charset = VALUES(charset), text_bytes = VALUES(text_bytes), content_hash = VALUES(content_hash), "
                "simhash = VALUES(simhash), fetched_at = CURRENT_TIMESTAMP",
                {p.url, p.url, d.title, d.text, d.charset, int64_t(d.text.size()), d.content_hash, u64_be(d.simhash)},
                nullptr, err);
        if (ok) ++saved_;
        return ok;
    }

}  // namespace mc
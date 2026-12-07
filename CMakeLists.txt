cmake_minimum_required(VERSION 3.16)
project(minicrawler LANGUAGES CXX)
if (NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
endif()
option(MC_BUILD_TESTS "Build unit and integration tests" ON)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# 现在多线程，ThreadSanitizer用来抓取数据竞争（不能和ASan同时开）
option(MC_TSAN "Build with ThreadSanitizer" OFF)

# 开启警告，并在Debug下启用AddressSanitizer抓内存问题
add_compile_options(-Wall -Wextra -Wpedantic)
if (MC_TSAN)
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=thread)
elseif(CMAKE_BUILD_TYPE STREQUAL "Debug")
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

find_package(Threads REQUIRED)

# 核心库：模块存放，测试和主程序共用
add_library(mc_core
        src/util/url.cpp
        src/net/http_client.cpp
        src/net/http_response.cpp
        src/net/event_loop.cpp
        src/net/async_http.cpp
        src/parser/html_links.cpp
        src/crawler/crawler.cpp
        src/crawler/async_crawler.cpp
        src/crawler/storage_worker.cpp
        src/crawler/robots.cpp
        src/crawler/politeness.cpp
        src/redis/resp.cpp
        src/redis/redis_client.cpp
        src/redis/redis_frontier.cpp
        src/redis/redis_politeness.cpp
        src/text/charset.cpp
        src/text/html_text.cpp
        src/text/fingerprint.cpp
        src/text/document.cpp
        src/search/tokenizer.cpp
        src/search/index.cpp
        src/search/snippet.cpp
        src/search/text_source.cpp
        src/search/query.cpp
        src/search/delete_set.cpp
        src/search/segments.cpp
        src/search/index_dir.cpp
        src/search/fold.cpp
        src/search/simhash_index.cpp
        src/server/url_codec.cpp
        src/server/http_parser.cpp
        src/server/http_reply.cpp
        src/server/json.cpp
        src/server/search_api.cpp
        src/server/search_server.cpp
        src/sync/index_syncer.cpp
)
target_include_directories(mc_core PUBLIC src)
target_link_libraries(mc_core PUBLIC Threads::Threads OpenSSL::SSL OpenSSL::Crypto)

# 存储层：依赖MySQL客户端库
find_package(PkgConfig REQUIRED)
pkg_check_modules(MYSQL REQUIRED IMPORTED_TARGET mysqlclient)

add_library(mc_storage
    src/storage/mysql_db.cpp
    src/storage/mysql_store.cpp
    src/storage/document_store.cpp
    src/storage/mysql_text_source.cpp
    src/storage/mysql_document_source.cpp
)
target_link_libraries(mc_storage PUBLIC mc_core PkgConfig::MYSQL)

add_executable(minicrawler src/main.cpp)
add_executable(mc-extract src/tools/extract.cpp)
add_executable(mc-search src/tools/search_tool.cpp)
add_executable(mc-index src/tools/index_tool.cpp)
add_executable(mc-server src/tools/server_main.cpp)
add_executable(mc-seg src/tools/segments_tool.cpp)
add_executable(mc-indexd src/tools/indexd_main.cpp)
add_executable(mc-dups src/tools/dups_tool.cpp)
target_link_libraries(minicrawler PRIVATE mc_core mc_storage)
target_link_libraries(mc-extract PRIVATE mc_core)
target_link_libraries(mc-search PRIVATE mc_core)
target_link_libraries(mc-index PRIVATE mc_core mc_storage)
target_link_libraries(mc-server PRIVATE mc_core mc_storage)
target_link_libraries(mc-seg PRIVATE mc_core mc_storage)
target_link_libraries(mc-indexd PRIVATE mc_core mc_storage)
target_link_libraries(mc-dups PRIVATE mc_core)

# 测试
if (MC_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

find_package(OpenSSL REQUIRED)
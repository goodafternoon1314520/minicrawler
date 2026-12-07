include(FetchContent)
FetchContent_Declare(googletest URL https://github.com/google/googletest/archive/refs/tags/v1.14.0.zip)
FetchContent_MakeAvailable(googletest)

find_package(Threads REQUIRED)
include(GoogleTest)

foreach(t url_test http_response_test http_client_test html_links_test crawler_test async_crawler_test async_http_test
        redis_client_test redis_store_test resp_test robots_test rate_limiter_test tls_test charset_test
        document_test fingerprint_test html_text_test tokenizer_test index_io_test index_test http_parser_test
        http_reply_test search_api_test search_server_test snippet_test text_source_test url_codec_test index_phrase_test
        query_test delete_set_test index_dir_test fold_test simhash_index_test index_syncer_test)
    add_executable(${t} ${t}.cpp)
    target_link_libraries(${t} PRIVATE mc_core GTest::gtest_main Threads::Threads)
    gtest_discover_tests(${t})
endforeach()

# 需要真实 MySQL 的集成测试（没配置 MC_TEST_DB 时自动跳过）
foreach(t mysql_store_test document_sink_test mysql_source_test)
    add_executable(${t} ${t}.cpp)
    target_link_libraries(${t} PRIVATE mc_storage GTest::gtest_main Threads::Threads)
    gtest_discover_tests(${t})
endforeach()
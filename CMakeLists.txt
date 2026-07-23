cmake_minimum_required(VERSION 3.16)
project(contextcache CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

add_compile_options(-Wall -Wextra -Wpedantic)

add_executable(ctxcache
    src/main.cpp
    src/config.cpp
    src/scanner.cpp
    src/chunker.cpp
    src/jira_parser.cpp
    src/singlestore_client.cpp
    src/index_service.cpp
    src/comment_extractor.cpp
    src/git_indexer.cpp
    src/retriever.cpp
    src/prompt_compiler.cpp
)

target_include_directories(ctxcache PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/third_party
)

target_link_libraries(ctxcache PRIVATE
    mysqlcppconn
    pthread
)

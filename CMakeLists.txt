cmake_minimum_required(VERSION 3.16)
project(contextcache CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

add_compile_options(-Wall -Wextra -Wpedantic)

set(ORT_DIR ${CMAKE_SOURCE_DIR}/third_party/onnxruntime)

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
    src/embedder.cpp
    src/aws_sigv4.cpp
    src/llm_client.cpp
    src/repo_tools.cpp
    src/retriever.cpp
    src/prompt_compiler.cpp
)

target_include_directories(ctxcache PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/third_party
    ${ORT_DIR}/include
)

target_link_directories(ctxcache PRIVATE ${ORT_DIR}/lib)

find_package(CURL REQUIRED)
find_package(OpenSSL REQUIRED)

target_link_libraries(ctxcache PRIVATE
    mysqlcppconn
    onnxruntime
    CURL::libcurl
    OpenSSL::Crypto
    pthread
)

# libonnxruntime.so lives in third_party/onnxruntime/lib — burn that into
# the binary's rpath so users don't have to set LD_LIBRARY_PATH.
set_target_properties(ctxcache PROPERTIES
    BUILD_RPATH "${ORT_DIR}/lib"
    INSTALL_RPATH "${ORT_DIR}/lib"
)

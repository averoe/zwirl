cmake_minimum_required(VERSION 3.24)

project(Zwirl
    VERSION 0.1.0
    DESCRIPTION "Local-first, offline-first ML experiment versioning, checkpointing, and reconstruction platform"
    LANGUAGES C CXX
)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(ZWIRL_BUILD_TESTS "Build Zwirl unit and integration tests" ON)
option(ZWIRL_ENABLE_SANITIZERS "Enable ASan/UBSan where supported" OFF)

# Common compiler warnings as errors (per Zwirl C++ safety rules)
add_library(zwirl_compiler_flags INTERFACE)
if(MSVC)
    target_compile_options(zwirl_compiler_flags INTERFACE
        /W4
        /WX
        /permissive-
        /Zc:__cplusplus
        /utf-8
        /EHsc
    )
    target_compile_definitions(zwirl_compiler_flags INTERFACE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
        _CRT_SECURE_NO_WARNINGS
    )
    if(ZWIRL_ENABLE_SANITIZERS)
        target_compile_options(zwirl_compiler_flags INTERFACE /fsanitize=address)
    endif()
else()
    target_compile_options(zwirl_compiler_flags INTERFACE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
        -Wconversion
        -Wsign-conversion
    )
    if(ZWIRL_ENABLE_SANITIZERS)
        target_compile_options(zwirl_compiler_flags INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(zwirl_compiler_flags INTERFACE -fsanitize=address,undefined)
    endif()
endif()

# Dependencies
find_package(blake3 CONFIG REQUIRED)
find_package(zstd CONFIG REQUIRED)
find_package(SQLite3 REQUIRED)
find_package(efsw CONFIG REQUIRED)
find_package(CLI11 CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(tomlplusplus CONFIG REQUIRED)
find_package(unofficial-tree-sitter CONFIG REQUIRED)

include(FetchContent)
FetchContent_Declare(
    tree_sitter_json
    GIT_REPOSITORY https://github.com/tree-sitter/tree-sitter-json.git
    GIT_TAG v0.24.8
    GIT_SHALLOW TRUE
)
FetchContent_Declare(
    tree_sitter_java
    GIT_REPOSITORY https://github.com/tree-sitter/tree-sitter-java.git
    GIT_TAG v0.23.5
    GIT_SHALLOW TRUE
)
FetchContent_Declare(
    tree_sitter_typescript
    GIT_REPOSITORY https://github.com/tree-sitter/tree-sitter-typescript.git
    GIT_TAG v0.23.2
    GIT_SHALLOW TRUE
)
FetchContent_Declare(
    tree_sitter_python
    GIT_REPOSITORY https://github.com/tree-sitter/tree-sitter-python.git
    GIT_TAG v0.23.6
    GIT_SHALLOW TRUE
)
FetchContent_GetProperties(tree_sitter_json)
if(NOT tree_sitter_json_POPULATED)
    FetchContent_Populate(tree_sitter_json)
endif()
FetchContent_GetProperties(tree_sitter_java)
if(NOT tree_sitter_java_POPULATED)
    FetchContent_Populate(tree_sitter_java)
endif()
FetchContent_GetProperties(tree_sitter_typescript)
if(NOT tree_sitter_typescript_POPULATED)
    FetchContent_Populate(tree_sitter_typescript)
endif()
FetchContent_GetProperties(tree_sitter_python)
if(NOT tree_sitter_python_POPULATED)
    FetchContent_Populate(tree_sitter_python)
endif()

add_library(ts_grammar_json STATIC
    ${tree_sitter_json_SOURCE_DIR}/src/parser.c
)
target_include_directories(ts_grammar_json PUBLIC ${tree_sitter_json_SOURCE_DIR}/src)

add_library(ts_grammar_java STATIC
    ${tree_sitter_java_SOURCE_DIR}/src/parser.c
)
target_include_directories(ts_grammar_java PUBLIC ${tree_sitter_java_SOURCE_DIR}/src)

add_library(ts_grammar_typescript STATIC
    ${tree_sitter_typescript_SOURCE_DIR}/typescript/src/parser.c
    ${tree_sitter_typescript_SOURCE_DIR}/typescript/src/scanner.c
)
target_include_directories(ts_grammar_typescript PUBLIC ${tree_sitter_typescript_SOURCE_DIR}/typescript/src)

add_library(ts_grammar_python STATIC
    ${tree_sitter_python_SOURCE_DIR}/src/parser.c
    ${tree_sitter_python_SOURCE_DIR}/src/scanner.c
)
target_include_directories(ts_grammar_python PUBLIC ${tree_sitter_python_SOURCE_DIR}/src)

# Modules
add_subdirectory(src/core)
add_subdirectory(src/store)
add_subdirectory(src/capture)
add_subdirectory(src/merge)
add_subdirectory(src/agent)
add_subdirectory(src/sync)
add_subdirectory(src/security)
add_subdirectory(src/hub)
add_subdirectory(src/ml)
add_subdirectory(src/cli)

if(ZWIRL_BUILD_TESTS)
    enable_testing()
    find_package(GTest CONFIG REQUIRED)
    add_subdirectory(tests)
endif()

add_library(zwirl_store STATIC
    src/object_store.cpp
    src/meta_db.cpp
    src/chunker.cpp
)

target_include_directories(zwirl_store
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(zwirl_store
    PUBLIC
        zwirl_core
        zwirl_compiler_flags
        $<IF:$<TARGET_EXISTS:zstd::libzstd_shared>,zstd::libzstd_shared,zstd::libzstd_static>
        SQLite3::SQLite3
        nlohmann_json::nlohmann_json
)

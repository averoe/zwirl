add_library(zwirl_core STATIC
    src/ids.cpp
    src/hash.cpp
    src/types.cpp
    src/snapshot.cpp
)

target_include_directories(zwirl_core
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(zwirl_core
    PUBLIC
        zwirl_compiler_flags
        BLAKE3::blake3
        nlohmann_json::nlohmann_json
)

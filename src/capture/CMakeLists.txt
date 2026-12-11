add_library(zwirl_capture STATIC
    src/ignore.cpp
    src/watcher.cpp
    src/secret_scan.cpp
    src/hooks.cpp
)

target_include_directories(zwirl_capture
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(zwirl_capture
    PUBLIC
        zwirl_core
        zwirl_compiler_flags
        efsw::efsw
        spdlog::spdlog
        tomlplusplus::tomlplusplus
)

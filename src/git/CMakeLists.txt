add_library(zwirl_git STATIC
    src/git_bridge.cpp
    src/git_host.cpp
)

target_include_directories(zwirl_git
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(zwirl_git
    PUBLIC
        zwirl_core
        zwirl_agent
        zwirl_compiler_flags
)

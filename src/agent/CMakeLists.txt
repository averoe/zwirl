add_library(zwirl_agent STATIC
    src/workspace_agent.cpp
    src/ipc.cpp
)

target_include_directories(zwirl_agent
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(zwirl_agent
    PUBLIC
        zwirl_core
        zwirl_store
        zwirl_capture
        zwirl_compiler_flags
        tomlplusplus::tomlplusplus
        nlohmann_json::nlohmann_json
        spdlog::spdlog
)

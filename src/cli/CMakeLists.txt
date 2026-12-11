add_executable(zwirl_cli
    src/main.cpp
)

set_target_properties(zwirl_cli PROPERTIES OUTPUT_NAME "zwirl")

target_link_libraries(zwirl_cli
    PRIVATE
        zwirl_agent
        zwirl_sync
        zwirl_git
        zwirl_compiler_flags
        CLI11::CLI11
        nlohmann_json::nlohmann_json
        spdlog::spdlog
)

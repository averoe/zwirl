add_library(zwirl_hub_lib STATIC
    src/hub_server.cpp
)

target_include_directories(zwirl_hub_lib
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(zwirl_hub_lib
    PUBLIC
        zwirl_core
        zwirl_sync
        zwirl_security
        zwirl_compiler_flags
        nlohmann_json::nlohmann_json
        spdlog::spdlog
)

if(WIN32)
    target_link_libraries(zwirl_hub_lib PUBLIC ws2_32)
endif()

add_executable(zwirl_hub
    src/main.cpp
)

set_target_properties(zwirl_hub PROPERTIES OUTPUT_NAME "zwirl-hub")

target_link_libraries(zwirl_hub
    PRIVATE
        zwirl_hub_lib
        CLI11::CLI11
)

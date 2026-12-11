add_library(zwirl_sync STATIC
    src/hub.cpp
    src/http_hub.cpp
    src/sync_engine.cpp
    src/collaboration.cpp
)

target_include_directories(zwirl_sync
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(zwirl_sync
    PUBLIC
        zwirl_core
        zwirl_store
        zwirl_capture
        zwirl_merge
        zwirl_agent
        zwirl_compiler_flags
        SQLite3::SQLite3
        nlohmann_json::nlohmann_json
)

if(WIN32)
    target_link_libraries(zwirl_sync PUBLIC ws2_32)
endif()

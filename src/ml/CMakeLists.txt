add_library(zwirl_ml STATIC
    src/run_manager.cpp
    src/metric_store.cpp
    src/checkpoint.cpp
    src/results_table.cpp
    src/artifacts.cpp
    src/reconstruct.cpp
    src/job_queue.cpp
    src/data_table.cpp
    src/alerts.cpp
    src/diagnostics.cpp
    src/registry.cpp
    src/regression_gate.cpp
    src/sweep.cpp
    src/importers.cpp
    src/health_bundle.cpp
    src/distributed.cpp
    src/telemetry.cpp
    src/tui.cpp
)

target_include_directories(zwirl_ml
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(zwirl_ml
    PUBLIC
        zwirl_core
        zwirl_store
        zwirl_agent
        zwirl_compiler_flags
        SQLite3::SQLite3
        nlohmann_json::nlohmann_json
        spdlog::spdlog
)

if (WIN32)
    target_link_libraries(zwirl_ml PRIVATE ws2_32 winhttp)
endif()

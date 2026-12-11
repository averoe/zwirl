add_library(zwirl_security STATIC
    src/rbac.cpp
)

target_include_directories(zwirl_security
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(zwirl_security
    PUBLIC
        zwirl_core
        zwirl_compiler_flags
        nlohmann_json::nlohmann_json
)

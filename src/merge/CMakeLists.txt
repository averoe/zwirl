add_library(zwirl_merge STATIC
    src/merge.cpp
    src/structural_merge.cpp
)

target_include_directories(zwirl_merge
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(zwirl_merge
    PUBLIC
        zwirl_core
        zwirl_store
        zwirl_compiler_flags
    PRIVATE
        unofficial::tree-sitter::tree-sitter
        ts_grammar_json
        ts_grammar_java
        ts_grammar_typescript
        ts_grammar_python
)

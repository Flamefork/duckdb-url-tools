# This file is included by DuckDB's build system. It specifies which extension to load

# Extension from this repo
# LINKED_LIBS links the duckdb::cxx wrapper into the Wasm side module. DuckDB builds that module with a
# separate emcc call over the extension's static archive that takes only LINKED_LIBS, not the
# target_link_libraries in CMakeLists.txt; without it the wrapper's symbols stay unresolved imports and
# the module fails on LOAD. Every other build ignores LINKED_LIBS.
duckdb_extension_load(url_tools
    SOURCE_DIR ${CMAKE_CURRENT_LIST_DIR}
    LOAD_TESTS
    LINKED_LIBS "$<TARGET_FILE:duckdb_cpp_api_loadable>"
)
# Since DuckDB 2.0 building an extension no longer links it into the shell and unittest; without this
# the shell has no url_tools and the tests load the loadable build instead of the linked one.
duckdb_extension_statically_link(url_tools)

# Any extra extensions that should be built
duckdb_extension_load(json)
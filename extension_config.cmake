# This file is included by DuckDB's build system. It specifies which extension to load

# Extension from this repo
duckdb_extension_load(url_tools
    SOURCE_DIR ${CMAKE_CURRENT_LIST_DIR}
    LOAD_TESTS
)
# Since DuckDB 2.0 building an extension no longer links it into the shell and unittest; without this
# the shell has no url_tools and the tests load the loadable build instead of the linked one.
duckdb_extension_statically_link(url_tools)

# Any extra extensions that should be built
duckdb_extension_load(json)
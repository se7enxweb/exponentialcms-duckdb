# This file is included by the build system of DuckDB. It names the extensions to build.

duckdb_extension_load(exponentialcms
    SOURCE_DIR ${CMAKE_CURRENT_LIST_DIR}
    LOAD_TESTS
)

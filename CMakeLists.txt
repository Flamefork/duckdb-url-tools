cmake_minimum_required(VERSION 3.5)

# Set extension name here
set(TARGET_NAME url_tools)

set(EXTENSION_NAME ${TARGET_NAME}_extension)
set(LOADABLE_EXTENSION_NAME ${TARGET_NAME}_loadable_extension)

project(${TARGET_NAME})

set(CMAKE_CXX_STANDARD
    "17"
    CACHE STRING "C++ standard to enforce")
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Vendored code lives in third_party/ so the format/tidy gates (scoped to src/
# and test/) never touch it.
include_directories(src/include third_party third_party/ada third_party/psl)

# No source reads EXT_VERSION_URL_TOOLS: the extension version reaches DuckDB
# through the generated descriptor and the file footer. Without this DuckDB
# defines it for every source, so each new commit hash would recompile ada as
# well.
set_extension_version_sources(${TARGET_NAME})

set(EXTENSION_SOURCES third_party/ada/ada.cpp third_party/psl/psl_rules.cpp
                      src/psl_index.cpp src/url_tools_extension.cpp)

# DuckDB adds tools/cpp, which defines the duckdb::cxx targets, only when it
# builds its main library or uses a prebuilt one; an extension-only build (the
# Wasm ones) has to add it itself.
if(NOT BUILD_MAIN_DUCKDB_LIBRARY
   AND NOT PREBUILT_BINARY
   AND NOT TARGET duckdb_cpp_api)
  add_subdirectory(${CMAKE_SOURCE_DIR}/tools/cpp ${CMAKE_BINARY_DIR}/tools/cpp)
endif()

# The extension reaches DuckDB only through the C extension API v2, by way of
# its C++ wrapper duckdb::cxx. v2 is unstable until DuckDB declares it stable,
# so the build is pinned to the exact DuckDB version it is built against (ABI
# C_STRUCT_UNSTABLE in the footer).
build_static_extension_capi_unstable(${TARGET_NAME} ${EXTENSION_SOURCES})
build_loadable_extension_capi_unstable(${TARGET_NAME} ${EXTENSION_SOURCES})

# The loadable build calls DuckDB through the function table its entrypoint
# receives.
target_compile_definitions(${LOADABLE_EXTENSION_NAME}
                           PRIVATE DUCKDB_CPP_API_LOADABLE)
target_link_libraries(${EXTENSION_NAME} duckdb_cpp_api)
target_link_libraries(${LOADABLE_EXTENSION_NAME} duckdb_cpp_api_loadable)

# The Wasm side module takes the wrapper's visibility, which tools/cpp sets to
# hidden. A C++ symbol defined in both — the duckdb::cxx exception destructor,
# an inline weak definition — otherwise comes hidden from the wrapper's objects
# and default from ours, and the linker resolves the two kinds of reference to
# different table slots: the wrapper hands __cxa_throw a slot holding a function
# of another signature, and ending the catch of any duckdb::cxx exception traps
# with "function signature mismatch" (an unresolved placeholder, which must
# defer the bind to EXECUTE, did). A native build resolves the weak definition
# to one symbol either way, so it keeps the default.
if(EMSCRIPTEN)
  foreach(property CXX_VISIBILITY_PRESET VISIBILITY_INLINES_HIDDEN)
    get_target_property(value duckdb_cpp_api_loadable ${property})
    set_target_properties(${LOADABLE_EXTENSION_NAME} PROPERTIES ${property}
                                                                ${value})
  endforeach()
endif()

# ada-url requires C++20.
target_compile_features(${EXTENSION_NAME} PRIVATE cxx_std_20)
target_compile_features(${LOADABLE_EXTENSION_NAME} PRIVATE cxx_std_20)

install(
  TARGETS ${EXTENSION_NAME}
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")

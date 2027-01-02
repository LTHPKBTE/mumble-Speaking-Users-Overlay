# Mumble Speaking Users Overlay Plugin
# ============================================
# Overlay window showing currently speaking Mumble users.
#
# Dependencies (git submodules):
#   3rdparty/cimgui   -- Dear ImGui C binding
#   3rdparty/glfw     -- GLFW library
#   3rdparty/freetype -- FreeType font rasterizer (built as a static library)

cmake_minimum_required(VERSION 3.16)

project(SpeakingUsersOverlay
    VERSION "0.2.1"
    DESCRIPTION "Mumble plugin: overlay window showing currently speaking users"
    LANGUAGES C CXX
)

include(CTest)

if(MSVC)
    # Source files contain UTF-8 string literals without a BOM. Without this,
    # MSVC interprets them using the system code page and can fail on CJK text.
    add_compile_options(/utf-8)
endif()

# ============================================================
# Options
# ============================================================
option(OVERLAY_BUILD_STANDALONE "Standalone test mode (no Mumble required)" OFF)

# ============================================================
# Path constants
# ============================================================
set(CIMGUI_ROOT   "${CMAKE_SOURCE_DIR}/3rdparty/cimgui")
set(IMGUI_ROOT    "${CIMGUI_ROOT}/imgui")
set(IMGUI_BACKEND "${IMGUI_ROOT}/backends")
set(GLFW_ROOT     "${CMAKE_SOURCE_DIR}/3rdparty/glfw")
set(FREETYPE_ROOT "${CMAKE_SOURCE_DIR}/3rdparty/freetype")

# ============================================================
# FreeType (static, no external codec or shaping dependencies)
# ============================================================
if(NOT EXISTS "${FREETYPE_ROOT}/CMakeLists.txt")
    message(FATAL_ERROR "FreeType not found. Ensure 3rdparty/freetype submodule is initialised.")
endif()

# Keep this dependency private to the build: the plugin ships no FreeType DLL.
set(BUILD_SHARED_LIBS OFF)
set(FT_DISABLE_ZLIB    ON  CACHE BOOL "" FORCE)
set(FT_DISABLE_BZIP2   ON  CACHE BOOL "" FORCE)
set(FT_DISABLE_PNG     ON  CACHE BOOL "" FORCE)
set(FT_DISABLE_HARFBUZZ ON CACHE BOOL "" FORCE)
set(FT_DISABLE_BROTLI  ON  CACHE BOOL "" FORCE)
set(FT_ENABLE_ERROR_STRINGS OFF CACHE BOOL "" FORCE)
set(SKIP_INSTALL_ALL   ON  CACHE BOOL "" FORCE)
add_subdirectory(${FREETYPE_ROOT} EXCLUDE_FROM_ALL)

# ============================================================
# GLFW
# ============================================================
if(EXISTS "${GLFW_ROOT}/CMakeLists.txt")
    message(STATUS "Using local GLFW subdirectory: ${GLFW_ROOT}")
    set(GLFW_BUILD_DOCS     OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_TESTS    OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    add_subdirectory(${GLFW_ROOT} EXCLUDE_FROM_ALL)
    set(GLFW_LIBRARIES glfw)
    set(GLFW_INCLUDE_DIR  "${GLFW_ROOT}/include")
else()
    find_package(glfw3 REQUIRED)
    set(GLFW_LIBRARIES    glfw)
    set(GLFW_INCLUDE_DIR  "${glfw3_INCLUDE_DIRS}")
endif()

# ============================================================
# cimgui static library (compiled as C++)
# ============================================================
if(NOT EXISTS "${CIMGUI_ROOT}/cimgui.h")
    message(FATAL_ERROR "cimgui not found. Ensure 3rdparty/cimgui submodule is initialised.")
endif()

# ImGui core sources
set(IMGUI_CORE
    ${IMGUI_ROOT}/imgui.cpp
    ${IMGUI_ROOT}/imgui_draw.cpp
    ${IMGUI_ROOT}/imgui_widgets.cpp
    ${IMGUI_ROOT}/imgui_tables.cpp
    ${IMGUI_ROOT}/imgui_demo.cpp
)

# cimgui C binding (without cimgui_impl.cpp -- redeclares backend functions)
set(CIMGUI_BINDING
    ${CIMGUI_ROOT}/cimgui.cpp
)

# Backend implementations (C++)
# imgui_impl_glfw.cpp is wrapped via imgui_impl_glfw_overlay.cpp to deduplicate
# redundant glfwSetWindowAttrib() calls (e.g. MOUSE_PASSTHROUGH during redraws).
set(CIMGUI_BACKENDS
    ${CMAKE_SOURCE_DIR}/src/imgui_impl_glfw_overlay.cpp
    ${CMAKE_SOURCE_DIR}/src/glfw_attrib_wrapper.cpp
    ${IMGUI_BACKEND}/imgui_impl_opengl3.cpp
    ${IMGUI_ROOT}/misc/freetype/imgui_freetype.cpp
)

add_library(cimgui STATIC
    ${IMGUI_CORE}
    ${CIMGUI_BINDING}
    ${CIMGUI_BACKENDS}
)

target_include_directories(cimgui PUBLIC
    "${CIMGUI_ROOT}"
    "${IMGUI_ROOT}"
    "${IMGUI_BACKEND}"
    "${GLFW_INCLUDE_DIR}"
)
# Wrapper files in src/ need glfw_attrib_wrapper.h
target_include_directories(cimgui PRIVATE
    "${CMAKE_SOURCE_DIR}/src"
)

target_link_libraries(cimgui PUBLIC
    ${GLFW_LIBRARIES}
    freetype
)

target_compile_definitions(cimgui PUBLIC
    CIMGUI_USE_GLFW
    CIMGUI_USE_OPENGL3
    IMGUI_ENABLE_FREETYPE
    # cimgui's generated binding exposes the stb loader symbol unconditionally.
    # ImGui explicitly supports compiling both; FreeType remains the default.
    IMGUI_ENABLE_STB_TRUETYPE
    IMGUI_DISABLE_DEMO_WINDOWS
)

# Required for linking cimgui into a shared library (Linux)
set_target_properties(cimgui PROPERTIES POSITION_INDEPENDENT_CODE ON)

target_link_libraries(cimgui PUBLIC opengl32)
target_compile_definitions(cimgui PRIVATE
    _CRT_SECURE_NO_WARNINGS
)

target_compile_features(cimgui PUBLIC cxx_std_11)

# ============================================================
# Plugin shared library (compiled as C++ for MumblePlugin.h compatibility)
# ============================================================
add_library(plugin SHARED
    src/plugin.c
    src/speaking_users.c
    src/display_order.c
    src/inspect_hold.c
    src/overlay_window.c
    src/render_thread.c
    src/monotonic_clock.c
)

# Force C++ compilation (MumblePlugin.h requires C++)
set_source_files_properties(
    src/plugin.c
    src/speaking_users.c
    src/display_order.c
    src/inspect_hold.c
    src/overlay_window.c
    src/render_thread.c
    src/monotonic_clock.c
    PROPERTIES LANGUAGE CXX
)

target_include_directories(plugin PRIVATE
    "${CMAKE_SOURCE_DIR}/include"
    "${CMAKE_SOURCE_DIR}/src"
    "${GLFW_INCLUDE_DIR}"
)
target_include_directories(plugin SYSTEM PRIVATE
    "${CIMGUI_ROOT}"
    "${IMGUI_ROOT}"
)

target_link_libraries(plugin PRIVATE
    cimgui
    ${GLFW_LIBRARIES}
)

# Compiler flags (MSVC)
target_compile_definitions(plugin PRIVATE _CRT_SECURE_NO_WARNINGS)
target_compile_options(plugin PRIVATE /W3)

# Output basename (no lib prefix)
set_target_properties(plugin PROPERTIES PREFIX "")

# ============================================================
# Install rules
# ============================================================
install(TARGETS plugin
    LIBRARY DESTINATION .
    RUNTIME DESTINATION .
)

# ============================================================
# Standalone test executable
# ============================================================
if(OVERLAY_BUILD_STANDALONE)
    add_executable(overlay_test
        test/test_standalone.c
        src/overlay_window.c
        src/render_thread.c
        src/speaking_users.c
        src/display_order.c
        src/inspect_hold.c
        src/monotonic_clock.c
    )
    set_source_files_properties(
        test/test_standalone.c
        src/overlay_window.c
        src/render_thread.c
        src/speaking_users.c
        src/display_order.c
        src/inspect_hold.c
        src/monotonic_clock.c
        PROPERTIES LANGUAGE CXX
    )
    target_include_directories(overlay_test PRIVATE
        "${CMAKE_SOURCE_DIR}/include"
        "${CMAKE_SOURCE_DIR}/src"
        "${GLFW_INCLUDE_DIR}"
    )
    target_include_directories(overlay_test SYSTEM PRIVATE
        "${CIMGUI_ROOT}"
        "${IMGUI_ROOT}"
    )
    target_link_libraries(overlay_test PRIVATE
        cimgui
        ${GLFW_LIBRARIES}
    )
    target_compile_definitions(overlay_test PRIVATE OVERLAY_STANDALONE_TEST)
    target_compile_definitions(overlay_test PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

# ============================================================
# Deterministic unit tests (no window, no Mumble, no real-time waits)
# ============================================================
if(BUILD_TESTING)
    add_executable(speaking_users_test
        test/test_speaking_users.c
        src/speaking_users.c
    )
    set_source_files_properties(
        test/test_speaking_users.c
        src/speaking_users.c
        PROPERTIES LANGUAGE CXX
    )
    target_include_directories(speaking_users_test PRIVATE "${CMAKE_SOURCE_DIR}/src")
    target_compile_definitions(speaking_users_test PRIVATE _CRT_SECURE_NO_WARNINGS)
    add_test(NAME speaking_users COMMAND speaking_users_test)

    add_executable(display_order_test
        test/test_display_order.c
        src/display_order.c
    )
    set_source_files_properties(
        test/test_display_order.c
        src/display_order.c
        PROPERTIES LANGUAGE CXX
    )
    target_include_directories(display_order_test PRIVATE "${CMAKE_SOURCE_DIR}/src")
    add_test(NAME display_order COMMAND display_order_test)

    add_executable(inspect_hold_test
        test/test_inspect_hold.c
        src/inspect_hold.c
    )
    set_source_files_properties(
        test/test_inspect_hold.c
        src/inspect_hold.c
        PROPERTIES LANGUAGE CXX
    )
    target_include_directories(inspect_hold_test PRIVATE "${CMAKE_SOURCE_DIR}/src")
    add_test(NAME inspect_hold COMMAND inspect_hold_test)
endif()

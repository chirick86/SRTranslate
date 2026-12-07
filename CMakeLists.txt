cmake_minimum_required(VERSION 3.20)

# The project's identity (exe name, window icon, and -- via build.cmd/quick-build.cmd --
# the output folder name) is derived from whichever single .cpp file lives directly in src/,
# rather than hardcoded here. This is what makes "copy the template, rename src/template.cpp to
# src/MyTool.cpp" the entire recipe for starting a new project off the template -- no
# edits to this file or the build scripts needed. Pass -DC_FORMS_PROJECT_NAME=<name> explicitly
# to override (e.g. if src/ ever legitimately needs more than one .cpp for a single project).
if(NOT DEFINED C_FORMS_PROJECT_NAME)
    file(GLOB C_FORMS_SRC_CANDIDATES "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
    list(LENGTH C_FORMS_SRC_CANDIDATES C_FORMS_SRC_COUNT)
    if(NOT C_FORMS_SRC_COUNT EQUAL 1)
        message(FATAL_ERROR "Expected exactly one .cpp file in src/ to auto-detect the project "
            "name from, found ${C_FORMS_SRC_COUNT}: ${C_FORMS_SRC_CANDIDATES}. Keep only the "
            "active project's source file there, or pass -DC_FORMS_PROJECT_NAME=<name> to "
            "disambiguate.")
    endif()
    list(GET C_FORMS_SRC_CANDIDATES 0 C_FORMS_MAIN_SOURCE)
    get_filename_component(C_FORMS_PROJECT_NAME "${C_FORMS_MAIN_SOURCE}" NAME_WE)
else()
    set(C_FORMS_MAIN_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/src/${C_FORMS_PROJECT_NAME}.cpp")
endif()

project(${C_FORMS_PROJECT_NAME} LANGUAGES CXX)

if(WIN32)
    enable_language(RC)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(C_FORMS_STATIC "Link wxWidgets and the MSVC runtime statically" OFF)

if(C_FORMS_STATIC)
    set(wxWidgets_USE_STATIC ON)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

find_package(wxWidgets REQUIRED COMPONENTS core base adv)
include(${wxWidgets_USE_FILE})

# Pin the exe's output location to builds/<name>/ directly -- no Release/ subfolder -- regardless
# of where the CMake/MSBuild build tree itself lives (CMAKE_BINARY_DIR / the -B path). This is
# what lets the build scripts point -B at a separate scratch folder (keeping .sln/.vcxproj/
# CMakeFiles/x64/ out of the way) while builds/<name>/ ends up containing only the portable
# output (exe + resources/), flat, nothing else -- and every project's portable output lives
# together under one builds/ folder instead of cluttering the repo root. Multi-config generators
# (Visual Studio) append the per-config subdirectory (Release/Debug) on top of the plain variable,
# but not on top of the per-config CMAKE_RUNTIME_OUTPUT_DIRECTORY_<CONFIG> variant set here --
# that's what suppresses the Release/ subfolder specifically for the config the portable build
# actually uses.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_SOURCE_DIR}/builds/${C_FORMS_PROJECT_NAME}")

# icons/<project name>.ico -- e.g. icons/template.ico for src/template.cpp, icons/MyTool.ico for
# a project named src/MyTool.cpp. Bring your own .ico under that name when starting a new
# project. When it's missing, build without a window icon instead of failing the whole build --
# an empty .rc still compiles fine (just contributes no resources), and the app's own
# SetIcon(wxICON(IDI_APPICON)) call already tolerates a missing icon resource at runtime (falls
# back to Windows' default icon), so there's nothing else that needs to know the icon is absent.
set(C_FORMS_ICON_PATH "${CMAKE_SOURCE_DIR}/icons/${C_FORMS_PROJECT_NAME}.ico")
if(EXISTS "${C_FORMS_ICON_PATH}")
    configure_file(src/app.rc.in ${CMAKE_BINARY_DIR}/app.rc @ONLY)
else()
    message(WARNING "icons/${C_FORMS_PROJECT_NAME}.ico not found -- building without a window icon.")
    file(WRITE ${CMAKE_BINARY_DIR}/app.rc "")
endif()

add_executable(${C_FORMS_PROJECT_NAME} WIN32
    ${C_FORMS_MAIN_SOURCE}
    ${CMAKE_BINARY_DIR}/app.rc
)

target_link_libraries(${C_FORMS_PROJECT_NAME} PRIVATE ${wxWidgets_LIBRARIES})
target_compile_definitions(${C_FORMS_PROJECT_NAME} PRIVATE C_FORMS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")

if(MSVC)
    target_compile_options(${C_FORMS_PROJECT_NAME} PRIVATE /W4 /utf-8)
else()
    target_compile_options(${C_FORMS_PROJECT_NAME} PRIVATE -Wall -Wextra -Wpedantic)
endif()

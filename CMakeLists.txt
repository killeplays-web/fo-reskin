cmake_minimum_required(VERSION 3.21)

if (NOT DEFINED VCPKG_ROOT AND DEFINED ENV{VCPKG_ROOT})
    set(VCPKG_ROOT "$ENV{VCPKG_ROOT}")
endif()
if (DEFINED VCPKG_ROOT)
    set(CMAKE_TOOLCHAIN_FILE "${VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake" CACHE STRING "" FORCE)
    set(VCPKG_TARGET_TRIPLET "x64-windows-static-md" CACHE STRING "" FORCE)
endif()

project(REW_UniversalWeaponSkinRandomizer VERSION 3.2.3 LANGUAGES CXX)

if (PROJECT_SOURCE_DIR STREQUAL PROJECT_BINARY_DIR)
    message(FATAL_ERROR "In-source builds are not supported.")
endif()

set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL" CACHE STRING "" FORCE)
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_DEBUG OFF)

# CommonLibF4RD may be present as a real Git submodule, but .gitmodules alone
# is not enough when this project was copied from a ZIP into a new repository.
# Keep the dependency in the build tree as a fallback so `cmake --preset ...`
# can configure without a separate manual bootstrap step.
set(COMMONLIBF4RD_SOURCE_DIR
    "${CMAKE_CURRENT_SOURCE_DIR}/external/CommonLibF4RD")
set(COMMONLIBF4RD_CMAKELISTS
    "${COMMONLIBF4RD_SOURCE_DIR}/CommonLibF4/CMakeLists.txt")

if (NOT EXISTS "${COMMONLIBF4RD_CMAKELISTS}")
    find_package(Git REQUIRED)
    set(COMMONLIBF4RD_SOURCE_DIR
        "${CMAKE_BINARY_DIR}/_deps/CommonLibF4RD-src")
    set(COMMONLIBF4RD_CMAKELISTS
        "${COMMONLIBF4RD_SOURCE_DIR}/CommonLibF4/CMakeLists.txt")

    if (NOT EXISTS "${COMMONLIBF4RD_CMAKELISTS}")
        # Pinned: the plugin relies on this exact revision's class layouts.
        set(COMMONLIBF4RD_COMMIT "b092bcc70f690b2c51b980c0b251fa56bf2d3460")
        message(STATUS "Downloading CommonLibF4RD ${COMMONLIBF4RD_COMMIT}...")
        file(MAKE_DIRECTORY "${COMMONLIBF4RD_SOURCE_DIR}")
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" init -q
            WORKING_DIRECTORY "${COMMONLIBF4RD_SOURCE_DIR}"
        )
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" fetch --depth 1
                    https://github.com/Zzyxz/CommonLibF4RD.git
                    "${COMMONLIBF4RD_COMMIT}"
            WORKING_DIRECTORY "${COMMONLIBF4RD_SOURCE_DIR}"
            RESULT_VARIABLE COMMONLIBF4RD_CLONE_RESULT
            COMMAND_ECHO STDOUT
        )
        if (COMMONLIBF4RD_CLONE_RESULT EQUAL 0)
            execute_process(
                COMMAND "${GIT_EXECUTABLE}" checkout -q FETCH_HEAD
                WORKING_DIRECTORY "${COMMONLIBF4RD_SOURCE_DIR}"
                RESULT_VARIABLE COMMONLIBF4RD_CLONE_RESULT
            )
        endif()
        if (NOT COMMONLIBF4RD_CLONE_RESULT EQUAL 0 OR
            NOT EXISTS "${COMMONLIBF4RD_CMAKELISTS}")
            message(FATAL_ERROR
                "Could not obtain CommonLibF4RD. Ensure Git and network access are available, "
                "or initialize the submodule with: git submodule update --init --recursive")
        endif()
    endif()
endif()

add_subdirectory("${COMMONLIBF4RD_SOURCE_DIR}/CommonLibF4" CommonLibF4)
find_package(fmt REQUIRED CONFIG)
find_package(spdlog REQUIRED CONFIG)

add_library(${PROJECT_NAME} SHARED
    src/main.cpp
    src/Plugin.cpp
    src/SkinRandomizer.cpp
)

target_compile_features(${PROJECT_NAME} PRIVATE cxx_std_20)
target_compile_definitions(${PROJECT_NAME} PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(${PROJECT_NAME} PRIVATE src)
target_link_libraries(${PROJECT_NAME} PRIVATE CommonLibF4::CommonLibF4 fmt::fmt spdlog::spdlog)
target_precompile_headers(${PROJECT_NAME} PRIVATE src/PCH.h)

if (MSVC)
    target_compile_options(${PROJECT_NAME} PRIVATE /MP /sdl /utf-8 /Zi /permissive- /Zc:preprocessor /EHsc /W4 /WX-)
endif()

set(PLUGIN_OUTPUT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/build/output")

set_target_properties(${PROJECT_NAME} PROPERTIES
    OUTPUT_NAME "REW_UniversalWeaponSkinRandomizer"
    RUNTIME_OUTPUT_DIRECTORY "${PLUGIN_OUTPUT_DIR}"
    LIBRARY_OUTPUT_DIRECTORY "${PLUGIN_OUTPUT_DIR}"
)

# Visual Studio is a multi-configuration generator. Without per-configuration
# output properties, CMake appends a subdirectory such as /Release, while the
# GitHub Actions artifact step expects the DLL directly under build/output.
# Pin each configuration to the same stable output directory.
foreach(config IN ITEMS DEBUG RELEASE RELWITHDEBINFO MINSIZEREL)
    set_target_properties(${PROJECT_NAME} PROPERTIES
        "RUNTIME_OUTPUT_DIRECTORY_${config}" "${PLUGIN_OUTPUT_DIR}"
        "LIBRARY_OUTPUT_DIRECTORY_${config}" "${PLUGIN_OUTPUT_DIR}"
    )
endforeach()

add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/config/REW_UniversalWeaponSkinRandomizer.ini"
        "$<TARGET_FILE_DIR:${PROJECT_NAME}>/REW_UniversalWeaponSkinRandomizer.ini"
)

option(COPY_BUILD "Copy the built DLL to Fallout 4's F4SE plugin folder." OFF)
if (COPY_BUILD)
    if (NOT DEFINED Fallout4Path AND DEFINED ENV{Fallout4Path})
        set(Fallout4Path "$ENV{Fallout4Path}")
    endif()
    if (DEFINED Fallout4Path)
        add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory "${Fallout4Path}/Data/F4SE/Plugins"
            COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:${PROJECT_NAME}>" "${Fallout4Path}/Data/F4SE/Plugins/"
        )
    else()
        message(WARNING "COPY_BUILD is ON, but Fallout4Path is not set. The DLL will remain in build/output.")
    endif()
endif()

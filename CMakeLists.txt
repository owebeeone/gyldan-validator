cmake_minimum_required(VERSION 3.25)
project(gyldan-validator VERSION 0.1.0 LANGUAGES C CXX)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
include(FetchContent)

option(GYLDAN_VALIDATOR_BUILD_TESTS "Build validator conformance tests" ${PROJECT_IS_TOP_LEVEL})
option(GYLDAN_VALIDATOR_INSTALL "Install the C++ validator package" ${PROJECT_IS_TOP_LEVEL})
option(GYLDAN_VALIDATOR_PYTHON_PACKAGE "Install rule primitives inside the Python package" OFF)
option(GYLDAN_VALIDATOR_SANITIZE "Instrument validator C++ code and conformance tests" OFF)
option(GYLDAN_VALIDATOR_STATIC "Embed validator and its private dependencies in a static library" OFF)

function(validator_dependencies)
    set(CMAKE_POLICY_VERSION_MINIMUM 3.13)
    set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
    set(BUILD_SHARED_LIBS OFF)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
    set(CMAKE_C_VISIBILITY_PRESET hidden)
    set(CMAKE_CXX_VISIBILITY_PRESET hidden)
    set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
    set(RE2_BUILD_TESTING OFF)
    set(UTF8PROC_INSTALL OFF)
    set(JSON_Install OFF)
    FetchContent_Declare(re2
        URL https://codeload.github.com/google/re2/tar.gz/refs/tags/2022-06-01
        URL_HASH SHA256=f89c61410a072e5cbcf8c27e3a778da7d6fd2f2b5b1445cd4f4508bee946ab0f
        SOURCE_SUBDIR downloaded-source-only)
    FetchContent_Declare(utf8proc
        URL https://codeload.github.com/JuliaStrings/utf8proc/tar.gz/refs/tags/v2.9.0
        URL_HASH SHA256=18c1626e9fc5a2e192311e36b3010bfc698078f692888940f1fa150547abb0c1)
    FetchContent_Declare(nlohmann_json
        URL https://codeload.github.com/nlohmann/json/tar.gz/refs/tags/v3.12.0
        URL_HASH SHA256=4b92eb0c06d10683f7447ce9406cb97cd4b453be18d7279320f7b2f025c10187)
    FetchContent_MakeAvailable(re2 utf8proc nlohmann_json)
    add_subdirectory("${re2_SOURCE_DIR}" "${re2_BINARY_DIR}" EXCLUDE_FROM_ALL)

    if(GYLDAN_VALIDATOR_PYTHON_PACKAGE)
        set(license_dir gyldan_validator/licenses)
    elseif(GYLDAN_VALIDATOR_INSTALL)
        set(license_dir "${CMAKE_INSTALL_DATADIR}/licenses/gyldan-validator")
    endif()
    if(DEFINED license_dir)
        install(FILES "${re2_SOURCE_DIR}/LICENSE" DESTINATION "${license_dir}" RENAME re2.txt)
        install(FILES "${utf8proc_SOURCE_DIR}/LICENSE.md" DESTINATION "${license_dir}" RENAME utf8proc.txt)
        install(FILES "${nlohmann_json_SOURCE_DIR}/LICENSE.MIT" DESTINATION "${license_dir}" RENAME nlohmann-json.txt)
        install(FILES "${PROJECT_SOURCE_DIR}/licenses/unicode.txt" DESTINATION "${license_dir}")
    endif()
endfunction()
validator_dependencies()

if(GYLDAN_VALIDATOR_STATIC)
    if(GYLDAN_VALIDATOR_BUILD_TESTS OR GYLDAN_VALIDATOR_PYTHON_PACKAGE)
        message(FATAL_ERROR "The standalone validator tests and Python package require a shared library")
    endif()
    # Archive the private native dependency objects together with Validator.
    # Installed Engine consumers and the Shared Python extension then have
    # one static library to link and no Validator DLL to locate at runtime.
    add_library(gyldan_validator STATIC src/validator.cpp src/primitives.cpp
        $<TARGET_OBJECTS:re2> $<TARGET_OBJECTS:utf8proc>)
    find_package(Threads REQUIRED)
    target_link_libraries(gyldan_validator PRIVATE Threads::Threads
        $<BUILD_INTERFACE:nlohmann_json::nlohmann_json>)
    target_include_directories(gyldan_validator PRIVATE
        $<TARGET_PROPERTY:re2,INTERFACE_INCLUDE_DIRECTORIES>
        $<TARGET_PROPERTY:utf8proc,INTERFACE_INCLUDE_DIRECTORIES>)
    target_compile_definitions(gyldan_validator PRIVATE UTF8PROC_STATIC
        PUBLIC GYLDAN_VALIDATOR_STATIC)
else()
    add_library(gyldan_validator SHARED src/validator.cpp src/primitives.cpp)
    target_compile_definitions(gyldan_validator PRIVATE GYLDAN_VALIDATOR_BUILDING)
    target_link_libraries(gyldan_validator PRIVATE re2::re2 utf8proc nlohmann_json::nlohmann_json)
endif()
add_library(gyldan::validator ALIAS gyldan_validator)
set_target_properties(gyldan_validator PROPERTIES
    EXPORT_NAME validator
    CXX_EXTENSIONS OFF
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN YES
    POSITION_INDEPENDENT_CODE ON)
target_compile_features(gyldan_validator PUBLIC cxx_std_23)
target_include_directories(gyldan_validator PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)

function(validator_instrument target)
    target_compile_options(${target} PRIVATE
        -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    target_link_options(${target} PRIVATE -fsanitize=address,undefined)
endfunction()

if(GYLDAN_VALIDATOR_SANITIZE)
    validator_instrument(gyldan_validator)
endif()

if(GYLDAN_VALIDATOR_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

if(GYLDAN_VALIDATOR_INSTALL)
    set(config_dir ${CMAKE_INSTALL_LIBDIR}/cmake/gyldan-validator)
    install(TARGETS gyldan_validator EXPORT gyldan-validator-targets)
    install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    install(EXPORT gyldan-validator-targets NAMESPACE gyldan:: DESTINATION ${config_dir})
    configure_package_config_file(cmake/gyldan-validator-config.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/gyldan-validator-config.cmake
        INSTALL_DESTINATION ${config_dir})
    write_basic_package_version_file(
        ${CMAKE_CURRENT_BINARY_DIR}/gyldan-validator-config-version.cmake
        COMPATIBILITY SameMinorVersion)
    install(FILES
        ${CMAKE_CURRENT_BINARY_DIR}/gyldan-validator-config.cmake
        ${CMAKE_CURRENT_BINARY_DIR}/gyldan-validator-config-version.cmake
        DESTINATION ${config_dir})
endif()

if(GYLDAN_VALIDATOR_PYTHON_PACKAGE)
    install(TARGETS gyldan_validator
        LIBRARY DESTINATION gyldan_validator/_native
        RUNTIME DESTINATION gyldan_validator/_native)
endif()

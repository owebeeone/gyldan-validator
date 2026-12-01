set(JSON_Install OFF)
FetchContent_Declare(nlohmann_json
    URL https://codeload.github.com/nlohmann/json/tar.gz/refs/tags/v3.12.0
    URL_HASH SHA256=4b92eb0c06d10683f7447ce9406cb97cd4b453be18d7279320f7b2f025c10187)
FetchContent_MakeAvailable(nlohmann_json)

add_executable(gyldan-validator-test validator_test.cpp)
set_target_properties(gyldan-validator-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
target_link_libraries(gyldan-validator-test PRIVATE gyldan::validator nlohmann_json::nlohmann_json)
add_test(NAME ValidatorCppConformance COMMAND gyldan-validator-test
    "${CMAKE_CURRENT_SOURCE_DIR}/conformance.json")

if(GYLDAN_VALIDATOR_SANITIZE)
    validator_instrument(gyldan-validator-test)
    return()
endif()

find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
set(validator_python "${Python3_EXECUTABLE}")
if(APPLE AND CMAKE_OSX_ARCHITECTURES MATCHES "^(arm64|x86_64)$")
    set(validator_python)
    foreach(interpreter IN ITEMS "${Python3_EXECUTABLE}" /usr/bin/python3)
        execute_process(
            COMMAND /usr/bin/arch "-${CMAKE_OSX_ARCHITECTURES}" "${interpreter}" -c
                "import ctypes, sys; assert sys.version_info >= (3, 9)"
            RESULT_VARIABLE result
            OUTPUT_QUIET ERROR_QUIET)
        if(result STREQUAL "0")
            set(validator_python /usr/bin/arch "-${CMAKE_OSX_ARCHITECTURES}" "${interpreter}")
            break()
        endif()
    endforeach()
    if(NOT validator_python)
        message(FATAL_ERROR "Tests require Python 3.9+ for ${CMAKE_OSX_ARCHITECTURES}")
    endif()
endif()

add_test(NAME ValidatorPythonConformance
    COMMAND "${CMAKE_COMMAND}" -E env
        "PYTHONPATH=${PROJECT_SOURCE_DIR}/python"
        "GYLDAN_VALIDATOR_NATIVE=$<TARGET_FILE:gyldan_validator>"
        ${validator_python} "${CMAKE_CURRENT_SOURCE_DIR}/test_validator.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/conformance.json")

if(GYLDAN_VALIDATOR_INSTALL)
    add_test(NAME ValidatorInstalledConsumer
        COMMAND "${CMAKE_COMMAND}"
            "-Dbuild_dir=${PROJECT_BINARY_DIR}"
            "-Dsource_dir=${CMAKE_CURRENT_SOURCE_DIR}/consumer"
            "-Dgenerator=${CMAKE_GENERATOR}"
            "-Dgenerator_platform=${CMAKE_GENERATOR_PLATFORM}"
            "-Dgenerator_toolset=${CMAKE_GENERATOR_TOOLSET}"
            "-Dmake_program=${CMAKE_MAKE_PROGRAM}"
            "-Dcxx_compiler=${CMAKE_CXX_COMPILER}"
            "-Dosx_architectures=${CMAKE_OSX_ARCHITECTURES}"
            "-Dconfiguration=$<CONFIG>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/installed_consumer.cmake")
endif()

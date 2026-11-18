set(prefix "${build_dir}/consumer-prefix")
set(consumer "${build_dir}/consumer-build")
execute_process(
    COMMAND "${CMAKE_COMMAND}" --install "${build_dir}" --prefix "${prefix}"
        --config "${configuration}"
    COMMAND_ERROR_IS_FATAL ANY)

set(options
    "-DCMAKE_PREFIX_PATH=${prefix}"
    "-DCMAKE_CXX_COMPILER=${cxx_compiler}"
    "-DCMAKE_BUILD_TYPE=${configuration}"
    "-DCMAKE_RUNTIME_OUTPUT_DIRECTORY=${consumer}"
)
string(TOUPPER "${configuration}" upper_config)
list(APPEND options "-DCMAKE_RUNTIME_OUTPUT_DIRECTORY_${upper_config}=${consumer}")
if(generator_platform)
    list(APPEND options -A "${generator_platform}")
endif()
if(generator_toolset)
    list(APPEND options -T "${generator_toolset}")
endif()
if(make_program)
    list(APPEND options "-DCMAKE_MAKE_PROGRAM=${make_program}")
endif()
if(osx_architectures)
    list(APPEND options "-DCMAKE_OSX_ARCHITECTURES=${osx_architectures}")
endif()
execute_process(
    COMMAND "${CMAKE_COMMAND}" -S "${source_dir}" -B "${consumer}" -G "${generator}" ${options}
    COMMAND_ERROR_IS_FATAL ANY)
execute_process(
    COMMAND "${CMAKE_COMMAND}" --build "${consumer}" --config "${configuration}"
    COMMAND_ERROR_IS_FATAL ANY)
if(CMAKE_HOST_WIN32)
    file(TO_NATIVE_PATH "${prefix}/bin" native_bin)
    set(ENV{PATH} "${native_bin};$ENV{PATH}")
    set(suffix ".exe")
elseif(CMAKE_HOST_APPLE)
    # Linux and macOS normally use the consumer's link-time RPATH.
    set(ENV{DYLD_LIBRARY_PATH} "${prefix}/lib:$ENV{DYLD_LIBRARY_PATH}")
endif()
execute_process(
    COMMAND "${consumer}/validator-consumer${suffix}"
    COMMAND_ERROR_IS_FATAL ANY)

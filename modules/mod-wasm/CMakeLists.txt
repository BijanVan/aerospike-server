cmake_minimum_required(VERSION 4.4)

project(mod_wasm VERSION 0.1.0 LANGUAGES C CXX)

option(BUILD_TESTING "Build host and guest unit tests" ON)
option(MOD_WASM_BUILD_GUESTS "Build wasm32-wasip1 guest SDK and test reactors" ON)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

set(WARNING_FLAGS
    -Wall
    -Wextra
    -Wpedantic
    -Wconversion
    -Wsign-conversion
    -Wshadow
    -Wold-style-cast
    -Wnon-virtual-dtor
    -Woverloaded-virtual
    -Wnull-dereference
    -Wdouble-promotion
    -Wimplicit-fallthrough
)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    list(APPEND WARNING_FLAGS
        -Wduplicated-cond
        -Wduplicated-branches
        -Wlogical-op
        -Wuseless-cast
    )
endif()

find_package(Threads REQUIRED)
find_path(WASMTIME_INCLUDE_DIR wasmtime.h REQUIRED)
find_library(WASMTIME_LIBRARY wasmtime REQUIRED)

if(MOD_WASM_BUILD_GUESTS)
    find_file(_wasi_toolchain_file
        NAMES wasi-sdk-p1.cmake
        HINTS
            "$ENV{WASI_SDK_PREFIX}"
            "$ENV{BUILD_PREFIX}"
            "$ENV{CONDA_PREFIX}"
            "$ENV{CMAKE_PREFIX_PATH}"
            ${CMAKE_PREFIX_PATH}
        PATH_SUFFIXES share/cmake
        NO_DEFAULT_PATH
        NO_CMAKE_FIND_ROOT_PATH
    )

    if(NOT _wasi_toolchain_file)
        message(FATAL_ERROR "Could not locate wasi-sdk-p1.cmake for modules/mod-wasm/guest.")
    endif()

    set(_guest_source_dir "${CMAKE_CURRENT_SOURCE_DIR}/guest")
    set(_guest_binary_dir "${CMAKE_BINARY_DIR}/guest")
    set(_guest_build_type "${CMAKE_BUILD_TYPE}")
    if(NOT _guest_build_type)
        set(_guest_build_type "RelWithDebInfo")
    endif()

    set(_guest_env_unset
        --unset=CC
        --unset=CXX
        --unset=CFLAGS
        --unset=CXXFLAGS
        --unset=CPPFLAGS
        --unset=LDFLAGS
        --unset=CPATH
        --unset=C_INCLUDE_PATH
        --unset=CPLUS_INCLUDE_PATH
        --unset=CMAKE_PREFIX_PATH
        --unset=CMAKE_TOOLCHAIN_FILE
        --unset=AR
        --unset=RANLIB
        --unset=LD
        --unset=SDKROOT
        --unset=MACOSX_DEPLOYMENT_TARGET
    )

    set(_guest_cmake_args
        -S "${_guest_source_dir}"
        -B "${_guest_binary_dir}"
        -G "${CMAKE_GENERATOR}"
        "-DCMAKE_TOOLCHAIN_FILE=${_wasi_toolchain_file}"
        "-DCMAKE_BUILD_TYPE=${_guest_build_type}"
        "-DBUILD_SHARED_LIBS=OFF"
        "-DBUILD_TESTING=${BUILD_TESTING}"
        "-DCMAKE_LINKER_TYPE=LLD"
        "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON"
    )

    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E env
            ${_guest_env_unset}
            "${CMAKE_COMMAND}" ${_guest_cmake_args}
        RESULT_VARIABLE _guest_cfg_result
    )
    if(NOT _guest_cfg_result EQUAL 0)
        message(FATAL_ERROR "Failed to configure wasm32-wasip1 guest subproject (exit code ${_guest_cfg_result}).")
    endif()

    add_custom_target(mod_wasm_guests ALL
        COMMAND "${CMAKE_COMMAND}" -E env
            ${_guest_env_unset}
            "${CMAKE_COMMAND}" --build "${_guest_binary_dir}"
        COMMENT "Building wasm32-wasip1 guest targets"
        USES_TERMINAL
    )
endif()

add_library(mod_wasm_shared_obj OBJECT
    shared/src/plugin_abi.cc
    shared/src/wire_value.cc
)
target_include_directories(mod_wasm_shared_obj PUBLIC shared/inc PRIVATE shared/src)
target_compile_options(mod_wasm_shared_obj PRIVATE ${WARNING_FLAGS})

add_library(mod_wasm_shared STATIC $<TARGET_OBJECTS:mod_wasm_shared_obj>)
target_include_directories(mod_wasm_shared PUBLIC shared/inc)

add_library(mod_wasm_host_obj OBJECT
    host/src/plugin_host.cc
    host/src/plugin_runtime.cc
    host/src/sha256.cc
)
target_include_directories(mod_wasm_host_obj PUBLIC host/inc shared/inc PRIVATE host/src)
target_include_directories(mod_wasm_host_obj SYSTEM PRIVATE "${WASMTIME_INCLUDE_DIR}")
target_compile_options(mod_wasm_host_obj PRIVATE ${WARNING_FLAGS})
target_link_libraries(mod_wasm_host_obj PRIVATE Threads::Threads)

add_library(mod_wasm_host STATIC $<TARGET_OBJECTS:mod_wasm_host_obj>)
target_include_directories(mod_wasm_host PUBLIC host/inc)
target_link_libraries(mod_wasm_host PUBLIC mod_wasm_shared PRIVATE "${WASMTIME_LIBRARY}" Threads::Threads)

# Single combined archive (shared + host + C boundary) consumed by Aerospike's as/src/Makefile.
add_library(mod_wasm STATIC
    $<TARGET_OBJECTS:mod_wasm_shared_obj>
    $<TARGET_OBJECTS:mod_wasm_host_obj>
    c_api/src/mod_wasm_c_api.cc
)
target_include_directories(mod_wasm PUBLIC c_api/inc host/inc shared/inc PRIVATE host/src shared/src)
target_include_directories(mod_wasm SYSTEM PRIVATE "${WASMTIME_INCLUDE_DIR}")
target_compile_options(mod_wasm PRIVATE ${WARNING_FLAGS})
target_link_libraries(mod_wasm PRIVATE "${WASMTIME_LIBRARY}" Threads::Threads)

if(BUILD_TESTING)
    enable_testing()
    find_package(Catch2 3 REQUIRED CONFIG)
    include(Catch)

    add_executable(mod_wasm_shared_test
        guest/tests/wire_value_test.cc
    )
    target_compile_options(mod_wasm_shared_test PRIVATE ${WARNING_FLAGS})
    target_link_libraries(mod_wasm_shared_test PRIVATE mod_wasm_shared Catch2::Catch2WithMain)
    catch_discover_tests(mod_wasm_shared_test TEST_PREFIX "mod_wasm::shared::" PROPERTIES TIMEOUT 30)

    if(MOD_WASM_BUILD_GUESTS)
        add_executable(mod_wasm_host_test
            host/tests/plugin_runtime_test.cc
        )
        add_dependencies(mod_wasm_host_test mod_wasm_guests)
        target_include_directories(mod_wasm_host_test PRIVATE host/src)
        target_include_directories(mod_wasm_host_test SYSTEM PRIVATE "${WASMTIME_INCLUDE_DIR}")
        target_compile_options(mod_wasm_host_test PRIVATE ${WARNING_FLAGS})
        target_compile_definitions(mod_wasm_host_test PRIVATE
            RECORD_UDF_GUEST_WASM_PATH="${_guest_binary_dir}/bin/record_udf_guest.wasm"
            STREAM_UDF_GUEST_WASM_PATH="${_guest_binary_dir}/bin/stream_udf_guest.wasm"
        )
        target_link_libraries(mod_wasm_host_test PRIVATE mod_wasm_host Catch2::Catch2WithMain)
        catch_discover_tests(mod_wasm_host_test TEST_PREFIX "mod_wasm::host::" PROPERTIES TIMEOUT 30)

        add_executable(mod_wasm_c_api_test
            c_api/tests/c_api_test.cc
        )
        add_dependencies(mod_wasm_c_api_test mod_wasm_guests)
        target_compile_options(mod_wasm_c_api_test PRIVATE ${WARNING_FLAGS})
        target_compile_definitions(mod_wasm_c_api_test PRIVATE
            RECORD_UDF_GUEST_WASM_PATH="${_guest_binary_dir}/bin/record_udf_guest.wasm"
            STREAM_UDF_GUEST_WASM_PATH="${_guest_binary_dir}/bin/stream_udf_guest.wasm"
        )
        target_link_libraries(mod_wasm_c_api_test PRIVATE mod_wasm Catch2::Catch2WithMain)
        catch_discover_tests(mod_wasm_c_api_test TEST_PREFIX "mod_wasm::c_api::" PROPERTIES TIMEOUT 30)

        # Pure C99 compilation & linking check matching as/src/Makefile's -std=gnu99 -Wall -Werror flags.
        add_executable(mod_wasm_c_compat_test
            c_api/tests/c_header_compat_test.c
        )
        add_dependencies(mod_wasm_c_compat_test mod_wasm_guests)
        set_target_properties(mod_wasm_c_compat_test PROPERTIES
            C_STANDARD 99
            C_EXTENSIONS ON
            LINKER_LANGUAGE CXX
        )
        target_compile_options(mod_wasm_c_compat_test PRIVATE -Wall -Wextra -Werror)
        target_compile_definitions(mod_wasm_c_compat_test PRIVATE
            RECORD_UDF_GUEST_WASM_PATH="${_guest_binary_dir}/bin/record_udf_guest.wasm"
            STREAM_UDF_GUEST_WASM_PATH="${_guest_binary_dir}/bin/stream_udf_guest.wasm"
        )
        target_link_libraries(mod_wasm_c_compat_test PRIVATE mod_wasm)
        add_test(NAME mod_wasm::c_header_compat COMMAND mod_wasm_c_compat_test)

        add_test(
            NAME mod_wasm::guest_suite
            COMMAND "${CMAKE_CTEST_COMMAND}"
                --test-dir "${_guest_binary_dir}"
                --output-on-failure
                --no-tests=error
        )
    endif()
endif()

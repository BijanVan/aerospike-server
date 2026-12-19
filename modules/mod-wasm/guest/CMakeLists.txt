cmake_minimum_required(VERSION 4.4)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
    foreach(_wasi_prefix IN ITEMS "$ENV{WASI_SDK_PREFIX}" "$ENV{BUILD_PREFIX}" "$ENV{CONDA_PREFIX}")
        if(_wasi_prefix AND EXISTS "${_wasi_prefix}/share/cmake/wasi-sdk-p1.cmake")
            set(CMAKE_TOOLCHAIN_FILE
                "${_wasi_prefix}/share/cmake/wasi-sdk-p1.cmake"
                CACHE FILEPATH
                "WASI SDK toolchain file"
            )
            break()
        endif()
    endforeach()
endif()

project(mod_wasm_guest VERSION 0.1.0 LANGUAGES CXX)

if(NOT WASI)
    message(FATAL_ERROR "modules/mod-wasm/guest requires the wasi-sdk toolchain (wasi-sdk-p1.cmake).")
endif()

option(BUILD_TESTING "Build guest tests and test UDF modules" ON)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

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

set(_shared_dir "${CMAKE_CURRENT_SOURCE_DIR}/../shared")

add_library(mod_wasm_guest_sdk STATIC
    "${_shared_dir}/src/plugin_abi.cc"
    "${_shared_dir}/src/wire_value.cc"
    src/aerospike_udf.cc
    src/plugin_entry.cc
    src/wasm_abi.cc
)
target_include_directories(mod_wasm_guest_sdk PUBLIC inc "${_shared_dir}/inc" PRIVATE src)
target_compile_features(mod_wasm_guest_sdk PUBLIC cxx_std_23)
target_compile_options(mod_wasm_guest_sdk PRIVATE ${WARNING_FLAGS})

add_library(mod_wasm_host_abi OBJECT
    src/host_abi_wasm.cc
)
target_include_directories(mod_wasm_host_abi PRIVATE inc "${_shared_dir}/inc")
target_compile_options(mod_wasm_host_abi PRIVATE ${WARNING_FLAGS})

add_library(mod_wasm_abi_exports OBJECT
    src/plugin_abi_exports.cc
)
target_include_directories(mod_wasm_abi_exports PRIVATE inc "${_shared_dir}/inc")
target_compile_options(mod_wasm_abi_exports PRIVATE ${WARNING_FLAGS})

# Reusable helper for building a wasm32-wasip1 Aerospike UDF reactor module against the C++23 Guest SDK.
function(aerospike_add_wasm_udf target_name)
    cmake_parse_arguments(PARSE_ARGV 1 ARG "" "" "SOURCES")
    if(NOT ARG_SOURCES)
        message(FATAL_ERROR "aerospike_add_wasm_udf(${target_name}) requires SOURCES.")
    endif()

    add_executable(${target_name}
        ${ARG_SOURCES}
        $<TARGET_OBJECTS:mod_wasm_host_abi>
        $<TARGET_OBJECTS:mod_wasm_abi_exports>
    )
    target_compile_options(${target_name} PRIVATE ${WARNING_FLAGS})
    target_link_options(${target_name} PRIVATE -mexec-model=reactor)
    target_link_libraries(${target_name} PRIVATE mod_wasm_guest_sdk)
endfunction()

if(BUILD_TESTING)
    enable_testing()
    find_program(WASMTIME_EXECUTABLE wasmtime REQUIRED)
    find_package(Catch2 3 REQUIRED CONFIG)

    aerospike_add_wasm_udf(record_udf_guest SOURCES tests/record_udf_guest.cc)
    aerospike_add_wasm_udf(stream_udf_guest SOURCES tests/stream_udf_guest.cc)
    aerospike_add_wasm_udf(integration_udf_guest SOURCES tests/integration_udf_guest.cc)
    aerospike_add_wasm_udf(version_udf_v1 SOURCES tests/version_udf_v1.cc)
    aerospike_add_wasm_udf(version_udf_v2 SOURCES tests/version_udf_v2.cc)

    add_executable(mod_wasm_guest_test
        tests/aerospike_udf_test.cc
        tests/host_abi_test.cc
        tests/wire_value_test.cc
    )
    target_compile_options(mod_wasm_guest_test PRIVATE ${WARNING_FLAGS})
    target_link_libraries(mod_wasm_guest_test PRIVATE mod_wasm_guest_sdk Catch2::Catch2WithMain)
    add_test(NAME mod_wasm::guest_unit COMMAND "${WASMTIME_EXECUTABLE}" run "$<TARGET_FILE:mod_wasm_guest_test>")
endif()

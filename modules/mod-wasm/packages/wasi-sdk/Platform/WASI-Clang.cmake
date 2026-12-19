include_guard()

macro(__wasi_compiler_clang lang)
    set(CMAKE_EXECUTABLE_SUFFIX ".wasm")
    set(CMAKE_${lang}_USING_LINKER_SYSTEM "")
    set(CMAKE_${lang}_USING_LINKER_LLD "-fuse-ld=lld")
endmacro()

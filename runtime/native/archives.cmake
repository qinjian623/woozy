# Standalone runtime archive targets shared by both pure-runtime/selfhost builds
# (-DLANG_BUILD_CPP_COMPILER=OFF) and frozen C++ Stage-0 builds.
# Has zero dependency on LLVM C++ libraries, GMP, json-c, toml++, or src/.
get_filename_component(_LANG_RUNTIME_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)

if(NOT TARGET lang_native_runtime)
  add_library(lang_native_runtime STATIC
    ${_LANG_RUNTIME_ROOT}/runtime/native/alloc.cpp
    ${_LANG_RUNTIME_ROOT}/runtime/native/panic.cpp
    ${_LANG_RUNTIME_ROOT}/runtime/native/weak.cpp
    ${_LANG_RUNTIME_ROOT}/runtime/native/box_cell.cpp
    ${_LANG_RUNTIME_ROOT}/runtime/native/gc.cpp
    ${_LANG_RUNTIME_ROOT}/runtime/native/gc_world.cpp
    ${_LANG_RUNTIME_ROOT}/runtime/native/gc_runtime.cpp
    ${_LANG_RUNTIME_ROOT}/runtime/native/gc_program.cpp
    ${_LANG_RUNTIME_ROOT}/runtime/native/start.cpp
    ${_LANG_RUNTIME_ROOT}/runtime/native/freestanding.cpp
    ${_LANG_RUNTIME_ROOT}/runtime/native/os.cpp
    ${_LANG_RUNTIME_ROOT}/runtime/native/os_buffers.cpp
    ${_LANG_RUNTIME_ROOT}/runtime/native/thread.cpp
    ${_LANG_RUNTIME_ROOT}/runtime/native/async.cpp
    ${_LANG_RUNTIME_ROOT}/runtime/native/sync.cpp
    ${_LANG_RUNTIME_ROOT}/runtime/native/text.cpp
    ${_LANG_RUNTIME_ROOT}/runtime/native/system.cpp
    ${_LANG_RUNTIME_ROOT}/runtime/native/system_buffers.cpp
    ${_LANG_RUNTIME_ROOT}/runtime/native/process.cpp
    ${_LANG_RUNTIME_ROOT}/runtime/native/ipc.cpp
    ${_LANG_RUNTIME_ROOT}/runtime/native/dns.cpp
    ${_LANG_RUNTIME_ROOT}/runtime/native/network_buffers.cpp
    ${_LANG_RUNTIME_ROOT}/runtime/native/network.cpp
    ${_LANG_RUNTIME_ROOT}/runtime/native/slice.cpp)
  target_compile_features(lang_native_runtime PRIVATE cxx_std_20)
  # Linked into generated programs, independently of compiler instrumentation.
  target_compile_options(lang_native_runtime PRIVATE
    -ffreestanding -fno-builtin -fno-exceptions -fno-rtti -fno-sanitize=all
    -fno-builtin-memcpy -fno-builtin-memset -fno-builtin-memmove
    $<$<CXX_COMPILER_ID:GNU>:-fno-tree-loop-distribute-patterns>)
  set_target_properties(lang_native_runtime PROPERTIES POSITION_INDEPENDENT_CODE ON)
endif()

if(NOT TARGET lang_hosted_runtime)
  # Explicit hosted runtime archive (never used by the default freestanding link mode).
  include(${_LANG_RUNTIME_ROOT}/runtime/hosted/sources.cmake)
  set(_LANG_HOSTED_PUBLIC_SOURCES_NO_PROCESS ${LANG_HOSTED_PUBLIC_SOURCES})
  list(REMOVE_ITEM _LANG_HOSTED_PUBLIC_SOURCES_NO_PROCESS
    ${_LANG_RUNTIME_ROOT}/runtime/native/process.cpp)
  add_library(lang_hosted_public OBJECT
    ${_LANG_HOSTED_PUBLIC_SOURCES_NO_PROCESS}
    ${_LANG_RUNTIME_ROOT}/runtime/hosted/ffi_process.cpp)
  target_compile_features(lang_hosted_public PRIVATE cxx_std_20)
  target_compile_definitions(lang_hosted_public PRIVATE LANG_GC_HOSTED_TLS)
  target_compile_options(lang_hosted_public PRIVATE
    -fPIC -ffreestanding -fno-builtin -fno-exceptions -fno-rtti
    -fno-sanitize=all -fno-builtin-memcpy -fno-builtin-memset
    -fno-builtin-memmove
    $<$<CXX_COMPILER_ID:GNU>:-fno-tree-loop-distribute-patterns>)
  add_library(lang_hosted_replacement OBJECT
    ${LANG_HOSTED_REPLACEMENT_SOURCES})
  target_compile_features(lang_hosted_replacement PRIVATE cxx_std_20)
  target_compile_options(lang_hosted_replacement PRIVATE
    -fPIC -fno-exceptions -fno-rtti -pthread -fstack-protector-strong)
  add_library(lang_hosted_runtime STATIC
    $<TARGET_OBJECTS:lang_hosted_public>
    $<TARGET_OBJECTS:lang_hosted_replacement>)
  set_target_properties(lang_hosted_runtime PROPERTIES POSITION_INDEPENDENT_CODE ON)
endif()

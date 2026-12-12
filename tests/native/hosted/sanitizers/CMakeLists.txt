# Linux host-side tests. Use a separate build tree for each sanitizer so the
# release archives keep their original freestanding flags.
cmake_minimum_required(VERSION 3.20)
project(woozy_runtime_sanitizers LANGUAGES CXX)
set(CMAKE_CXX_EXTENSIONS OFF)
enable_testing()
option(WOOZY_TEST_TSAN "Use ThreadSanitizer instead of AddressSanitizer and UBSan" OFF)
if(WOOZY_TEST_TSAN)
  set(sanitizer thread)
else()
  set(sanitizer address,undefined)
endif()
get_filename_component(root "${CMAKE_CURRENT_LIST_DIR}/../../../.." ABSOLUTE)
include("${root}/runtime/native/archives.cmake")

add_executable(arc "${root}/tests/native/arc_concurrency_test.cpp")
target_link_libraries(arc PRIVATE lang_native_runtime)
add_executable(hosted_thread "${root}/tests/native/hosted/hosted_thread_test.cpp")
target_compile_options(hosted_thread PRIVATE -fstack-protector-strong)
target_link_options(hosted_thread PRIVATE
  -Wl,-u,lang_hosted_startup_v1 -Wl,--wrap=lang_alloc_v1 -Wl,--wrap=lang_free_v1
  -Wl,--wrap=pthread_cond_init -Wl,--wrap=pthread_cond_timedwait -Wl,--wrap=clock_gettime)
target_link_libraries(hosted_thread PRIVATE lang_hosted_runtime crypto)

# Match the GC harness allocator so ASan can account for every allocation.
add_executable(gc
  "${root}/tests/native/gc_runtime/gc_runtime_test.cpp"
  "${root}/tests/native/gc_runtime/test_alloc_asan.cpp"
  "${root}/runtime/native/gc_runtime.cpp" "${root}/runtime/native/gc_world.cpp"
  "${root}/runtime/native/gc.cpp" "${root}/runtime/native/weak.cpp"
  "${root}/runtime/native/panic.cpp")
target_include_directories(gc PRIVATE "${root}/runtime/native")

foreach(target lang_native_runtime lang_hosted_public lang_hosted_replacement arc hosted_thread gc)
  target_compile_features(${target} PRIVATE cxx_std_20)
  # Append after the normal archives' -fno-sanitize=all, including on the
  # runtime objects. Instrumenting just the callers misses handle races.
  target_compile_options(${target} PRIVATE -O1 -g -fsanitize=${sanitizer} -fno-omit-frame-pointer -pthread)
endforeach()
foreach(target arc hosted_thread gc)
  target_link_options(${target} PRIVATE -pthread -fsanitize=${sanitizer})
  add_test(NAME ${target} COMMAND ${target})
  set_tests_properties(${target} PROPERTIES TIMEOUT 360 ENVIRONMENT
    "ASAN_OPTIONS=detect_leaks=1:abort_on_error=1;UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1;TSAN_OPTIONS=halt_on_error=1:force_background_thread=1;HOSTED_TEST_ENV=hosted-env-value")
endforeach()

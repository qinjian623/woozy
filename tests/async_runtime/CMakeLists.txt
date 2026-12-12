# Focused runtime-lifetime tests for runtime/native/async.cpp
#
# The test translation unit compiles the real executor unit directly, so no
# runtime archive, LLVM helper or CTest fixture ordering is involved:
#
#   add_subdirectory(tests/async_runtime)   # inside BUILD_TESTING
#
# The Root integration owns adding that line to the top-level CMakeLists.txt
# (this directory is owned by the async-runtime lifetime task).

add_executable(lang_async_runtime_lifetime_test
  async_runtime_lifetime_test.cpp)
target_compile_features(lang_async_runtime_lifetime_test PRIVATE cxx_std_20)
target_compile_options(lang_async_runtime_lifetime_test PRIVATE
  -fno-exceptions -fno-rtti -fno-omit-frame-pointer
  -fsanitize=address,undefined
  -Wall -Wextra -Wno-unused-const-variable)
target_link_options(lang_async_runtime_lifetime_test PRIVATE
  -fsanitize=address,undefined)
add_test(NAME native.async_runtime_lifetime
  COMMAND lang_async_runtime_lifetime_test)
set_tests_properties(native.async_runtime_lifetime PROPERTIES
  TIMEOUT 120
  ENVIRONMENT "ASAN_OPTIONS=detect_leaks=0:abort_on_error=1;UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1")

find_package(Threads REQUIRED)
add_executable(lang_async_review_counterexamples
  review_counterexamples.cpp)
target_compile_features(lang_async_review_counterexamples PRIVATE cxx_std_20)
target_compile_options(lang_async_review_counterexamples PRIVATE
  -fno-exceptions -fno-rtti -fno-omit-frame-pointer
  -fsanitize=address,undefined
  -Wall -Wextra -Wno-unused-const-variable)
target_link_libraries(lang_async_review_counterexamples PRIVATE Threads::Threads)
target_link_options(lang_async_review_counterexamples PRIVATE
  -fsanitize=address,undefined)
add_test(NAME native.async_review_counterexamples.registry
  COMMAND lang_async_review_counterexamples)
add_test(NAME native.async_review_counterexamples.cancel_waiter
  COMMAND lang_async_review_counterexamples second)
add_test(NAME native.async_review_counterexamples.epoll_race
  COMMAND lang_async_review_counterexamples epoll)
set_tests_properties(
  native.async_review_counterexamples.registry
  native.async_review_counterexamples.cancel_waiter
  native.async_review_counterexamples.epoll_race
  PROPERTIES
  TIMEOUT 120
  ENVIRONMENT "ASAN_OPTIONS=detect_leaks=0:abort_on_error=1;UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1")

if(LANG_HAS_E2E_COMPILER AND LANG_TEST_PYTHON)
  foreach(mode IN ITEMS native-o0 native-o2)
    foreach(project IN ITEMS shared_fd invalid_fd)
      set(expectation)
      if(project STREQUAL invalid_fd)
        set(expectation --panic async-descriptor-registration)
      endif()
      add_test(NAME native.async_${project}.${mode}
        COMMAND "${LANG_TEST_PYTHON}" -B
          "${CMAKE_CURRENT_SOURCE_DIR}/../tooling/stdlib_project_test.py"
          "${LANG_TEST_COMPILER}" "${CMAKE_CURRENT_SOURCE_DIR}/${project}/lang.toml"
          "${mode}" --libxml "${LANG_TEST_LIBXML_DIR}" ${expectation})
      set_tests_properties(native.async_${project}.${mode} PROPERTIES TIMEOUT 240)
    endforeach()
  endforeach()
endif()

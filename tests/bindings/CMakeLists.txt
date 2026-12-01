# Retained capturing C callbacks are checked through the LLVM-independent
# frontend and NativeIR verification. Runtime linking belongs to the
# backend/runtime owners.
add_executable(lang_binding_c_registration_test
  c_registration_test.cpp
  "${CMAKE_SOURCE_DIR}/src/ir/lower.cpp"
  "${CMAKE_SOURCE_DIR}/src/ir/verify.cpp")
target_link_libraries(lang_binding_c_registration_test
  PRIVATE lang_sema json-c::json-c)
target_compile_features(lang_binding_c_registration_test PRIVATE cxx_std_20)
add_test(NAME sema.c_callback_registration COMMAND lang_binding_c_registration_test
  "${CMAKE_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/c_registration_cases")

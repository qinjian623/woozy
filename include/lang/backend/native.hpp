#pragma once
#include "lang/ir/native.hpp"

namespace lang::hir { class IdentityKeys; }
namespace lang::backend::native {
inline constexpr std::string_view runtime_abi = "lang-native-scalars/1";
inline constexpr std::string_view ownership_runtime_abi = "lang-native-values/1";
struct Options {
  std::string triple = "x86_64-unknown-linux-gnu";
  std::string cpu = "generic";
  std::string features;
  unsigned optimization = 0; // exactly 0 or 2
  // Select one logical source package; other functions are declarations.
  std::optional<ModuleId> package;
  std::shared_ptr<hir::IdentityKeys> identities;
  std::shared_ptr<const std::vector<size_t>> source_order; // read-only CFG function indices
  bool llvm_only = false; // verified assembly for the package build driver
  bool debug_info = false; // source DWARF; independent of optimization
  bool standalone_executable = false; // Link only with the built-in runtime.
};
struct Output {
  std::vector<uint8_t> object;
  std::string native_ir, llvm_before_optimization, llvm_ir;
  std::string triple, data_layout;
  // C schema-v2 adapter source for every referenced callable/resource, empty
  // when the program has no C foreign call. The driver compiles it with the
  // fixed Clang and links the result before the native runtime archive.
  std::string c_adapter_source;
};
// No parsing or name lookup. The caller selects an existing function SymbolId.
// Current executable entry supports no arguments and i32 or Unit result.
// All output is returned only after CFG + LLVM verification and object
// emission.
PhaseResult<Output> emit(const hir::VerifiedHirModule &, SymbolId entry,
                         const Options & = {});
PhaseResult<Output> emit(const ir::VerifiedModule &, SymbolId entry,
                         const Options & = {});
} // namespace lang::backend::native

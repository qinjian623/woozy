  llvm::Value *stdlib_variant(TypeId id, unsigned tag, llvm::Value *payload) {
    llvm::Value *result = llvm::UndefValue::get(lower_type(id));
    result = builder.CreateInsertValue(result, builder.getInt32(tag), {0});
    if (payload) result = builder.CreateInsertValue(result, payload, {enum_payload_slot(id, tag), 0});
    return result;
  }
  llvm::Value *stdlib_result(TypeId id, llvm::Value *status,
                            const std::function<llvm::Value *()> &success) {
    auto *fn = builder.GetInsertBlock()->getParent();
    auto *ok = llvm::BasicBlock::Create(context, "result.ok", fn);
    auto *error = llvm::BasicBlock::Create(context, "result.error", fn);
    auto *done = llvm::BasicBlock::Create(context, "result.done", fn);
    builder.CreateCondBr(builder.CreateICmpSLT(status, builder.getInt64(0)), error, ok);
    builder.SetInsertPoint(ok);
    auto *value = stdlib_variant(id, 0, success());
    auto *ok_end = builder.GetInsertBlock();
    builder.CreateBr(done);
    builder.SetInsertPoint(error);
    auto *code = builder.CreateSub(builder.getInt64(0), status);
    auto *error_type = lower_type(type(id).type_args.at(1));
    if (code->getType() != error_type)
      code = builder.CreateIntCast(code, error_type, false);
    auto *failure = stdlib_variant(id, 1, code);
    auto *error_end = builder.GetInsertBlock();
    builder.CreateBr(done);
    builder.SetInsertPoint(done);
    auto *joined = builder.CreatePHI(lower_type(id), 2);
    joined->addIncoming(value, ok_end);
    joined->addIncoming(failure, error_end);
    return joined;
  }
  llvm::Value *stdlib_option(TypeId id, llvm::Value *present,
                            const std::function<llvm::Value *()> &success) {
    auto *fn = builder.GetInsertBlock()->getParent();
    auto *some = llvm::BasicBlock::Create(context, "option.some", fn);
    auto *none = llvm::BasicBlock::Create(context, "option.none", fn);
    auto *done = llvm::BasicBlock::Create(context, "option.done", fn);
    builder.CreateCondBr(present, some, none);
    builder.SetInsertPoint(some);
    auto *value = stdlib_variant(id, 1, success());
    auto *some_end = builder.GetInsertBlock();
    builder.CreateBr(done);
    builder.SetInsertPoint(none);
    auto *empty = stdlib_variant(id, 0, nullptr);
    builder.CreateBr(done);
    builder.SetInsertPoint(done);
    auto *joined = builder.CreatePHI(lower_type(id), 2);
    joined->addIncoming(value, some_end);
    joined->addIncoming(empty, none);
    return joined;
  }
#include "network_ops.inc"
  llvm::Value *extra_system_call(const ir::Instruction &i,
                                 llvm::ArrayRef<llvm::Value *> args) {
    using hir::SystemOperation;
    if (auto *value = network_system_call(i,args)) return value;
    const auto operation = *i.system;
    if (operation == SystemOperation::math_isnan ||
        operation == SystemOperation::math_isinf ||
        operation == SystemOperation::math_isfinite) {
      // Increasing IEEE 754 magnitudes put finite values before infinity
      // and NaN encodings after it, regardless of sign.
      auto *bits = builder.CreateBitCast(args[0], builder.getInt64Ty());
      auto *magnitude =
          builder.CreateAnd(bits, builder.getInt64(0x7fffffffffffffffULL));
      auto *infinity = builder.getInt64(0x7ff0000000000000ULL);
      if (operation == SystemOperation::math_isnan)
        return builder.CreateICmpUGT(magnitude, infinity);
      return operation == SystemOperation::math_isinf
                 ? builder.CreateICmpEQ(magnitude, infinity)
                 : builder.CreateICmpULT(magnitude, infinity);
    }
    if (operation == SystemOperation::tls_copy_into_vec ||
        operation == SystemOperation::tls_copy_from_vec) {
      const char *name = operation == SystemOperation::tls_copy_into_vec
                             ? "lang_vec_copy_from_foreign_bytes_v1"
                             : "lang_vec_copy_to_foreign_bytes_v1";
      runtime(name, builder.getVoidTy(), args);
      return llvm::Constant::getNullValue(lower_type(i.type));
    }
    if (operation == SystemOperation::io_vec_append_bytes) {
      // The operands are already passed as Vec descriptors. Runtime byte-range
      // validation, alias staging and length publication stay in shared core.
      runtime("lang_io_vec_append_bytes_v1", builder.getVoidTy(), args);
      return llvm::Constant::getNullValue(lower_type(i.type));
    }
    if (operation == SystemOperation::http_try_append_prefix)
      return runtime("lang_vec_try_append_prefix_v1", builder.getInt1Ty(), args);
    if (operation == SystemOperation::http_try_append_range)
      return runtime("lang_vec_try_append_range_v1", builder.getInt1Ty(), args);
    if (operation == SystemOperation::num_f32_bits ||
        operation == SystemOperation::num_f64_bits) {
      // std/strconv's Ryu formatter needs the exact same-width IEEE-754 bits.
      // Reinterpret, never numerically convert: signed zero, infinities and
      // NaN payloads reach the pure Wz formatter unchanged.
      auto *width = operation == SystemOperation::num_f32_bits
                        ? builder.getInt32Ty()
                        : builder.getInt64Ty();
      return builder.CreateBitCast(args[0], width);
    }
    if (operation == SystemOperation::math_f64_from_bits) {
      // std/math reconstructs fabs/copysign from the exact private f64 view.
      // A bitcast preserves every payload bit, including signaling NaNs.
      return builder.CreateBitCast(args[0], builder.getDoubleTy());
    }
    if (operation == SystemOperation::math_sqrt) {
      auto *sqrt = llvm::Intrinsic::getOrInsertDeclaration(
          &module, llvm::Intrinsic::sqrt, {builder.getDoubleTy()});
      return builder.CreateCall(sqrt, {args[0]});
    }
    if (operation >= SystemOperation::math_fabs && operation <= SystemOperation::math_signbit) {
      const auto *spec = hir::system_operation_spec(operation);
      const auto name = "lang_"+std::string(spec->name.substr(8))+"_v1";
      if (operation == SystemOperation::math_frexp) {
        auto *exponent = storage(builder.getInt32Ty());
        start_lifetime(exponent);
        auto *fraction = runtime(name.c_str(),builder.getDoubleTy(),{args[0],exponent});
        llvm::Value *result = llvm::UndefValue::get(lower_type(i.type));
        result = builder.CreateInsertValue(result,fraction,{0});
        auto *loaded = builder.CreateLoad(builder.getInt32Ty(),exponent);
        end_lifetime(exponent);
        return builder.CreateInsertValue(result,loaded,{1});
      }
      return runtime(name.c_str(),lower_type(i.type),args);
    }

    if (operation >= SystemOperation::num_parse_i64 &&
        operation <= SystemOperation::num_format_f64) {
      const auto *spec = hir::system_operation_spec(operation);
      const bool parse = operation <= SystemOperation::num_parse_f64;
      const auto result = parse ? type(i.type).type_args.at(0) : i.type;
      auto *out = storage(lower_type(result));
      start_lifetime(out);
      const auto name = "lang_" + std::string(spec->name.substr(8)) + "_v1";
      if (parse) {
        const auto parameter = type(i.signature).parameters[0].type;
        auto *status = runtime(name.c_str(), builder.getInt64Ty(),
                              {element_storage(parameter, args[0]), out});
        auto *parsed = stdlib_result(i.type, status, [&]() -> llvm::Value * {
          return builder.CreateLoad(lower_type(result), out);
        });
        end_lifetime(out);
        return parsed;
      }
      runtime(name.c_str(), builder.getVoidTy(), {out, args[0]});
      auto *formatted = builder.CreateLoad(lower_type(result), out);
      end_lifetime(out);
      return formatted;
    }
    if (operation == SystemOperation::fs_stat_bytes) {
      // The runtime stat ABI takes a borrowed path pointer plus an explicit
      // byte length. A Vec descriptor keeps its element pointer in field 5 and
      // its current length in field 1; an empty Vec has a null pointer and a
      // zero length, which the runtime accepts without forming an address.
      auto *path = vec_field(args[0], 5, builder.getPtrTy());
      auto *length = vec_field(args[0], 1, builder.getInt64Ty());
      const auto result_type = type(i.type).type_args.at(0);
      auto *out = storage(lower_type(result_type));
      start_lifetime(out);
      auto *status = runtime("lang_sys_stat_v1", builder.getInt64Ty(),
                             {path, length, out});
      auto *stat_res = stdlib_result(i.type, status, [&]() -> llvm::Value * {
        return builder.CreateLoad(lower_type(result_type), out);
      });
      end_lifetime(out);
      return stat_res;
    }
    const char *name = nullptr;
    bool output = false, output_first = false, raw = false;
    switch (*i.system) {
    case SystemOperation::fs_stat: name = "lang_sys_stat_v1"; output = true; break;
    case SystemOperation::fs_lstat: name = "lang_sys_lstat_v1"; output = true; break;
    case SystemOperation::fs_fstat: name = "lang_sys_fstat_v1"; output = true; break;
    case SystemOperation::fs_rename: name = "lang_sys_rename_v1"; break;
    case SystemOperation::fs_chmod: name = "lang_sys_chmod_v1"; break;
    case SystemOperation::fs_fchmod: name = "lang_sys_fchmod_v1"; break;
    case SystemOperation::fs_chdir: name = "lang_sys_chdir_v1"; break;
    case SystemOperation::fs_getcwd: name = "lang_sys_getcwd_vec_v1"; raw = true; break;
    case SystemOperation::fs_getdents: name = "lang_sys_getdents_vec_v1"; raw = true; break;
    case SystemOperation::fs_readlink: name = "lang_sys_readlink_vec_v1"; raw = true; break;
    case SystemOperation::fs_executable_path: name = "lang_sys_executable_path_vec_v1"; raw = true; break;
    case SystemOperation::fs_symlink: name = "lang_sys_symlink_v1"; break;
    case SystemOperation::fs_link: name = "lang_sys_link_v1"; break;
    case SystemOperation::fs_truncate: name = "lang_sys_truncate_v1"; break;
    case SystemOperation::fs_ftruncate: name = "lang_sys_ftruncate_v1"; break;
    case SystemOperation::fs_flock: name = "lang_sys_flock_v1"; break;
    case SystemOperation::fs_fsync: name = "lang_sys_fsync_v1"; break;
    case SystemOperation::fs_fdatasync: name = "lang_sys_fdatasync_v1"; break;
    case SystemOperation::fs_dup: name = "lang_sys_dup_v1"; break;
    case SystemOperation::fs_dup2: name = "lang_sys_dup2_v1"; break;
    case SystemOperation::fs_pipe: name = "lang_sys_pipe_v1"; output = output_first = true; break;
    case SystemOperation::fs_mkfifo: name = "lang_sys_mkfifo_v1"; break;
    case SystemOperation::fs_access: name = "lang_sys_access_v1"; break;
    case SystemOperation::fs_openat: name = "lang_os_openat_v1"; break;
    case SystemOperation::fs_mkdirat: name = "lang_os_mkdirat_v1"; break;
    case SystemOperation::fs_unlinkat: name = "lang_os_unlinkat_v1"; break;
    case SystemOperation::fs_fstatat: name = "lang_sys_fstatat_v1"; output = true; break;
    case SystemOperation::fs_readlinkat: name = "lang_sys_readlinkat_v1"; raw = true; break;
    case SystemOperation::fs_symlinkat: name = "lang_sys_symlinkat_v1"; break;
    case SystemOperation::os_getuid: name = "lang_sys_getuid_v1"; break;
    case SystemOperation::os_geteuid: name = "lang_sys_geteuid_v1"; break;
    case SystemOperation::os_getgid: name = "lang_sys_getgid_v1"; break;
    case SystemOperation::os_getegid: name = "lang_sys_getegid_v1"; break;
    case SystemOperation::os_getppid: name = "lang_sys_getppid_v1"; break;
    case SystemOperation::os_gettid: name = "lang_sys_gettid_v1"; break;
    case SystemOperation::os_setpgid: name = "lang_sys_setpgid_v1"; break;
    case SystemOperation::os_getpgid: name = "lang_sys_getpgid_v1"; break;
    case SystemOperation::os_setsid: name = "lang_sys_setsid_v1"; break;
    case SystemOperation::os_kill: name = "lang_sys_kill_v1"; break;
    case SystemOperation::clock_gettime: name = "lang_sys_clock_gettime_v1"; output = true; break;
    case SystemOperation::nanosleep: name = "lang_sys_nanosleep_vec_v1"; raw = true; break;
    case SystemOperation::getrandom: name = "lang_sys_getrandom_vec_v1"; raw = true; break;
    default: return nullptr;
    }
    const auto signature = type(i.signature);
    const bool byte_path =
        operation == SystemOperation::fs_openat ||
        operation == SystemOperation::fs_mkdirat ||
        operation == SystemOperation::fs_unlinkat ||
        operation == SystemOperation::fs_fstatat ||
        operation == SystemOperation::fs_readlinkat ||
        operation == SystemOperation::fs_symlinkat;
    std::vector<llvm::Value *> actual;
    for (size_t a = 0; a < args.size(); ++a) {
      const auto parameter = signature.parameters[a].type;
      if (type(parameter).kind == hir::TypeKind::String) {
        actual.push_back(builder.CreateExtractValue(args[a], {0}));
        actual.push_back(builder.CreateExtractValue(args[a], {1}));
      } else if (byte_path &&
                 type(parameter).kind == hir::TypeKind::Vec) {
        // Descriptor-relative link operations borrow every Vec as a pointer
        // plus its current length. Names and link targets stay raw bytes;
        // readlinkat's buffer uses the same length as the kernel capacity.
        // A Vec descriptor stores the element pointer in field 5 and the
        // current length in field 1.
        actual.push_back(vec_field(args[a], 5, builder.getPtrTy()));
        actual.push_back(vec_field(args[a], 1, builder.getInt64Ty()));
      } else if (type(parameter).kind == hir::TypeKind::NominalStruct) {
        actual.push_back(element_storage(parameter, args[a]));
      } else actual.push_back(args[a]);
    }
    llvm::AllocaInst *out = nullptr;
    TypeId result_type{0};
    if (output) {
      result_type = type(i.type).type_args.at(0);
      out = storage(lower_type(result_type));
      start_lifetime(out);
      if (output_first) actual.insert(actual.begin(), out);
      else actual.push_back(out);
    }
    auto *status = runtime(name, builder.getInt64Ty(), actual);
    if (raw) {
      end_lifetime(out);
      return status;
    }
    auto *sys_res = stdlib_result(i.type, status, [&]() -> llvm::Value * {
      if (out) return builder.CreateLoad(lower_type(result_type), out);
      const auto success = type(i.type).type_args.at(0);
      if (type(success).kind == hir::TypeKind::Unit) return builder.getInt8(0);
      return builder.CreateIntCast(status, lower_type(success), signed_(type(success)));
    });
    end_lifetime(out);
    return sys_res;
  }

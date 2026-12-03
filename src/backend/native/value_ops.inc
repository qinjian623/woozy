  std::map<std::pair<TypeId, bool>, llvm::Function *> value_ops;
  std::map<std::pair<uint64_t, uint64_t>, llvm::GlobalVariable *> trait_vtables;
  std::map<uint64_t, llvm::Function *> trait_drop_fns, trait_clone_fns;
  llvm::Function *vec_retain_fast = nullptr, *vec_release_fast = nullptr;
  llvm::Function *text_retain_fast = nullptr, *text_release_fast = nullptr;
  llvm::Function *box_retain_fast = nullptr, *box_release_fast = nullptr;
  bool single_thread_vec_refs = false;
  std::vector<llvm::Value *> active;
  bool uses_thread_spawn() const {
    for (const auto &function : input.functions)
      for (const auto &block : function.blocks)
        for (const auto &instruction : block.instructions)
          if (instruction.system == hir::SystemOperation::thread_spawn)
            return true;
    return false;
  }
  llvm::AllocaInst *storage(llvm::Type *type, const char *name = "") {
    auto &entry = builder.GetInsertBlock()->getParent()->getEntryBlock();
    llvm::IRBuilder<> alloc(&entry, entry.begin());
    return alloc.CreateAlloca(type, nullptr, name);
  }
  void start_lifetime(llvm::AllocaInst *alloca_inst) {
    if (alloca_inst)
      builder.CreateLifetimeStart(alloca_inst);
  }
  void end_lifetime(llvm::AllocaInst *alloca_inst) {
    if (alloca_inst)
      builder.CreateLifetimeEnd(alloca_inst);
  }
  uint64_t stride(TypeId id) {
    auto size = module.getDataLayout().getTypeAllocSize(lower_type(id)).getFixedValue();
    return size ? size : 1;
  }
  llvm::Value *element_storage(TypeId id, llvm::Value *value,
                               llvm::AllocaInst *&scratch) {
    const bool empty =
        module.getDataLayout().getTypeAllocSize(lower_type(id)).getFixedValue() == 0;
    if (!scratch) {
      scratch = storage(empty ? builder.getInt8Ty() : lower_type(id));
      if (empty) builder.CreateStore(builder.getInt8(0), scratch);
    }
    if (!empty) builder.CreateStore(value, scratch);
    return scratch;
  }
  bool constant_vec_element(TypeId id) const {
    const auto kind = type(id).kind;
    return kind == hir::TypeKind::Bool ||
           kind == hir::TypeKind::SignedInt ||
           kind == hir::TypeKind::UnsignedInt ||
           kind == hir::TypeKind::Isize ||
           kind == hir::TypeKind::Usize ||
           kind == hir::TypeKind::Float;
  }
  // A lexically negative float literal is an fneg applied to ConstantFP.
  // Recognize only that pure operation for Vec storage; this is not general
  // constant evaluation. APFloat::changeSign preserves the payload and the
  // sign bit, including negative zero.
  llvm::Constant *constant_vec_value(llvm::Value *value) {
    if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(value))
      return constant;
    if (auto *constant = llvm::dyn_cast<llvm::ConstantFP>(value))
      return constant;
    auto *negate = llvm::dyn_cast<llvm::UnaryOperator>(value);
    if (!negate || negate->getOpcode() != llvm::Instruction::FNeg)
      return nullptr;
    auto *operand =
        llvm::dyn_cast<llvm::ConstantFP>(negate->getOperand(0));
    if (!operand) return nullptr;
    auto folded = operand->getValueAPF();
    folded.changeSign();
    return llvm::ConstantFP::get(context, folded);
  }
  // Constant scalars need no element cleanup or runtime evaluation. Copy the
  // table once, then publish the fully initialized element count.
  void constant_vec_init(llvm::Value *vec, TypeId element,
                         llvm::ArrayRef<llvm::Constant *> elements) {
    auto *element_type = lower_type(element);
    auto *array_type = llvm::ArrayType::get(element_type, elements.size());
    bool all_null = true;
    for (auto *value : elements) all_null = all_null && value->isNullValue();
    llvm::Constant *initializer =
        all_null ? llvm::ConstantAggregateZero::get(array_type)
                 : llvm::ConstantArray::get(array_type, elements);
    auto *data = new llvm::GlobalVariable(
        module, array_type, true, llvm::GlobalValue::PrivateLinkage,
        initializer, "vec.constants");
    data->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    data->setAlignment(module.getDataLayout().getABITypeAlign(array_type));

    auto *target = vec_field(vec, 5, builder.getPtrTy());
    auto bytes = module.getDataLayout().getTypeAllocSize(array_type).getFixedValue();
    vec_memory(builder.CreateMemCpy(target, llvm::MaybeAlign(1), data, data->getAlign(), bytes), false);
    vec_memory(builder.CreateStore(builder.getInt64(elements.size()),
                                   builder.CreateStructGEP(vec_type, vec, 2)), true);
  }
  llvm::Value *element_storage(TypeId id, llvm::Value *value) {
    llvm::AllocaInst *scratch = nullptr;
    return element_storage(id, value, scratch);
  }
  // A Function or Weak always owns a runtime reference (its environment/control
  // slot) even while the shared HIR classifier still treats Function as
  // trivial. Aggregates containing either must be copied/dropped field-wise.
  bool contains_function(TypeId id, std::set<uint64_t> &active,
                         unsigned depth) {
    if (depth > 64) return false;
    const auto &t = type(id);
    if (t.kind == hir::TypeKind::Function || t.kind == hir::TypeKind::Weak)
      return true;
    if (t.kind != hir::TypeKind::NominalStruct &&
        t.kind != hir::TypeKind::NominalEnum)
      return false;
    if (!active.insert(id.value).second) return false;
    if (t.kind == hir::TypeKind::NominalStruct) {
      for (auto field : aggregates.fields(id))
        if (contains_function(field.type, active, depth + 1)) {
          active.erase(id.value);
          return true;
        }
    } else {
      for (const auto &variant : aggregates.declaration(id).variants)
        for (auto field : aggregates.fields(id, variant.symbol))
          if (contains_function(field.type, active, depth + 1)) {
            active.erase(id.value);
            return true;
          }
    }
    active.erase(id.value);
    return false;
  }
  bool owning(TypeId id) {
    std::set<uint64_t> active;
    return hir::classify_value(input.hir.module(), id).needs_drop ||
           contains_function(id, active, 0);
  }
  // One static predicate decides compact versus Vec fallback for every Box
  // site: construction, copy/drop, Weak projection, get/set and GC. A compact
  // element is a non-empty source value made only of scalars and recursively
  // compact nominal structs/enums, with ABI alignment at most 8. This excludes
  // every owning/GC edge, Weak owner, function, handle and C value, so compact
  // pointers can never enter the ordinary Vec/GC machinery.
  bool compact_box_element(TypeId id, std::set<uint64_t> &active,
                           unsigned depth) {
    if (depth > 64) return false;
    const auto *found = aggregates.types.find(id);
    if (!found) return false;
    const auto kind = found->kind;
    if (kind == hir::TypeKind::NominalStruct ||
        kind == hir::TypeKind::NominalEnum) {
      if (!active.insert(id.value).second) return false;
      bool compact = true;
      if (kind == hir::TypeKind::NominalStruct) {
        for (auto field : aggregates.fields(id))
          if (!compact_box_element(field.type, active, depth + 1)) {
            compact = false;
            break;
          }
      } else {
        for (const auto &variant : aggregates.declaration(id).variants) {
          if (!compact) break;
          for (auto field : aggregates.fields(id, variant.symbol))
            if (!compact_box_element(field.type, active, depth + 1)) {
              compact = false;
              break;
            }
        }
      }
      active.erase(id.value);
      if (!compact) return false;
    } else if (kind != hir::TypeKind::Bool &&
               kind != hir::TypeKind::SignedInt &&
               kind != hir::TypeKind::UnsignedInt &&
               kind != hir::TypeKind::Float &&
               kind != hir::TypeKind::Isize &&
               kind != hir::TypeKind::Usize) {
      return false;
    }
    auto *layout = lower_type(id);
    if (!layout->isSized()) return false;
    const auto &data_layout = module.getDataLayout();
    const auto bytes = data_layout.getTypeAllocSize(layout);
    if (bytes.isScalable() || bytes.getFixedValue() == 0) return false;
    return data_layout.getABITypeAlign(layout).value() <= 8;
  }
  bool compact_box_element(TypeId id) {
    std::set<uint64_t> active;
    return compact_box_element(id, active, 0);
  }
  llvm::Value *runtime(const char *name, llvm::Type *result,
                       std::vector<llvm::Value *> args) {
    std::vector<llvm::Type *> types;
    for (auto *v : args) types.push_back(v->getType());
    auto callee = module.getOrInsertFunction(name, llvm::FunctionType::get(result, types, false));
    return builder.CreateCall(callee, args);
  }
  llvm::Function *vec_observer() {
    auto callee = module.getOrInsertFunction(
        "lang_vec_observe_v1",
        llvm::FunctionType::get(builder.getVoidTy(),
                                {builder.getInt32Ty(), builder.getPtrTy(),
                                 builder.getInt64Ty()}, false));
    auto *observer = llvm::cast<llvm::Function>(callee.getCallee());
    observer->setLinkage(llvm::GlobalValue::ExternalWeakLinkage);
    return observer;
  }
  llvm::GlobalVariable *single_thread_vec_marker() {
    constexpr auto name = "lang_vec_single_thread_inline_v1";
    auto *supported = module.getNamedGlobal(name);
    if (!supported)
      supported = new llvm::GlobalVariable(
          module, builder.getInt8Ty(), true,
          llvm::GlobalValue::ExternalWeakLinkage, nullptr, name);
    return supported;
  }
  // The Vec marker only claims the LangVec descriptor layout. String owners are
  // LangHandle objects, so their inline update needs a separate runtime
  // capability marker. It stays a weak optional declaration: an unmarked
  // runtime, including the hosted and threaded link modes, keeps the atomic
  // entry points.
  llvm::GlobalVariable *single_thread_owner_marker(bool box) {
    const auto name = box ? "lang_box_cell_single_thread_inline_v1"
                          : "lang_text_owner_single_thread_inline_v1";
    auto *supported = module.getNamedGlobal(name);
    if (!supported)
      supported = new llvm::GlobalVariable(
          module, builder.getInt8Ty(), true,
          llvm::GlobalValue::ExternalWeakLinkage, nullptr, name);
    return supported;
  }
  // The test-only Vec observer is a weak declaration. A null resolved address
  // means no observer is linked, so the common refcount updates can stay
  // inline. Any resolved observer, including a reentrant one, keeps the
  // pre-existing runtime path and therefore its exact event order. The
  // overflow cases also return to the runtime: retain at UINT64_MAX and
  // release at zero or at the final reference. Refcount 1 must stay with the
  // runtime's iteration check, reverse element drop and free.
  llvm::Value *vec_rc_requires_runtime() {
    auto *observer_decl = vec_observer();
    auto *null = llvm::ConstantPointerNull::get(builder.getPtrTy());
    auto *use_runtime = builder.CreateICmpNE(observer_decl, null);
    if (single_thread_vec_refs) {
      auto *supported = single_thread_vec_marker();
      // Unmarked runtimes and linked observers use the existing atomic entry.
      use_runtime = builder.CreateOr(use_runtime, builder.CreateICmpEQ(supported, null));
    }
    return use_runtime;
  }
  llvm::Function *vec_rc(bool retain) {
    auto *&cached = retain ? vec_retain_fast : vec_release_fast;
    if (cached) return cached;
    auto *fn = llvm::Function::Create(
        llvm::FunctionType::get(builder.getVoidTy(), {builder.getPtrTy()},
                                false),
        llvm::GlobalValue::InternalLinkage,
        retain ? "lang.vec.retain" : "lang.vec.release", module);
    cached = fn;
    llvm::IRBuilderBase::InsertPointGuard debug_guard(builder);
    builder.SetCurrentDebugLocation({});
    builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", fn));
    auto *vec = fn->getArg(0);
    auto runtime_fn = module.getOrInsertFunction(
        retain ? "lang_vec_retain_v1" : "lang_vec_release_v1",
        llvm::FunctionType::get(builder.getVoidTy(), {builder.getPtrTy()},
                                false));
    auto *fast = llvm::BasicBlock::Create(context, "fast", fn);
    auto *slow = llvm::BasicBlock::Create(context, "runtime", fn);
    auto *check = single_thread_vec_refs ? fast :
        llvm::BasicBlock::Create(context, "check", fn);
    auto *update = llvm::BasicBlock::Create(context, "update", fn);
    auto *done = llvm::BasicBlock::Create(context, "done", fn);
    builder.CreateCondBr(vec_rc_requires_runtime(), slow, fast);
    builder.SetInsertPoint(fast);
    auto *address = builder.CreateStructGEP(vec_type, vec, 0);
    auto *initial = builder.CreateLoad(builder.getInt64Ty(), address);
    initial->setAlignment(llvm::Align(8));
    vec_memory(initial, true);
    llvm::Value *refs = initial;
    llvm::PHINode *retry = nullptr;
    if (!single_thread_vec_refs) {
      initial->setAtomic(llvm::AtomicOrdering::Monotonic);
      builder.CreateBr(check);
      builder.SetInsertPoint(check);
      retry = builder.CreatePHI(builder.getInt64Ty(), 2);
      retry->addIncoming(initial, fast);
      refs = retry;
    }
    auto *defer =
        retain ? builder.CreateICmpEQ(
                     refs, llvm::ConstantInt::get(builder.getInt64Ty(),
                                                  llvm::APInt::getMaxValue(64)))
               : builder.CreateICmpULT(refs, builder.getInt64(2));
    builder.CreateCondBr(defer, slow, update);
    builder.SetInsertPoint(update);
    auto *next = retain ? builder.CreateAdd(refs, builder.getInt64(1))
                        : builder.CreateSub(refs, builder.getInt64(1));
    if (retry) {
      auto *exchange = builder.CreateAtomicCmpXchg(
          address, refs, next, llvm::Align(8),
          retain ? llvm::AtomicOrdering::Monotonic : llvm::AtomicOrdering::Release,
          llvm::AtomicOrdering::Monotonic);
      vec_memory(exchange, true);
      retry->addIncoming(builder.CreateExtractValue(exchange, 0), update);
      builder.CreateCondBr(builder.CreateExtractValue(exchange, 1), done, check);
    } else {
      vec_memory(builder.CreateStore(next, address), true);
      builder.CreateBr(done);
    }
    builder.SetInsertPoint(slow);
    builder.CreateCall(runtime_fn, {vec});
    builder.CreateBr(done);
    builder.SetInsertPoint(done);
    builder.CreateRetVoid();
    return fn;
  }
  // String owners are LangHandle objects allocated by runtime/native/text.cpp
  // with kind text and a nonnull destroy callback. Only a nonfinal refcount
  // update may stay inline: zero, overflow, the final release and every
  // invalid or foreign header still take the runtime entry point. That keeps
  // the existing release fence, Weak detach and destroy order unchanged. The
  // loads and stores below are plain, naturally aligned accesses and carry no
  // Vec TBAA tag, because a LangHandle is not a LangVec descriptor.
  //
  // LangHandleKind::text from runtime/native/handle.hpp; the runtime static
  // assertions pin sizeof, alignof and every used offset of that prefix.
  static constexpr uint64_t text_owner_kind = 5;
  llvm::Function *single_thread_owner_rc(bool retain, bool box = false) {
    auto *&cached = box ? (retain ? box_retain_fast : box_release_fast)
                        : (retain ? text_retain_fast : text_release_fast);
    if (cached) return cached;
    auto *fn = llvm::Function::Create(
        llvm::FunctionType::get(builder.getVoidTy(), {builder.getPtrTy()},
                                false),
        llvm::GlobalValue::InternalLinkage,
        box ? (retain ? "lang.box.retain" : "lang.box.release")
            : (retain ? "lang.text.retain" : "lang.text.release"), module);
    cached = fn;
    llvm::IRBuilderBase::InsertPointGuard debug_guard(builder);
    builder.SetCurrentDebugLocation({});
    builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", fn));
    auto *owner = fn->getArg(0);
    auto runtime_fn = module.getOrInsertFunction(
        retain ? "lang_handle_retain_v1" : "lang_handle_release_v1",
        llvm::FunctionType::get(builder.getVoidTy(), {builder.getPtrTy()},
                                false));
    auto *done = llvm::BasicBlock::Create(context, "text.done", fn);
    auto *null = llvm::ConstantPointerNull::get(builder.getPtrTy());
    auto *validate = box ? nullptr :
        llvm::BasicBlock::Create(context, "text.validate", fn);
    auto *inspect = llvm::BasicBlock::Create(context, "text.inspect", fn);
    auto *update = llvm::BasicBlock::Create(context, "text.update", fn);
    auto *slow = llvm::BasicBlock::Create(context, "text.runtime", fn);
    // The caller has already proved the owner nonnull for the null literal
    // no-op. A linked Vec observer or an unmarked runtime keeps the runtime
    // path.
    auto *blocked = builder.CreateOr(
        builder.CreateICmpNE(vec_observer(), null),
        builder.CreateICmpEQ(single_thread_owner_marker(box), null));
    if (box) {
      // BoxCell is a sealed compiler-private type, and the closed executable
      // has no foreign producers. Its constructor and Weak upgrade both
      // supply the exact marked LangHandle prefix. Null still reaches the
      // runtime error path, and the final release uses the normal callback.
      blocked = builder.CreateOr(blocked, builder.CreateICmpEQ(owner, null));
      builder.CreateCondBr(blocked, slow, inspect);
    } else {
      builder.CreateCondBr(blocked, slow, validate);
      builder.SetInsertPoint(validate);
      // Keep the original validation for String owners.
      auto *kind = builder.CreateLoad(
          builder.getInt64Ty(), builder.CreateStructGEP(handle_type, owner, 1));
      kind->setAlignment(llvm::Align(8));
      auto *destroy = builder.CreateLoad(
          builder.getPtrTy(), builder.CreateStructGEP(handle_type, owner, 2));
      auto *well_formed = builder.CreateAnd(
          builder.CreateICmpEQ(kind, builder.getInt64(text_owner_kind)),
          builder.CreateICmpNE(destroy, null));
      builder.CreateCondBr(well_formed, inspect, slow);
    }
    builder.SetInsertPoint(inspect);
    auto *address = builder.CreateStructGEP(handle_type, owner, 0);
    auto *refs = builder.CreateLoad(builder.getInt64Ty(), address);
    refs->setAlignment(llvm::Align(8));
    // Retain accepts 1..UINT64_MAX-1 and release accepts 2..UINT64_MAX. The
    // runtime keeps its panic on zero and its final-release work.
    auto *defer = retain
        ? builder.CreateICmpUGE(
              builder.CreateSub(refs, builder.getInt64(1)),
              builder.getInt64(UINT64_MAX - 1))
        : builder.CreateICmpULT(refs, builder.getInt64(2));
    builder.CreateCondBr(defer, slow, update);
    builder.SetInsertPoint(update);
    auto *next = retain ? builder.CreateAdd(refs, builder.getInt64(1))
                        : builder.CreateSub(refs, builder.getInt64(1));
    auto *store = builder.CreateStore(next, address);
    store->setAlignment(llvm::Align(8));
    builder.CreateBr(done);
    builder.SetInsertPoint(slow);
    builder.CreateCall(runtime_fn, {owner});
    builder.CreateBr(done);
    builder.SetInsertPoint(done);
    builder.CreateRetVoid();
    return fn;
  }
  llvm::Function *value_op(TypeId id, bool copy) {
    auto key = std::pair{id, copy};
    if (auto it = value_ops.find(key); it != value_ops.end()) return it->second;
    auto *fn = llvm::Function::Create(
        llvm::FunctionType::get(builder.getVoidTy(), {builder.getPtrTy()}, false),
        llvm::GlobalValue::InternalLinkage,
        std::string(copy ? "lang.copy." : "lang.drop.") + std::to_string(id.value), module);
    value_ops.emplace(key, fn);
    llvm::IRBuilderBase::InsertPointGuard debug_guard(builder);
    builder.SetCurrentDebugLocation({});
    builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", fn));
    auto *address = fn->getArg(0);
    auto t = type(id);
    if (t.kind == hir::TypeKind::Vec) {
      auto *value = builder.CreateLoad(builder.getPtrTy(), address);
      builder.CreateCall(vec_rc(copy), {value});
    } else if (t.kind == hir::TypeKind::Function) {
      auto *value = builder.CreateLoad(fn_type, address);
      auto *env = builder.CreateExtractValue(value, {1});
      auto *present = llvm::BasicBlock::Create(context, "fn.env", fn);
      auto *done = llvm::BasicBlock::Create(context, "fn.done", fn);
      builder.CreateCondBr(
          builder.CreateICmpNE(env,
                               llvm::ConstantPointerNull::get(
                                   builder.getPtrTy())),
          present, done);
      builder.SetInsertPoint(present);
      builder.CreateCall(
          module.getOrInsertFunction(
              copy ? "lang_vec_retain_v1" : "lang_vec_release_v1",
              llvm::FunctionType::get(builder.getVoidTy(),
                                      {builder.getPtrTy()}, false)),
          {env});
      builder.CreateBr(done);
      builder.SetInsertPoint(done);
    } else if (t.kind == hir::TypeKind::Weak) {
      auto *value = builder.CreateLoad(weak_type, address);
      auto *control = builder.CreateExtractValue(value, {0});
      auto *present = llvm::BasicBlock::Create(context, "weak.control", fn);
      auto *done = llvm::BasicBlock::Create(context, "weak.done", fn);
      builder.CreateCondBr(
          builder.CreateICmpNE(control,
                               llvm::ConstantPointerNull::get(
                                   builder.getPtrTy())),
          present, done);
      builder.SetInsertPoint(present);
      builder.CreateCall(
          module.getOrInsertFunction(
              copy ? "lang_weak_retain_v1" : "lang_weak_release_v1",
              llvm::FunctionType::get(builder.getVoidTy(),
                                      {builder.getPtrTy()}, false)),
          {control});
      builder.CreateBr(done);
      builder.SetInsertPoint(done);
    } else if (t.kind == hir::TypeKind::Slice) {
      // The storage already holds a live 24-byte descriptor for copy; drop
      // clears it before ending the pin and releasing the strong reference.
      slice_owner_call(copy ? "copy" : "drop", {address});
    } else if (t.kind == hir::TypeKind::String) {
      auto *value = builder.CreateLoad(lower_type(id), address);
      auto *owner = builder.CreateExtractValue(value, {3});
      auto *present = llvm::BasicBlock::Create(context, "text.owner", fn);
      auto *done = llvm::BasicBlock::Create(context, "text.done", fn);
      builder.CreateCondBr(builder.CreateICmpNE(owner,
          llvm::ConstantPointerNull::get(builder.getPtrTy())), present, done);
      builder.SetInsertPoint(present);
      if (single_thread_vec_refs)
        builder.CreateCall(single_thread_owner_rc(copy), {owner});
      else
        runtime(copy ? "lang_handle_retain_v1" : "lang_handle_release_v1",
                builder.getVoidTy(), {owner});
      builder.CreateBr(done);
      builder.SetInsertPoint(done);
    } else if (t.kind == hir::TypeKind::ThreadHandle ||
               t.kind == hir::TypeKind::MutexHandle ||
               t.kind == hir::TypeKind::CondvarHandle ||
               t.kind == hir::TypeKind::AtomicI64Handle || t.kind == hir::TypeKind::IpcHandle) {
      runtime(copy ? "lang_handle_retain_v1" : "lang_handle_release_v1",
              builder.getVoidTy(), {builder.CreateLoad(builder.getPtrTy(), address)});
    } else if (t.kind == hir::TypeKind::Task) {
      // A Task handle owns one executor reference. Copies retain it and every
      // owning slot releases exactly once; the promise value stays alive until
      // the last handle is gone, independent of how often it was awaited.
      runtime(copy ? "lang_async_task_retain_v1" : "lang_async_task_release_v1",
              builder.getVoidTy(),
              {builder.CreateLoad(builder.getPtrTy(), address)});
    } else if (t.kind == hir::TypeKind::CForeignResource) {
      const auto &decl = input.hir.module().resolved->project->c_type(t.c_type);
      if (decl.registration && copy)
        unsupported("managed registration resource is move-only");
      auto *value = builder.CreateLoad(builder.getPtrTy(), address);
      if (copy) {
        if (decl.retain_symbol.empty())
          unsupported("C resource has no retain_symbol and cannot be copied");
        builder.CreateCall(module.getOrInsertFunction(
            cffi::retain_symbol(t.c_type),
            llvm::FunctionType::get(builder.getVoidTy(), {builder.getPtrTy()}, false)), {value});
      } else {
        used_c_resources.insert(t.c_type);
        builder.CreateCall(module.getOrInsertFunction(
            cffi::release_symbol(t.c_type),
            llvm::FunctionType::get(builder.getVoidTy(), {builder.getPtrTy()}, false)), {value});
      }
    } else if (t.kind == hir::TypeKind::TraitObject) {
      auto *value = builder.CreateLoad(dyn_type, address);
      auto *data = builder.CreateExtractValue(value, {0});
      auto *vtable = builder.CreateExtractValue(value, {1});
      auto *slot = builder.CreateGEP(
          builder.getPtrTy(), vtable,
          builder.getInt32(copy ? 1u : 0u));
      auto *callback = builder.CreateLoad(builder.getPtrTy(), slot);
      if (copy) {
        auto *clone =
            builder.CreateCall(llvm::FunctionType::get(builder.getPtrTy(),
                                                       {builder.getPtrTy()},
                                                       false),
                               callback, {data});
        auto *next = builder.CreateInsertValue(value, clone, {0});
        builder.CreateStore(next, address);
      } else {
        builder.CreateCall(
            llvm::FunctionType::get(builder.getVoidTy(), {builder.getPtrTy()},
                                    false),
            callback, {data});
      }
    } else if (t.kind == hir::TypeKind::BoxCell) {
      if (t.type_args.size() != 1)
        fail("Box cell ownership requires one element type");
      auto *value = builder.CreateLoad(builder.getPtrTy(), address);
      if (compact_box_element(t.type_args[0])) {
        if (single_thread_vec_refs)
          builder.CreateCall(single_thread_owner_rc(copy, true), {value});
        else
          runtime(copy ? "lang_handle_retain_v1" : "lang_handle_release_v1",
                  builder.getVoidTy(), {value});
      } else {
        builder.CreateCall(vec_rc(copy), {value});
      }
    } else if (t.kind == hir::TypeKind::NominalStruct) {
      auto fields = aggregates.fields(id);
      for (size_t n = 0; n < fields.size(); ++n) {
        size_t p = copy ? n : fields.size() - 1 - n;
        if (owning(fields[p].type))
          builder.CreateCall(value_op(fields[p].type, copy),
                             {builder.CreateStructGEP(lower_type(id), address, p)});
      }
    } else if (t.kind == hir::TypeKind::NominalEnum) {
      auto *tag = builder.CreateLoad(builder.getInt32Ty(),
                                    builder.CreateStructGEP(lower_type(id), address, 0));
      auto *done = llvm::BasicBlock::Create(context, "done", fn);
      auto *dispatch = builder.CreateSwitch(tag, done);
      const auto &variants = aggregates.declaration(id).variants;
      for (size_t v = 0; v < variants.size(); ++v) {
        auto *body = llvm::BasicBlock::Create(context, "payload", fn);
        dispatch->addCase(builder.getInt32(v), body); builder.SetInsertPoint(body);
        auto fields = aggregates.fields(id, variants[v].symbol);
        auto *layout = llvm::cast<llvm::StructType>(lower_type(id));
        const auto slot = enum_payload_slot(id, v);
        auto *payload = builder.CreateStructGEP(layout, address, slot);
        auto *payload_type = layout->getElementType(slot);
        for (size_t n = 0; n < fields.size(); ++n) {
          size_t p = copy ? n : fields.size() - 1 - n;
          if (owning(fields[p].type))
            builder.CreateCall(value_op(fields[p].type, copy),
                               {builder.CreateStructGEP(payload_type, payload, p)});
        }
        builder.CreateBr(done);
      }
      builder.SetInsertPoint(done);
    }
    builder.CreateRetVoid(); return fn;
  }
  llvm::Function *trait_box_op(TypeId concrete, bool clone) {
    auto &cache = clone ? trait_clone_fns : trait_drop_fns;
    if (auto it = cache.find(concrete.value); it != cache.end())
      return it->second;
    auto *fn = llvm::Function::Create(
        llvm::FunctionType::get(
            clone ? static_cast<llvm::Type *>(builder.getPtrTy())
                  : static_cast<llvm::Type *>(builder.getVoidTy()),
            {builder.getPtrTy()}, false),
        llvm::GlobalValue::InternalLinkage,
        std::string(clone ? "lang.trait.clone." : "lang.trait.drop.") +
            std::to_string(concrete.value),
        module);
    cache.emplace(concrete.value, fn);
    llvm::IRBuilderBase::InsertPointGuard debug_guard(builder);
    builder.SetCurrentDebugLocation({});
    builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", fn));
    auto *data = fn->getArg(0);
    auto *call = runtime(clone ? "lang_trait_box_clone_v1"
                              : "lang_trait_box_release_v1",
                         clone ? static_cast<llvm::Type *>(builder.getPtrTy())
                               : static_cast<llvm::Type *>(builder.getVoidTy()),
                         {data});
    if (clone)
      builder.CreateRet(call);
    else
      builder.CreateRetVoid();
    return fn;
  }
  llvm::Function *trait_method_thunk(TypeId dyn, TypeId concrete,
                                     SymbolId target) {
    const auto *hf = hir_functions.at(target);
    const auto target_sig = type(hf->signature);
    std::vector<llvm::Type *> parameters{builder.getPtrTy()};
    for (size_t i = 1; i < target_sig.parameters.size(); ++i)
      parameters.push_back(lower_type(target_sig.parameters[i].type));
    auto *fn = llvm::Function::Create(
        llvm::FunctionType::get(lower_type(target_sig.result), parameters,
                                false),
        llvm::GlobalValue::InternalLinkage,
        "lang.trait.method." + std::to_string(dyn.value) + "." +
            std::to_string(concrete.value) + "." +
            std::to_string(target.value),
        module);
    llvm::IRBuilderBase::InsertPointGuard debug_guard(builder);
    builder.SetCurrentDebugLocation({});
    builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", fn));
    auto *data = fn->getArg(0);
    auto *loaded = builder.CreateLoad(lower_type(concrete), data);
    llvm::Value *receiver = loaded;
    llvm::AllocaInst *receiver_copy = nullptr;
    if (owning(concrete)) {
      receiver_copy = storage(lower_type(concrete));
      builder.CreateStore(loaded, receiver_copy);
      builder.CreateCall(value_op(concrete, true), {receiver_copy});
      receiver = builder.CreateLoad(lower_type(concrete), receiver_copy);
    }
    std::vector<llvm::Value *> actual{receiver};
    for (unsigned i = 1; i < fn->arg_size(); ++i)
      actual.push_back(fn->getArg(i));
    auto *result = builder.CreateCall(functions.at(target), actual);
    if (receiver_copy)
      builder.CreateCall(value_op(concrete, false), {receiver_copy});
    builder.CreateRet(result);
    return fn;
  }
  llvm::GlobalVariable *
  trait_vtable(TypeId dyn, TypeId concrete,
               const std::vector<SymbolId> &methods) {
    auto key = std::pair<uint64_t, uint64_t>{dyn.value, concrete.value};
    if (auto it = trait_vtables.find(key); it != trait_vtables.end())
      return it->second;
    const auto *tr = [&]() -> const hir::TraitDecl * {
      for (const auto &candidate : input.hir.module().traits)
        if (candidate.symbol == type(dyn).declaration)
          return &candidate;
      return nullptr;
    }();
    if (!tr || tr->methods.size() != methods.size())
      fail("trait object vtable has no matching trait declaration");
    std::vector<llvm::Type *> fields(2 + methods.size(), builder.getPtrTy());
    auto *layout = llvm::StructType::create(
        context, fields,
        "lang.trait.vtable." + std::to_string(dyn.value) + "." +
            std::to_string(concrete.value));
    std::vector<llvm::Constant *> entries;
    entries.push_back(llvm::ConstantExpr::getBitCast(
        trait_box_op(concrete, false), builder.getPtrTy()));
    entries.push_back(llvm::ConstantExpr::getBitCast(
        trait_box_op(concrete, true), builder.getPtrTy()));
    for (auto target : methods)
      entries.push_back(llvm::ConstantExpr::getBitCast(
          trait_method_thunk(dyn, concrete, target), builder.getPtrTy()));
    auto *table = new llvm::GlobalVariable(
        module, layout, true, llvm::GlobalValue::PrivateLinkage,
        llvm::ConstantStruct::get(layout, entries),
        "lang.trait.vtable.data." + std::to_string(dyn.value) + "." +
            std::to_string(concrete.value));
    table->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    trait_vtables.emplace(key, table);
    return table;
  }
  llvm::Value *copy_value(TypeId id, llvm::Value *value) {
    if (owning(id)) {
      auto *address = storage(lower_type(id)); builder.CreateStore(value, address);
      builder.CreateCall(value_op(id, true), {address});
    }
    return value;
  }
  void destroy_slot(size_t slot, TypeId type) {
    auto *fn = builder.GetInsertBlock()->getParent();
    auto *drop = llvm::BasicBlock::Create(context, "destroy.live", fn);
    auto *done = llvm::BasicBlock::Create(context, "destroy.done", fn);
    builder.CreateCondBr(builder.CreateLoad(builder.getInt1Ty(), active.at(slot)), drop, done);
    builder.SetInsertPoint(drop);
    builder.CreateStore(builder.getFalse(), active.at(slot));
    builder.CreateCall(value_op(type, false), {slots.at(slot)});
    builder.CreateBr(done); builder.SetInsertPoint(done);
  }
  llvm::Value *checked_index(llvm::Value *index, TypeId id, SourceSpan source, uint32_t cause) {
    auto *wide = builder.CreateIntCast(index, builder.getIntNTy(65), signed_(type(id)));
    auto *bad = builder.CreateOr(
        builder.CreateICmpSLT(wide, llvm::ConstantInt::get(wide->getType(), 0)),
        builder.CreateICmpUGT(wide, llvm::ConstantInt::get(context, llvm::APInt::getMaxValue(64).zext(65))));
    guard(bad, cause, source);
    return builder.CreateIntCast(wide, builder.getInt64Ty(), false);
  }

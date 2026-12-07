  // Source-level automatic cycle collection (MEM02).
  //
  // Native structs/enums are inline values, so the only heap objects this
  // backend owns are LangVec descriptors (including closure environments).
  // A Vec is registered only when its element type can contain a strong edge
  // to another heap object. Numeric/scalar Vecs and Vecs containing only
  // strings, handles, Weak, or foreign resources are never registered.
  //
  // The trace callback walks only the initialized prefix and reports one
  // direct edge per owning field. It never descends into a Vec target: that
  // target has its own registered trace callback. clear is the runtime's
  // established LangVec clear, which publishes the empty prefix before it
  // drops old owners. retain/release are the ordinary Vec strong operations,
  // and the final release already unregisters the object before payload drop.
  std::map<std::string, llvm::Function *> gc_trace_functions;
  std::map<std::string, llvm::GlobalVariable *> gc_ops_globals;
  llvm::StructType *gc_ops_record = nullptr;
  llvm::Function *gc_invalidate_callback = nullptr;
  // True only when this compiled module can actually register a GC graph
  // node. The main wrapper uses it to skip lang_gc_program_init_v1 (and its
  // world/registry allocation) for pure string/scalar-Vec programs. Every GC
  // registration entry point must route through gc_register_object or set this
  // flag explicitly. A future Task FrameGcOps generator that emits
  // lang_gc_program_register_v1 must set gc_program_required too.
  bool gc_program_required = false;
  // Layered optimization capabilities:
  // - closed_layout_world: whole standalone O2 executable with no foreign ABI
  //   boundary (target-independent, safe alongside async functions).
  // - closed_gc_world: non-async Linux ELF closed world permitting whole-program
  //   acyclic GC elimination and weak-observer runtime probes.
  bool closed_layout_world = false;
  bool closed_gc_world = false;
  bool gc_only_acyclic_vecs = true;
  std::set<uint64_t> gc_acyclic_types;
  std::vector<llvm::LoadInst *> gc_poll_loads;
  llvm::GlobalVariable *gc_free_vec_move = nullptr;

  bool gc_controller_unneeded() const {
    return closed_gc_world && gc_only_acyclic_vecs;
  }

  struct GcFreeVecBlocks {
    llvm::BasicBlock *fallback;
    llvm::BasicBlock *done;
  };

  llvm::Value *gc_free_vec_allowed() {
    // A later function may register a graph. Finalize the constant after
    // emission rather than treating the registrations seen so far as complete.
    if (!gc_free_vec_move)
      gc_free_vec_move = new llvm::GlobalVariable(module, builder.getInt1Ty(), true,
          llvm::GlobalValue::PrivateLinkage, builder.getFalse(), "lang.vec.gc_free_move");
    return builder.CreateLoad(builder.getInt1Ty(), gc_free_vec_move);
  }

  llvm::Value *gc_free_vec_local_allowed() {
    // A local typed publication needs the linked runtime's proven single-thread
    // Vec layout and must not be observable by the test-only weak observer.
    // vec_rc_requires_runtime() is the existing positive proof of both
    // conditions; reuse it rather than adding a second marker.
    return builder.CreateNot(vec_rc_requires_runtime());
  }

  GcFreeVecBlocks gc_free_vec_begin(llvm::Value *eligible = nullptr,
                                    bool whole_program = true) {
    auto *allowed =
        whole_program ? gc_free_vec_allowed() : builder.getTrue();
    auto *function = builder.GetInsertBlock()->getParent();
    auto *fast = llvm::BasicBlock::Create(context, "vec.move.typed", function);
    auto *fallback = llvm::BasicBlock::Create(context, "vec.move.runtime", function);
    auto *done = llvm::BasicBlock::Create(context, "vec.move.done", function);
    if (eligible) allowed = builder.CreateAnd(allowed, eligible);
    builder.CreateCondBr(allowed, fast, fallback);
    builder.SetInsertPoint(fast);
    return {fallback, done};
  }

  template <typename Fast, typename Fallback>
  llvm::Value *emit_gc_free_vec_move(Fast fast_path, Fallback fallback_path,
                                    llvm::Value *eligible = nullptr,
                                    bool whole_program = true) {
    const auto blocks = gc_free_vec_begin(eligible, whole_program);
    auto *typed_value = fast_path();
    auto *typed_end = builder.GetInsertBlock();
    builder.CreateBr(blocks.done);
    builder.SetInsertPoint(blocks.fallback);
    auto *runtime_value = fallback_path();
    auto *runtime_end = builder.GetInsertBlock();
    builder.CreateBr(blocks.done);
    builder.SetInsertPoint(blocks.done);
    auto *result = builder.CreatePHI(typed_value->getType(), 2);
    result->addIncoming(typed_value, typed_end);
    result->addIncoming(runtime_value, runtime_end);
    return result;
  }

  // True only when the concrete ownership graph reachable from id has no type
  // cycle. Vec/struct/enum members are followed; every other type that the GC
  // can trace through is a conservative "not proven" result. Cache successful
  // proofs so shared DAG nodes are not traversed repeatedly.
  bool gc_type_graph_acyclic(TypeId id) {
    std::set<uint64_t> active;
    return gc_type_graph_acyclic(id, active, 0);
  }
  bool gc_type_graph_acyclic(TypeId id, std::set<uint64_t> &active,
                             unsigned depth) {
    if (depth > 64) return false;
    if (active.count(id.value)) return false;
    if (gc_acyclic_types.contains(id.value)) return true;
    const auto *found = aggregates.types.find(id);
    if (!found) return false;
    const auto kind = found->kind;
    switch (kind) {
    case hir::TypeKind::Unit:
    case hir::TypeKind::Bool:
    case hir::TypeKind::SignedInt:
    case hir::TypeKind::UnsignedInt:
    case hir::TypeKind::Float:
    case hir::TypeKind::String:
    case hir::TypeKind::Isize:
    case hir::TypeKind::Usize:
    case hir::TypeKind::Weak:
    case hir::TypeKind::ThreadHandle:
    case hir::TypeKind::MutexHandle:
    case hir::TypeKind::CondvarHandle:
    case hir::TypeKind::AtomicI64Handle:
    case hir::TypeKind::IpcHandle:
      return true;
    case hir::TypeKind::Vec: {
      if (found->type_args.size() != 1) return false;
      const auto element = found->type_args[0];
      active.insert(id.value);
      const bool acyclic =
          gc_type_graph_acyclic(element, active, depth + 1);
      active.erase(id.value);
      if (acyclic) gc_acyclic_types.insert(id.value);
      return acyclic;
    }
    case hir::TypeKind::BoxCell: {
      if (found->type_args.size() != 1) return false;
      if (compact_box_element(found->type_args[0])) return true;
      active.insert(id.value);
      const bool acyclic =
          gc_type_graph_acyclic(found->type_args[0], active, depth + 1);
      active.erase(id.value);
      if (acyclic) gc_acyclic_types.insert(id.value);
      return acyclic;
    }
    case hir::TypeKind::NominalStruct:
    case hir::TypeKind::NominalEnum: {
      active.insert(id.value);
      bool acyclic = true;
      if (kind == hir::TypeKind::NominalStruct) {
        for (auto field : aggregates.fields(id))
          if (!gc_type_graph_acyclic(field.type, active, depth + 1)) {
            acyclic = false;
            break;
          }
      } else {
        for (const auto &variant : aggregates.declaration(id).variants) {
          if (!acyclic) break;
          for (auto field : aggregates.fields(id, variant.symbol))
            if (!gc_type_graph_acyclic(field.type, active, depth + 1)) {
              acyclic = false;
              break;
            }
        }
      }
      active.erase(id.value);
      if (acyclic) gc_acyclic_types.insert(id.value);
      return acyclic;
    }
    default:
      return false;
    }
  }

  bool has_strong_edge(TypeId id) {
    std::set<uint64_t> active;
    return has_strong_edge(id, active, 0);
  }
  bool has_strong_edge(TypeId id, std::set<uint64_t> &active, unsigned depth) {
    if (depth > 64) return true; // Conservative: register rather than miss.
    const auto &t = type(id);
    switch (t.kind) {
    case hir::TypeKind::Vec:
    case hir::TypeKind::Function:
    case hir::TypeKind::Slice:
    // A Task owns a Future that can, in turn, own a frame/promise edge back to
    // this object (including its own result/error). The executor's kActive
    // reference is an external root and is never part of this static edge.
    case hir::TypeKind::Task:
      return true;
    case hir::TypeKind::TraitObject:
      // The trait box is itself a one-element Vec registered under its
      // descriptor address; tracing it reaches the boxed concrete value.
      return true;
    case hir::TypeKind::BoxCell: {
      if (t.type_args.size() != 1) return true;
      // A compact cell is a closed fixed value with no managed edge. The
      // non-compact fallback is the original one-element LangVec descriptor,
      // so it must keep the original Vec conservative rule: always report a
      // strong edge so the collector registers and traces it. Recursing into
      // the element here would stop at the already-active recursive Link and
      // incorrectly turn a pure fallback cycle into an unregistered leaf.
      return !compact_box_element(t.type_args[0]);
    }
    case hir::TypeKind::NominalStruct:
    case hir::TypeKind::NominalEnum: {
      if (!active.insert(id.value).second) return false;
      bool found = false;
      if (t.kind == hir::TypeKind::NominalStruct) {
        for (auto field : aggregates.fields(id))
          if (has_strong_edge(field.type, active, depth + 1)) {
            found = true;
            break;
          }
      } else {
        for (const auto &variant : aggregates.declaration(id).variants) {
          if (found) break;
          for (auto field : aggregates.fields(id, variant.symbol))
            if (has_strong_edge(field.type, active, depth + 1)) {
              found = true;
              break;
            }
        }
      }
      active.erase(id.value);
      return found;
    }
    default:
      return false;
    }
  }
  // True only for a type whose complete drop is generated from the backend's
  // built-in scalar, String, Weak, and handle operations. Graph-carrying
  // kinds, C foreign resources, unknown kinds, depth overflow, and type cycles
  // are all rejected. This is the positive domain proof paired with the
  // existing has_strong_edge predicate; it is never used as a negated
  // "unknown means graph-free" test.
  bool gc_builtin_drop_without_graph(TypeId id) {
    if (!aggregates.types.find(id)) return false;
    if (has_strong_edge(id)) return false;
    std::set<uint64_t> active;
    return gc_builtin_drop_without_graph(id, active, 0);
  }
  bool gc_builtin_drop_without_graph(TypeId id,
                                     std::set<uint64_t> &active,
                                     unsigned depth) {
    if (depth > 64 || !active.insert(id.value).second) return false;
    const auto *found = aggregates.types.find(id);
    if (!found) {
      active.erase(id.value);
      return false;
    }
    bool builtin = false;
    switch (found->kind) {
    case hir::TypeKind::Unit:
    case hir::TypeKind::Bool:
    case hir::TypeKind::SignedInt:
    case hir::TypeKind::UnsignedInt:
    case hir::TypeKind::Float:
    case hir::TypeKind::String:
    case hir::TypeKind::Isize:
    case hir::TypeKind::Usize:
    case hir::TypeKind::Weak:
    case hir::TypeKind::ThreadHandle:
    case hir::TypeKind::MutexHandle:
    case hir::TypeKind::CondvarHandle:
    case hir::TypeKind::AtomicI64Handle:
    case hir::TypeKind::IpcHandle:
      builtin = true;
      break;
    case hir::TypeKind::BoxCell:
      builtin = found->type_args.size() == 1 &&
                compact_box_element(found->type_args[0]);
      break;
    case hir::TypeKind::NominalStruct:
    case hir::TypeKind::NominalEnum: {
      builtin = true;
      if (found->kind == hir::TypeKind::NominalStruct) {
        for (auto field : aggregates.fields(id))
          if (!gc_builtin_drop_without_graph(field.type, active, depth + 1)) {
            builtin = false;
            break;
          }
      } else {
        for (const auto &variant : aggregates.declaration(id).variants) {
          if (!builtin) break;
          for (auto field : aggregates.fields(id, variant.symbol))
            if (!gc_builtin_drop_without_graph(field.type, active, depth + 1)) {
              builtin = false;
              break;
            }
        }
      }
      break;
    }
    default:
      builtin = false;
      break;
    }
    active.erase(id.value);
    return builtin;
  }
  llvm::FunctionType *gc_trace_type() {
    return llvm::FunctionType::get(
        builder.getVoidTy(),
        {builder.getPtrTy(), builder.getPtrTy(), builder.getPtrTy()}, false);
  }
  void gc_visitor_call(llvm::Value *target, llvm::Value *visitor,
                       llvm::Value *visit_context) {
    auto *fn = builder.GetInsertBlock()->getParent();
    auto *present = llvm::BasicBlock::Create(context, "gc.edge", fn);
    auto *done = llvm::BasicBlock::Create(context, "gc.edge.done", fn);
    builder.CreateCondBr(
        builder.CreateICmpNE(target, llvm::ConstantPointerNull::get(
                                         builder.getPtrTy())),
        present, done);
    builder.SetInsertPoint(present);
    builder.CreateCall(
        llvm::FunctionType::get(builder.getVoidTy(),
                                {builder.getPtrTy(), builder.getPtrTy()}, false),
        visitor, {target, visit_context});
    builder.CreateBr(done);
    builder.SetInsertPoint(done);
  }
  // Emit tracing for one value in storage. Only direct owned edges are
  // reported; nested Vec targets are separate registered objects.
  void gc_trace_value(TypeId id, llvm::Value *address, llvm::Value *visitor,
                      llvm::Value *visit_context) {
    const auto &t = type(id);
    switch (t.kind) {
    case hir::TypeKind::Vec:
      gc_visitor_call(builder.CreateLoad(builder.getPtrTy(), address), visitor,
                      visit_context);
      return;
    case hir::TypeKind::BoxCell:
      if (t.type_args.size() == 1 && compact_box_element(t.type_args[0]))
        return;
      gc_visitor_call(builder.CreateLoad(builder.getPtrTy(), address), visitor,
                      visit_context);
      return;
    case hir::TypeKind::Function: {
      auto *value = builder.CreateLoad(fn_type, address);
      gc_visitor_call(builder.CreateExtractValue(value, {1}), visitor, visit_context);
      return;
    }
    case hir::TypeKind::Slice: {
      auto *owner = builder.CreateLoad(
          builder.getPtrTy(), builder.CreateStructGEP(slice_type, address, 0));
      gc_visitor_call(owner, visitor, visit_context);
      return;
    }
    case hir::TypeKind::TraitObject: {
      auto *fat = builder.CreateLoad(dyn_type, address);
      auto *data = builder.CreateExtractValue(fat, {0});
      auto *owner = runtime("lang_trait_box_target_v1",
                            builder.getPtrTy(), {data});
      gc_visitor_call(owner, visitor, visit_context);
      return;
    }
    case hir::TypeKind::Task:
      // The Future is the registered graph node. A source Task handle owns one
      // executor reference; the runtime reports its own await links.
      gc_visitor_call(builder.CreateLoad(builder.getPtrTy(), address), visitor,
                      visit_context);
      return;
    case hir::TypeKind::NominalStruct: {
      auto fields = aggregates.fields(id);
      for (size_t n = 0; n < fields.size(); ++n)
        if (has_strong_edge(fields[n].type))
          gc_trace_value(fields[n].type,
                         builder.CreateStructGEP(lower_type(id), address, n),
                         visitor, visit_context);
      return;
    }
    case hir::TypeKind::NominalEnum: {
      const auto &variants = aggregates.declaration(id).variants;
      auto *layout = llvm::cast<llvm::StructType>(lower_type(id));
      auto *tag = builder.CreateLoad(
          builder.getInt32Ty(), builder.CreateStructGEP(layout, address, 0));
      auto *fn = builder.GetInsertBlock()->getParent();
      auto *done = llvm::BasicBlock::Create(context, "gc.enum.done", fn);
      auto *dispatch = builder.CreateSwitch(tag, done, variants.size());
      for (size_t v = 0; v < variants.size(); ++v) {
        auto *body = llvm::BasicBlock::Create(context, "gc.enum.payload", fn);
        dispatch->addCase(builder.getInt32(v), body);
        builder.SetInsertPoint(body);
        auto fields = aggregates.fields(id, variants[v].symbol);
        const auto slot = enum_payload_slot(id, v);
        auto *payload = builder.CreateStructGEP(layout, address, slot);
        auto *payload_type = layout->getElementType(slot);
        for (size_t n = 0; n < fields.size(); ++n)
          if (has_strong_edge(fields[n].type))
            gc_trace_value(fields[n].type,
                           builder.CreateStructGEP(payload_type, payload, n),
                           visitor, visit_context);
        builder.CreateBr(done);
      }
      builder.SetInsertPoint(done);
      return;
    }
    default:
      return;
    }
  }
  // A regular Vec descriptor containing only scalar values never registers.
  // Inline single-field wrappers contain the same descriptor at offset zero.
  bool gc_external_vec_leaf(TypeId id) {
    for (;;) {
      const auto &t = type(id);
      // A compact cell is not a LangVec and must never be read by the Vec
      // leaf-shape proof. The fallback is conservative and keeps the normal
      // per-element trace.
      if (t.kind == hir::TypeKind::BoxCell) return false;
      if (t.kind == hir::TypeKind::Vec && t.type_args.size() == 1) {
        const auto kind = type(t.type_args[0]).kind;
        return kind == hir::TypeKind::SignedInt ||
               kind == hir::TypeKind::UnsignedInt ||
               kind == hir::TypeKind::Float ||
               kind == hir::TypeKind::Bool;
      }
      if (t.kind != hir::TypeKind::NominalStruct) return false;
      auto fields = aggregates.fields(id);
      if (fields.size() != 1) return false;
      id = fields[0].type;
    }
  }
  struct GcExternalVecShape {
    bool tagged;
    uint32_t active_tag;
  };
  std::optional<GcExternalVecShape> gc_external_vec_shape(TypeId element) {
    if (!single_thread_vec_refs) return std::nullopt;
    const auto &layout = module.getDataLayout();
    const auto bytes = layout.getTypeAllocSize(lower_type(element)).getFixedValue();
    const auto word = layout.getPointerSize();
    if (bytes == word && gc_external_vec_leaf(element))
      return GcExternalVecShape{false, 0};
    if (bytes != 2 * word || type(element).kind != hir::TypeKind::NominalEnum)
      return std::nullopt;
    const auto &variants = aggregates.declaration(element).variants;
    std::optional<GcExternalVecShape> active;
    auto *structure = llvm::cast<llvm::StructType>(lower_type(element));
    for (size_t tag = 0; tag < variants.size(); ++tag) {
      auto fields = aggregates.fields(element, variants[tag].symbol);
      if (fields.empty()) continue;
      if (active || fields.size() != 1 || !gc_external_vec_leaf(fields[0].type))
        return std::nullopt;
      const auto slot = enum_payload_slot(element, tag);
      if (layout.getStructLayout(structure)->getElementOffset(slot) != word)
        return std::nullopt;
      active = GcExternalVecShape{true, static_cast<uint32_t>(tag)};
    }
    return active;
  }

  llvm::Function *gc_trace_for_vec(TypeId element) {
    const std::string key = "v" + std::to_string(element.value);
    if (auto found = gc_trace_functions.find(key);
        found != gc_trace_functions.end())
      return found->second;
    auto *fn = llvm::Function::Create(
        gc_trace_type(), llvm::GlobalValue::InternalLinkage,
        "lang.gc.trace." + key, module);
    gc_trace_functions.emplace(key, fn);
    llvm::IRBuilderBase::InsertPointGuard debug_guard(builder);
    builder.SetCurrentDebugLocation({});
    auto *entry = llvm::BasicBlock::Create(context, "entry", fn);
    auto *check = llvm::BasicBlock::Create(context, "prefix.check", fn);
    auto *body = llvm::BasicBlock::Create(context, "prefix.body", fn);
    auto *next = llvm::BasicBlock::Create(context, "prefix.next", fn);
    auto *done = llvm::BasicBlock::Create(context, "prefix.done", fn);
    builder.SetInsertPoint(entry);
    auto *object = fn->getArg(0), *visitor = fn->getArg(1),
         *visit_context = fn->getArg(2);
    auto *initialized = builder.CreateLoad(
        builder.getInt64Ty(), builder.CreateStructGEP(vec_type, object, 2));
    auto *data = builder.CreateLoad(
        builder.getPtrTy(), builder.CreateStructGEP(vec_type, object, 5));
    auto *stride = builder.CreateLoad(
        builder.getInt64Ty(), builder.CreateStructGEP(vec_type, object, 3));
    if (auto shape = gc_external_vec_shape(element)) {
      auto accepted = runtime("lang_gc_count_external_vec_v1", builder.getInt1Ty(),
          {object, visitor, visit_context, builder.getInt1(shape->tagged),
           builder.getInt32(shape->active_tag)});
      builder.CreateCondBr(accepted, done, check);
    } else {
      builder.CreateBr(check);
    }
    builder.SetInsertPoint(check);
    auto *index = builder.CreatePHI(builder.getInt64Ty(), 2);
    index->addIncoming(builder.getInt64(0), entry);
    builder.CreateCondBr(builder.CreateICmpULT(index, initialized), body, done);
    builder.SetInsertPoint(body);
    auto *offset = builder.CreateMul(index, stride);
    auto *element_address = builder.CreateGEP(builder.getInt8Ty(), data, offset);
    gc_trace_value(element, element_address, visitor, visit_context);
    builder.CreateBr(next);
    builder.SetInsertPoint(next);
    index->addIncoming(builder.CreateAdd(index, builder.getInt64(1)), next);
    builder.CreateBr(check);
    builder.SetInsertPoint(done);
    builder.CreateRetVoid();
    return fn;
  }
  // A closure environment is a one-row LangVec holding an anonymous record.
  llvm::Function *gc_trace_for_fields(const std::vector<TypeId> &fields) {
    const std::string key = "e" + id_list(fields);
    if (auto found = gc_trace_functions.find(key);
        found != gc_trace_functions.end())
      return found->second;
    auto *fn = llvm::Function::Create(
        gc_trace_type(), llvm::GlobalValue::InternalLinkage,
        "lang.gc.trace." + key, module);
    gc_trace_functions.emplace(key, fn);
    llvm::IRBuilderBase::InsertPointGuard debug_guard(builder);
    builder.SetCurrentDebugLocation({});
    auto *entry = llvm::BasicBlock::Create(context, "entry", fn);
    auto *body = llvm::BasicBlock::Create(context, "row", fn);
    auto *done = llvm::BasicBlock::Create(context, "done", fn);
    builder.SetInsertPoint(entry);
    auto *object = fn->getArg(0), *visitor = fn->getArg(1),
         *visit_context = fn->getArg(2);
    auto *initialized = builder.CreateLoad(
        builder.getInt64Ty(), builder.CreateStructGEP(vec_type, object, 2));
    builder.CreateCondBr(builder.CreateICmpUGT(initialized, builder.getInt64(0)),
                         body, done);
    builder.SetInsertPoint(body);
    auto *row = builder.CreateLoad(
        builder.getPtrTy(), builder.CreateStructGEP(vec_type, object, 5));
    auto *layout = env_record_type(fields);
    for (size_t n = 0; n < fields.size(); ++n)
      if (has_strong_edge(fields[n]))
        gc_trace_value(fields[n],
                       builder.CreateStructGEP(layout, row, n), visitor,
                       visit_context);
    builder.CreateBr(done);
    builder.SetInsertPoint(done);
    builder.CreateRetVoid();
    return fn;
  }
  llvm::Function *gc_invalidate() {
    if (gc_invalidate_callback) return gc_invalidate_callback;
    auto *fn = llvm::Function::Create(
        llvm::FunctionType::get(builder.getVoidTy(), {builder.getPtrTy()},
                                false),
        llvm::GlobalValue::InternalLinkage, "lang.gc.invalidate_weak", module);
    gc_invalidate_callback = fn;
    llvm::IRBuilderBase::InsertPointGuard debug_guard(builder);
    builder.SetCurrentDebugLocation({});
    builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", fn));
    auto *slot = builder.CreateStructGEP(vec_type, fn->getArg(0), 9);
    auto callee = module.getOrInsertFunction(
        "lang_weak_invalidate_slot_v1",
        llvm::FunctionType::get(builder.getVoidTy(), {builder.getPtrTy()},
                                false));
    builder.CreateCall(callee, {slot});
    builder.CreateRetVoid();
    return fn;
  }
  llvm::GlobalVariable *gc_ops(const std::string &key,
                               llvm::Function *trace) {
    if (auto found = gc_ops_globals.find(key); found != gc_ops_globals.end())
      return found->second;
    if (!gc_ops_record)
      gc_ops_record = llvm::StructType::get(
          context, {builder.getPtrTy(), builder.getPtrTy(),
                    builder.getPtrTy(), builder.getPtrTy(),
                    builder.getPtrTy()});
    auto clear = module.getOrInsertFunction(
        "lang_vec_clear_v1",
        llvm::FunctionType::get(builder.getVoidTy(), {builder.getPtrTy()},
                                false));
    auto retain = module.getOrInsertFunction(
        "lang_vec_retain_v1",
        llvm::FunctionType::get(builder.getVoidTy(), {builder.getPtrTy()},
                                false));
    auto release = module.getOrInsertFunction(
        "lang_vec_release_v1",
        llvm::FunctionType::get(builder.getVoidTy(), {builder.getPtrTy()},
                                false));
    auto *initializer = llvm::ConstantStruct::get(
        gc_ops_record,
        {trace, llvm::cast<llvm::Function>(clear.getCallee()),
         llvm::cast<llvm::Function>(retain.getCallee()),
         llvm::cast<llvm::Function>(release.getCallee()), gc_invalidate()});
    auto *global = new llvm::GlobalVariable(
        module, gc_ops_record, true, llvm::GlobalValue::PrivateLinkage,
        initializer, "lang.gc.ops." + key);
    global->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::None);
    gc_ops_globals.emplace(key, global);
    return global;
  }
  void gc_register_object(llvm::Value *object, llvm::GlobalVariable *ops,
                          bool acyclic = false) {
    gc_program_required = true;
    gc_only_acyclic_vecs &= acyclic;
    auto callee = module.getOrInsertFunction(
        "lang_gc_program_register_v1",
        llvm::FunctionType::get(builder.getInt1Ty(),
                                {builder.getPtrTy(), builder.getPtrTy()},
                                false));
    builder.CreateCall(callee, {object, ops});
  }
  void gc_register_vec(llvm::Value *object, TypeId element, bool plain_vec = true) {
    if (!has_strong_edge(element)) return;
    bool acyclic = false;
    if (plain_vec && gc_controller_unneeded()) {
      // The element's reachable Vec/struct/enum ownership graph must be a
      // DAG. Unknown types and traced non-Vec edges are never proven. Every
      // registration in the program must pass the same check.
      acyclic = gc_type_graph_acyclic(element);
    }
    gc_register_object(object,
                       gc_ops("v" + std::to_string(element.value),
                              gc_trace_for_vec(element)), acyclic);
  }
  void gc_register_fields(llvm::Value *object,
                          const std::vector<TypeId> &fields) {
    bool needed = false;
    for (auto field : fields)
      if (has_strong_edge(field)) {
        needed = true;
        break;
      }
    if (!needed) return;
    const bool acyclic = gc_controller_unneeded() &&
        std::all_of(fields.begin(), fields.end(),
                    [this](TypeId field) { return gc_type_graph_acyclic(field); });
    gc_register_object(object, gc_ops("e" + id_list(fields),
                                      gc_trace_for_fields(fields)), acyclic);
  }
  // One-load safepoint. The combined advisory word carries the world request
  // in bit 63 and the controller's remaining registration budget in bits 0..62
  // (0 = pressure advice), so a single acquire load plus a signed <= 0 test
  // covers both conditions. Any hit enters the proven controller poll, which
  // services the world request before pressure and re-reads both authoritative
  // words itself; this branch is only a hint and never decides anything.
  void gc_poll() {
    auto *word = module.getNamedGlobal("lang_gc_safepoint_word_v1");
    if (!word) {
      word = new llvm::GlobalVariable(
          module, builder.getInt64Ty(), false,
          llvm::GlobalValue::ExternalLinkage, nullptr,
          "lang_gc_safepoint_word_v1");
      word->setVisibility(llvm::GlobalValue::HiddenVisibility);
    }
    auto *load = builder.CreateLoad(builder.getInt64Ty(), word,
                                    /*isVolatile=*/true);
    load->setAtomic(llvm::AtomicOrdering::Acquire);
    load->setAlignment(llvm::Align(8));
    if (gc_controller_unneeded()) gc_poll_loads.push_back(load);
    auto *slow = builder.CreateICmpSLE(load, builder.getInt64(0));
    auto *function = builder.GetInsertBlock()->getParent();
    auto *poll = llvm::BasicBlock::Create(context, "gc.poll.slow", function);
    auto *done = llvm::BasicBlock::Create(context, "gc.poll.done", function);
    auto *unlikely = llvm::MDBuilder(context).createBranchWeights(1, 1024);
    builder.CreateCondBr(slow, poll, done, unlikely);
    builder.SetInsertPoint(poll);
    auto callee = module.getOrInsertFunction(
        "lang_gc_runtime_poll_v1",
        llvm::FunctionType::get(builder.getVoidTy(), {}, false));
    builder.CreateCall(callee, {});
    builder.CreateBr(done);
    builder.SetInsertPoint(done);
  }
  // A stable safepoint is a function entry, a natural-loop header, or a
  // natural-loop exit. Header polls bound garbage during a loop; exit polls
  // collect the final iteration before the surrounding normal cleanup runs.
  std::pair<std::set<size_t>, std::set<size_t>> gc_loop_safepoints(
      const ir::Function &f) {
    const size_t n = f.blocks.size();
    std::set<size_t> safepoints;
    std::set<size_t> exits;
    if (!n) return {safepoints, exits};
    std::vector<std::vector<size_t>> predecessors(n);
    for (size_t b = 0; b < n; ++b)
      for (auto target : f.blocks[b].terminator.targets)
        if (target.value < n) predecessors[target.value].push_back(b);
    std::vector<bool> reachable(n, false);
    std::vector<size_t> work{0};
    reachable[0] = true;
    while (!work.empty()) {
      const size_t b = work.back();
      work.pop_back();
      for (auto target : f.blocks[b].terminator.targets)
        if (target.value < n && !reachable[target.value]) {
          reachable[target.value] = true;
          work.push_back(target.value);
        }
    }
    std::vector<std::set<size_t>> dominators(n);
    for (size_t b = 0; b < n; ++b) {
      if (!reachable[b]) {
        dominators[b].insert(b);
        continue;
      }
      for (size_t other = 0; other < n; ++other)
        if (reachable[other]) dominators[b].insert(other);
    }
    dominators[0] = {0};
    bool changed = true;
    while (changed) {
      changed = false;
      for (size_t b = 1; b < n; ++b) {
        if (!reachable[b]) continue;
        std::set<size_t> next;
        bool first = true;
        for (auto p : predecessors[b]) {
          if (!reachable[p]) continue;
          if (first) {
            next = dominators[p];
            first = false;
          } else {
            std::set<size_t> intersection;
            for (auto value : next)
              if (dominators[p].count(value)) intersection.insert(value);
            next = std::move(intersection);
          }
        }
        if (first) next.clear();
        next.insert(b);
        if (next != dominators[b]) {
          dominators[b] = std::move(next);
          changed = true;
        }
      }
    }
    for (size_t b = 0; b < n; ++b) {
      if (!reachable[b]) continue;
      for (auto target : f.blocks[b].terminator.targets) {
        if (target.value >= n || !reachable[target.value] ||
            !dominators[b].count(target.value))
          continue;
        const size_t header = target.value;
        safepoints.insert(header);
        std::set<size_t> body{header};
        std::vector<size_t> pending;
        if (b != header) {
          body.insert(b);
          pending.push_back(b);
        }
        while (!pending.empty()) {
          const size_t node = pending.back();
          pending.pop_back();
          for (auto predecessor : predecessors[node])
            if (reachable[predecessor] && !body.count(predecessor)) {
              body.insert(predecessor);
              pending.push_back(predecessor);
            }
        }
        for (auto node : body)
          for (auto successor : f.blocks[node].terminator.targets)
            if (successor.value < n && reachable[successor.value] &&
                !body.count(successor.value)) {
              safepoints.insert(successor.value);
              exits.insert(successor.value);
            }
      }
    }
    safepoints.erase(0);
    exits.erase(0);
    return {std::move(safepoints), std::move(exits)};
  }
  // A loop exit is a stable point after the last iteration. If any object is
  // registered, perform one bounded collection so the final iteration's
  // unrooted values do not outlive the surrounding normal local cleanup.
  // This is still automatic backend collection; source never calls collect.
  void gc_collect_loop_exit() {
    auto live = module.getOrInsertFunction(
        "lang_gc_registry_live_v1",
        llvm::FunctionType::get(builder.getInt64Ty(), {}, false));
    auto *count = builder.CreateCall(live, {});
    auto *fn = builder.GetInsertBlock()->getParent();
    auto *collect = llvm::BasicBlock::Create(context, "gc.exit.collect", fn);
    auto *done = llvm::BasicBlock::Create(context, "gc.exit.done", fn);
    builder.CreateCondBr(builder.CreateICmpUGT(count, builder.getInt64(0)),
                         collect, done);
    builder.SetInsertPoint(collect);
    auto collect_fn = module.getOrInsertFunction(
        "lang_gc_runtime_collect_v1",
        llvm::FunctionType::get(builder.getInt64Ty(),
                                {builder.getInt64Ty(), builder.getPtrTy()},
                                false));
    builder.CreateCall(collect_fn,
                       {builder.getInt64(10000000),
                        llvm::ConstantPointerNull::get(builder.getPtrTy())});
    builder.CreateBr(done);
    builder.SetInsertPoint(done);
  }
  llvm::Value *gc_enter_critical() {
    auto callee = module.getOrInsertFunction(
        "lang_gc_program_enter_critical_v1",
        llvm::FunctionType::get(builder.getInt32Ty(), {}, false));
    return builder.CreateCall(callee, {});
  }
  void gc_leave_critical(llvm::Value *token) {
    auto callee = module.getOrInsertFunction(
        "lang_gc_program_leave_critical_v1",
        llvm::FunctionType::get(builder.getVoidTy(), {builder.getInt32Ty()},
                                false));
    builder.CreateCall(callee, {token});
  }
  llvm::Value *gc_enter_safe() {
    auto callee = module.getOrInsertFunction(
        "lang_gc_program_enter_safe_v1",
        llvm::FunctionType::get(builder.getInt32Ty(), {}, false));
    return builder.CreateCall(callee, {});
  }
  void gc_leave_safe(llvm::Value *token) {
    auto callee = module.getOrInsertFunction(
        "lang_gc_program_leave_safe_v1",
        llvm::FunctionType::get(builder.getVoidTy(), {builder.getInt32Ty()},
                                false));
    builder.CreateCall(callee, {token});
  }

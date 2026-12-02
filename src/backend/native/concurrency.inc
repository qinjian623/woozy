  llvm::Value *atomic_i64_load(llvm::Value *handle) {
    auto *function = builder.GetInsertBlock()->getParent();
    auto *inspect = llvm::BasicBlock::Create(context, "atomic.inspect", function);
    auto *read = llvm::BasicBlock::Create(context, "atomic.read", function);
    auto *slow = llvm::BasicBlock::Create(context, "atomic.runtime", function);
    auto *done = llvm::BasicBlock::Create(context, "atomic.done", function);
    auto *i64 = builder.getInt64Ty();
    auto address = [&](uint64_t offset) {
      return builder.CreateGEP(builder.getInt8Ty(), handle, builder.getInt64(offset));
    };

    builder.CreateCondBr(builder.CreateIsNotNull(handle), inspect, slow);
    builder.SetInsertPoint(inspect);
    auto *kind = builder.CreateAlignedLoad(i64, address(LANG_NATIVE_HANDLE_KIND_OFFSET_V1),
                                           llvm::Align(8));
    builder.CreateCondBr(builder.CreateICmpEQ(kind, builder.getInt64(
        static_cast<uint64_t>(LangHandleKind::atomic_i64))), read, slow);
    builder.SetInsertPoint(read);
    auto *value = builder.CreateAlignedLoad(i64, address(LANG_NATIVE_ATOMIC_I64_VALUE_OFFSET_V1),
                                            llvm::Align(8));
    value->setAtomic(llvm::AtomicOrdering::SequentiallyConsistent);
    builder.CreateBr(done);
    builder.SetInsertPoint(slow);
    // Preserve the runtime's Panic for invalid or null handles.
    auto *fallback = runtime("lang_atomic_i64_load_v1", i64, {handle});
    builder.CreateBr(done);
    builder.SetInsertPoint(done);
    auto *result = builder.CreatePHI(i64, 2);
    result->addIncoming(value, read);
    result->addIncoming(fallback, slow);
    return result;
  }

  struct ThreadBridge {
    llvm::StructType *context;
    llvm::Function *entry, *copy, *drop;
  };
  std::map<TypeId, ThreadBridge> thread_bridges;
  ThreadBridge thread_bridge(TypeId entry_type) {
    if (auto found = thread_bridges.find(entry_type); found != thread_bridges.end())
      return found->second;
    auto argument = type(entry_type).parameters.at(0).type;
    // The context starts with the complete LangFn value, then A. The entry code
    // receives the saved environment explicitly, so a capturing entry works
    // even when A is a scalar that has no owning value operation.
    auto *layout = llvm::StructType::get(context, {fn_type, lower_type(argument)});
    auto make = [&](llvm::Type *result, const char *name) {
      return llvm::Function::Create(
          llvm::FunctionType::get(result, {builder.getPtrTy()}, false),
          llvm::GlobalValue::InternalLinkage, name, module);
    };
    ThreadBridge bridge{layout, make(builder.getInt64Ty(), "lang.thread.entry"), nullptr, nullptr};
    llvm::IRBuilderBase::InsertPointGuard debug_guard(builder);
    builder.SetCurrentDebugLocation({});
    builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", bridge.entry));
    auto *data = bridge.entry->getArg(0);
    auto *saved = builder.CreateLoad(
        fn_type, builder.CreateStructGEP(layout, data, 0));
    auto *code = builder.CreateExtractValue(saved, {0});
    auto *env = builder.CreateExtractValue(saved, {1});
    auto *value = builder.CreateLoad(lower_type(argument), builder.CreateStructGEP(layout, data, 1));
    builder.CreateRet(builder.CreateCall(signature(entry_type, true), code,
                                         {env, value}));
    for (bool copy : {true, false}) {
      auto *fn = make(builder.getVoidTy(), copy ? "lang.thread.copy" : "lang.thread.drop");
      (copy ? bridge.copy : bridge.drop) = fn;
      builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", fn));
      auto *address = fn->getArg(0);
      // Copy in declaration order, drop in reverse order. The Fn environment is
      // always handled; A uses its own value operation even when trivial.
      if (copy) {
        builder.CreateCall(value_op(entry_type, true),
                           {builder.CreateStructGEP(layout, address, 0)});
        builder.CreateCall(value_op(argument, true),
                           {builder.CreateStructGEP(layout, address, 1)});
      } else {
        builder.CreateCall(value_op(argument, false),
                           {builder.CreateStructGEP(layout, address, 1)});
        builder.CreateCall(value_op(entry_type, false),
                           {builder.CreateStructGEP(layout, address, 0)});
      }
      builder.CreateRetVoid();
    }
    thread_bridges.emplace(entry_type, bridge);
    return bridge;
  }
  llvm::Value *thread_spawn(const ir::Instruction &i, llvm::ArrayRef<llvm::Value *> args) {
    auto bridge = thread_bridge(type(i.signature).parameters.at(0).type);
    auto *data = storage(bridge.context);
    builder.CreateStore(args[0], builder.CreateStructGEP(bridge.context, data, 0));
    builder.CreateStore(args[1], builder.CreateStructGEP(bridge.context, data, 1));
    auto callback = [&](llvm::Function *fn) -> llvm::Value * {
      return fn ? static_cast<llvm::Value *>(fn)
                : llvm::ConstantPointerNull::get(builder.getPtrTy());
    };
    return runtime("lang_thread_spawn_v1", builder.getPtrTy(),
        {bridge.entry, data,
         builder.getInt64(module.getDataLayout().getTypeAllocSize(bridge.context).getFixedValue()),
         callback(bridge.copy), callback(bridge.drop)});
  }

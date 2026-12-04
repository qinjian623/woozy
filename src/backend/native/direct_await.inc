  // Recognize only the verified ownership sequence for a direct lexical
  // read. The original frame owner stays live across suspension and the
  // temporary is used only by Await and by its flagged cleanup.
  std::set<size_t> find_direct_awaits(const ir::Function &f) {
    std::set<size_t> result;
    if (!optimize_direct_await || !f.async)
      return result;
    struct Candidate {
      size_t block;
      unsigned stores = 0;
      bool read = false;
    };
    std::map<LocalSlotId, Candidate> candidates;
    std::map<ValueId, unsigned> uses;
    for (size_t b = 0; b < f.blocks.size(); ++b) {
      const auto &block = f.blocks[b];
      const auto &t = block.terminator;
      const auto &ins = block.instructions;
      if (t.kind != ir::Exit::await_ || !t.origin || t.inputs.size() != 1 ||
          ins.size() < 3)
        continue;
      const auto &load = ins[ins.size() - 3];
      const auto &copy = ins[ins.size() - 2];
      const auto &store = ins.back();
      if (load.op != ir::Op::load || !load.result ||
          copy.op != ir::Op::copy || !copy.origin || !copy.result ||
          copy.inputs.size() != 1 || copy.inputs[0] != *load.result ||
          store.op != ir::Op::store || store.inputs.size() != 1 ||
          store.inputs[0] != *copy.result || t.inputs[0] != *copy.result)
        continue;
      const auto &await = input.hir.module().nodes.at(t.origin->value);
      if (await.children.size() != 1 || await.children[0] != copy.origin)
        continue;
      const auto &source = f.slots.at(load.slot.value);
      const auto &temp = f.slots.at(store.slot.value);
      if (source.inout || !source.binding ||
          source.owner != hir::OwnerRef{hir::OwnerKind::binding,
                                         source.binding->value} ||
          (!source.parameter &&
           !immutable_await_bindings.contains(*source.binding)) ||
          temp.parameter || temp.inout || temp.binding ||
          temp.owner != hir::OwnerRef{hir::OwnerKind::temporary,
                                       copy.origin->value})
        continue;
      candidates.try_emplace(store.slot, Candidate{b});
      uses.emplace(*copy.result, 0);
    }
    if (candidates.empty())
      return result;
    for (const auto &block : f.blocks) {
      const auto count = [&](ValueId value) {
        if (auto it = uses.find(value); it != uses.end())
          ++it->second;
      };
      for (auto value : block.terminator.inputs)
        count(value);
      for (const auto &i : block.instructions) {
        for (auto value : i.inputs)
          count(value);
        const auto found = candidates.find(i.slot);
        if (found == candidates.end())
          continue;
        auto &candidate = found->second;
        switch (i.op) {
        case ir::Op::store: ++candidate.stores; break;
        case ir::Op::load:
        case ir::Op::address:
        case ir::Op::move:
        case ir::Op::take:
        case ir::Op::begin_borrow:
        case ir::Op::iteration_begin:
        case ir::Op::iteration_end:
        case ir::Op::iteration_test:
        case ir::Op::iteration_read:
        case ir::Op::iteration_next: candidate.read = true; break;
        default: break;
        }
      }
    }
    for (const auto &[slot, candidate] : candidates) {
      const auto &instructions = f.blocks[candidate.block].instructions;
      if (!candidate.read && candidate.stores == 1 &&
          uses.at(*instructions[instructions.size() - 2].result) == 2)
        result.insert(candidate.block);
    }
    return result;
  }

  llvm::Value *task_arc_is_wrapped(llvm::StringRef name,
                                  llvm::StringRef direct_name) {
    auto *signature = llvm::FunctionType::get(builder.getVoidTy(),
                                             {builder.getPtrTy()}, false);
    auto *function = module.getOrInsertFunction(name, signature).getCallee();
    auto *direct = llvm::cast<llvm::Function>(
        module.getOrInsertFunction(direct_name, signature).getCallee());
    direct->setLinkage(llvm::GlobalValue::ExternalWeakLinkage);
    direct->setVisibility(llvm::GlobalValue::HiddenVisibility);
    return builder.CreateICmpNE(function, direct);
  }

  void emit_direct_await(const ir::Instruction &copy,
                         const ir::Instruction &store) {
    auto *keep_wrapped = task_arc_is_wrapped("lang_async_task_retain_v1",
                                            "lang_async_task_retain_direct_v1");
    auto *drop_wrapped = task_arc_is_wrapped("lang_async_task_release_v1",
                                            "lang_async_task_release_direct_v1");
    auto *function = builder.GetInsertBlock()->getParent();
    auto *own = llvm::BasicBlock::Create(context, "task.await.own", function);
    auto *done = llvm::BasicBlock::Create(context, "task.await.done", function);
    builder.CreateCondBr(builder.CreateOr(keep_wrapped, drop_wrapped), own, done);
    builder.SetInsertPoint(own);
    instruction(copy);
    instruction(store);
    builder.CreateBr(done);
    // Copy preserves the input SSA pointer. Its cleanup and frame tracing
    // already ignore the temporary while its active flag is false.
    builder.SetInsertPoint(done);
  }

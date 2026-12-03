  std::set<ValueId> slice_receiver_copies;
  std::map<LocalSlotId, ValueId> slice_receiver_temporaries;
  std::map<ValueId, llvm::Value *> slice_receiver_borrowed;

  bool slice_bound_instruction(const ir::Instruction &i) {
    using ir::Op;
    switch (i.op) {
    case Op::constant:
    case Op::load:
      return index_integer(type(i.type).kind);
    case Op::binary:
      if (!index_integer(type(i.type).kind)) return false;
      switch (i.binary) {
      case hir::BinaryOp::add: case hir::BinaryOp::subtract:
      case hir::BinaryOp::multiply:
      case hir::BinaryOp::bit_and: case hir::BinaryOp::bit_or:
      case hir::BinaryOp::bit_xor: return true;
      default: return false;
      }
    default:
      return false;
    }
  }

  bool slice_bound_is_nonnegative(const ir::Instruction &i) {
    const auto &endpoint_type = type(i.type);
    const auto width = hir::bit_width(endpoint_type, input.hir.config());
    if (width > 64) return false;
    if (!signed_(endpoint_type)) return true;
    return i.op == ir::Op::constant && !llvm::APInt(width, i.bits).isNegative();
  }

  void identify_borrowed_slice_receivers(const ir::Function &f) {
    using ir::Op;
    slice_receiver_copies.clear();
    slice_receiver_temporaries.clear();
    slice_receiver_borrowed.clear();
    if (!single_thread_vec_refs || f.async) return;

    struct Candidate { ValueId copy; LocalSlotId temporary; };
    std::vector<Candidate> candidates;
    for (const auto &block : f.blocks) {
      const auto &row = block.instructions;
      for (size_t first = 0; first + 3 < row.size(); ++first) {
        const auto &load = row[first], &copy = row[first + 1], &store = row[first + 2];
        if (load.op != Op::load || !load.result || copy.op != Op::copy ||
            !copy.result || !copy.origin || type(copy.type).kind != hir::TypeKind::Slice ||
            copy.inputs.size() != 1 || copy.inputs[0] != *load.result ||
            store.op != Op::store || store.inputs.size() != 1 ||
            store.inputs[0] != *copy.result)
          continue;
        const auto &anchor = f.slots[load.slot.value], &temporary = f.slots[store.slot.value];
        if (anchor.parameter || anchor.inout || !anchor.owner ||
            anchor.owner->kind != hir::OwnerKind::binding ||
            !temporary.owner || temporary.owner->kind != hir::OwnerKind::temporary ||
            temporary.owner->identity != copy.origin->value)
          continue;
        size_t position = first + 3;
        while (position < row.size() && slice_bound_instruction(row[position])) ++position;
        if (position == row.size()) continue;
        const auto &slice = row[position];
        if (slice.op != Op::vec_slice || !slice.result || slice.inputs.empty() ||
            slice.inputs[0] != *copy.result || slice.type != copy.type)
          continue;
        // Copy validated the parent before checked_index. If an endpoint can
        // fail that check, keep the copy so the validation order stays intact.
        const auto endpoint_first = row.begin() + (first + 3);
        const auto endpoint_end = row.begin() + position;
        bool passive_endpoints = true;
        for (size_t n = 1; n < slice.inputs.size(); ++n) {
          const auto definition =
              std::find_if(endpoint_first, endpoint_end, [&](const ir::Instruction &i) {
                return i.result && *i.result == slice.inputs[n];
              });
          if (definition == endpoint_end || !slice_bound_is_nonnegative(*definition)) {
            passive_endpoints = false;
            break;
          }
        }
        if (!passive_endpoints) continue;
        ++position;
        std::optional<LocalSlotId> last_result_store;
        for (; position < row.size(); ++position) {
          const auto &i = row[position];
          if (i.op == Op::destroy && i.slot == store.slot) {
            candidates.push_back({*copy.result, store.slot});
            break;
          }
          if (i.op == Op::ownership_begin || i.op == Op::ownership_end) continue;
          if (i.op == Op::store && i.inputs.size() == 1 && i.inputs[0] == *slice.result &&
              i.slot != load.slot && i.slot != store.slot &&
              !f.slots[i.slot.value].inout && !f.slots[i.slot.value].parameter) {
            last_result_store = i.slot;
            continue;
          }
          if (i.op == Op::take && last_result_store && i.slot == *last_result_store) continue;
          break;
        }
      }
    }
    if (candidates.empty()) return;
    std::map<ValueId, size_t> uses;
    std::map<LocalSlotId, size_t> accesses;
    for (const auto &candidate : candidates) {
      uses.emplace(candidate.copy, 0);
      accesses.emplace(candidate.temporary, 0);
    }
    auto count_use = [&](ValueId value) {
      if (auto use = uses.find(value); use != uses.end()) ++use->second;
    };
    for (const auto &block : f.blocks) {
      for (const auto &i : block.instructions) {
        for (auto value : i.inputs) count_use(value);
        switch (i.op) {
        case Op::load: case Op::store: case Op::address: case Op::move: case Op::take:
        case Op::destroy: case Op::begin_borrow: case Op::end_borrow:
        case Op::iteration_begin: case Op::iteration_end: case Op::iteration_test:
        case Op::iteration_read: case Op::iteration_next:
          if (auto found = accesses.find(i.slot); found != accesses.end()) ++found->second;
          break;
        default: break;
        }
      }
      for (auto value : block.terminator.inputs) count_use(value);
    }
    for (const auto &candidate : candidates) {
      if (uses.at(candidate.copy) != 2 || accesses.at(candidate.temporary) != 2) continue;
      slice_receiver_copies.insert(candidate.copy);
      slice_receiver_temporaries.emplace(candidate.temporary, candidate.copy);
    }
  }

  void emit_slice_receiver_copy(const ir::Instruction &i, llvm::Value *slice) {
    auto *fn = builder.GetInsertBlock()->getParent();
    auto *inspect = llvm::BasicBlock::Create(context, "slice.receiver.inspect", fn);
    auto *copy = llvm::BasicBlock::Create(context, "slice.receiver.copy", fn);
    auto *borrow = llvm::BasicBlock::Create(context, "slice.receiver.borrow", fn);
    auto *done = llvm::BasicBlock::Create(context, "slice.receiver.done", fn);
    auto *owner = builder.CreateExtractValue(slice, {0});
    auto *allowed = builder.CreateAnd(builder.CreateIsNotNull(owner),
                                      builder.CreateNot(vec_rc_requires_runtime()));
    auto available = [&](const char *name, llvm::ArrayRef<llvm::Type *> args) {
      auto *signature = llvm::FunctionType::get(builder.getVoidTy(), args, false);
      auto target = module.getOrInsertFunction(name, signature);
      auto *function = llvm::cast<llvm::Function>(target.getCallee());
      function->setLinkage(llvm::GlobalValue::ExternalWeakLinkage);
      return builder.CreateIsNotNull(function);
    };
    auto *ptr = builder.getPtrTy();
    auto *i64 = builder.getInt64Ty();
    allowed = builder.CreateAnd(allowed, available("lang_slice_copy_single_thread_v1", {ptr}));
    allowed = builder.CreateAnd(allowed, available("lang_slice_drop_single_thread_v1", {ptr}));
    allowed = builder.CreateAnd(allowed,
        available("lang_slice_sub_single_thread_v1", {ptr, ptr, i64, i64}));
    builder.CreateCondBr(allowed, inspect, copy);
    builder.SetInsertPoint(inspect);
    auto room = [&](unsigned field, llvm::Value *value) {
      auto *counter = vec_field(value, field, builder.getInt64Ty());
      return builder.CreateICmpULT(builder.CreateSub(counter, builder.getInt64(1)),
                                  builder.getInt64(UINT64_MAX - 2));
    };
    // Leave space for both the original temporary and the child pin. Their
    // original validation order remains on the fallback path at saturation.
    builder.CreateCondBr(builder.CreateAnd(room(0, owner), room(4, owner)), borrow, copy);
    builder.SetInsertPoint(copy);
    copy_value(i.type, slice);
    auto *copied = builder.GetInsertBlock();
    builder.CreateBr(done);
    builder.SetInsertPoint(borrow);
    builder.CreateBr(done);
    builder.SetInsertPoint(done);
    auto *skipped = builder.CreatePHI(builder.getInt1Ty(), 2);
    skipped->addIncoming(builder.getFalse(), copied);
    skipped->addIncoming(builder.getTrue(), borrow);
    slice_receiver_borrowed.emplace(*i.result, skipped);
  }

  void emit_slice_receiver_destroy(LocalSlotId slot, ValueId copy) {
    auto *fn = builder.GetInsertBlock()->getParent();
    auto *drop = llvm::BasicBlock::Create(context, "slice.receiver.drop", fn);
    auto *done = llvm::BasicBlock::Create(context, "slice.receiver.clean", fn);
    builder.CreateCondBr(slice_receiver_borrowed.at(copy), done, drop);
    builder.SetInsertPoint(drop);
    destroy_slot(slot.value, current_function->slots.at(slot.value).type);
    builder.CreateBr(done);
    builder.SetInsertPoint(done);
    builder.CreateStore(builder.getFalse(), active.at(slot.value));
  }

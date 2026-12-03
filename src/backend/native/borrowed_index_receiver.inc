  std::set<ValueId> borrowed_index_receivers;
  std::set<ValueId> borrowed_index_receivers_with_live_copy;
  std::map<LocalSlotId, ValueId> borrowed_index_temporary;
  llvm::Value *index_receiver_runtime_required = nullptr;
  std::vector<llvm::Function *> paired_capture_read_functions;

  static bool index_integer(hir::TypeKind kind) {
    return kind == hir::TypeKind::SignedInt || kind == hir::TypeKind::UnsignedInt ||
           kind == hir::TypeKind::Isize || kind == hir::TypeKind::Usize;
  }

  bool index_leaf(HirNodeId id) {
    using K = hir::NodeKind;
    const auto &node = input.hir.module().nodes.at(id.value);
    const auto &value = type(node.type);
    if (node.kind() == K::read && value.kind == hir::TypeKind::Vec &&
        value.type_args.size() == 1)
      return index_integer(type(value.type_args[0]).kind);
    if (value.kind == hir::TypeKind::Bool)
      return node.kind() == K::read || node.kind() == K::bool_literal;
    if (!index_integer(value.kind)) return false;
    if (node.kind() == K::read || node.kind() == K::integer_literal) return true;
    if (node.kind() == K::unary) {
      const auto op = std::get<hir::Unary>(node.data).op;
      return (op == hir::UnaryOp::negate || op == hir::UnaryOp::bit_not) &&
             index_leaf(node.children[0]);
    }
    if (node.kind() != K::binary) return false;
    const auto op = std::get<hir::Binary>(node.data).op;
    return op < hir::BinaryOp::equal && index_leaf(node.children[0]) &&
           index_leaf(node.children[1]);
  }

  bool scalar_index_call(const ir::Instruction &i, std::optional<TypeId> receiver = {}) {
    if (i.op != ir::Op::call || !i.origin || !index_integer(type(i.type).kind)) return false;
    const auto &call = call_origin(i.origin, i.source);
    if (call.kind != hir::CalleeKind::direct || !call.direct_symbol ||
        call.callee || !call.omitted.empty() || type(i.signature).throws_type)
      return false;
    auto target = hir_functions.find(*call.direct_symbol);
    if (target == hir_functions.end() || !target->second->captures.empty())
      return false;
    return std::all_of(call.args.begin(), call.args.end(), [&](const auto &arg) {
      // A same-typed Vec can be the receiver even when read through a different
      // binding. Its callee must not see a changed count if it retains the Vec
      // while the caller's original copy would have made the count saturated.
      return arg.mode == hir::ParamMode::ordinary &&
             (!receiver || input.hir.module().nodes.at(arg.expression.value).type != *receiver) &&
             index_leaf(arg.expression);
    });
  }

  void identify_borrowed_index_receivers(const ir::Function &f) {
    using ir::Op;
    borrowed_index_receivers.clear();
    borrowed_index_receivers_with_live_copy.clear();
    borrowed_index_temporary.clear();
    index_receiver_runtime_required = nullptr;
    if (!single_thread_vec_refs || f.async) return;

    struct Candidate { ValueId copy; LocalSlotId temporary; };
    std::vector<Candidate> candidates;
    std::vector<std::pair<Candidate, Candidate>> capture_pairs;
    // The closure environment owns a capture for the call. Prove either one
    // read or two reads of the same capture, all the way to their old destroys.
    const auto hf = hir_functions.find(f.symbol);
    if (hf != hir_functions.end() && !hf->second->captures.empty() &&
        f.blocks.size() == 1 && f.handlers.empty()) {
      const auto &row = f.blocks.front().instructions;
      struct CapturedSite { Candidate candidate; LocalSlotId capture; };
      auto capture_at = [&](size_t p) -> std::optional<CapturedSite> {
        if (p + 4 >= row.size()) return std::nullopt;
        const auto &load = row[p], &copy = row[p+1], &store = row[p+2];
        const auto &index = row[p+3], &read = row[p+4];
        if (load.op != Op::load || !load.result || copy.op != Op::copy ||
            !copy.result || !copy.origin || copy.inputs.size() != 1 ||
            copy.inputs[0] != *load.result || type(copy.type).kind != hir::TypeKind::Vec ||
            store.op != Op::store || store.inputs.size() != 1 ||
            store.inputs[0] != *copy.result || index.op != Op::constant || !index.result ||
            read.op != Op::vec_read || !index_integer(type(read.type).kind) ||
            read.inputs.size() != 2 || read.inputs[0] != *copy.result ||
            read.inputs[1] != *index.result) return std::nullopt;
        const auto &anchor = f.slots[load.slot.value];
        const auto &temp = f.slots[store.slot.value];
        if (anchor.owner || anchor.parameter || anchor.inout || !anchor.binding ||
            !temp.owner || temp.owner->kind != hir::OwnerKind::temporary ||
            temp.owner->identity != copy.origin->value) return std::nullopt;
        for (const auto &capture : hf->second->captures)
          if (anchor.binding == capture.local && anchor.type == capture.type)
            return CapturedSite{{*copy.result, store.slot}, load.slot};
        return std::nullopt;
      };
      auto skip_passive = [&](size_t n) {
        for (; n < row.size(); ++n) {
          const auto &i = row[n];
          // Leave the Load that starts a possible second capture read with
          // its Copy. Any other Copy still ends the permitted interval.
          if (i.op == Op::load && n + 1 < row.size() &&
              row[n + 1].op == Op::copy) break;
          switch (i.op) {
          case Op::constant: case Op::load: case Op::borrow:
          case Op::begin_borrow: case Op::end_borrow:
          case Op::ownership_begin: case Op::ownership_end: case Op::exit_begin:
            continue;
          case Op::unary: case Op::binary: case Op::convert:
            if (!owning(i.type)) continue;
            break;
          default: break;
          }
          break;
        }
        return n;
      };
      auto destroys = [&](size_t n, LocalSlotId temporary) {
        return n < row.size() && row[n].op == Op::destroy &&
               row[n].slot == temporary;
      };
      for (size_t p = 0; p + 4 < row.size(); ++p) {
        const auto first = capture_at(p);
        if (!first) continue;
        const size_t next = skip_passive(p + 5);
        if (destroys(next, first->candidate.temporary)) {
          candidates.push_back(first->candidate);
          continue;
        }
        const auto second = capture_at(next);
        if (!second || second->capture != first->capture ||
            second->candidate.temporary == first->candidate.temporary)
          continue;
        const size_t cleanup = skip_passive(next + 5);
        const bool first_destroyed = destroys(cleanup, first->candidate.temporary);
        if (!first_destroyed && !destroys(cleanup, second->candidate.temporary))
          continue;
        const auto remaining = first_destroyed ? second->candidate.temporary
                                              : first->candidate.temporary;
        if (destroys(skip_passive(cleanup + 1), remaining))
          capture_pairs.emplace_back(first->candidate, second->candidate);
      }
    }
    for (const auto &block : f.blocks) {
      const auto &row = block.instructions;
      if (std::none_of(row.begin(), row.end(), [&](const auto &i) { return scalar_index_call(i); }))
        continue;
      std::map<ValueId, size_t> definitions;
      for (size_t at = 0; at < row.size(); ++at) {
        const auto &read = row[at];
        if (read.result) definitions.emplace(*read.result, at);
        if (read.op != Op::vec_read || !index_integer(type(read.type).kind)) continue;
        auto use = definitions.find(read.inputs[0]);
        auto index = definitions.find(read.inputs[1]);
        if (use == definitions.end() || use->second == 0 || index == definitions.end()) continue;
        const auto &copy = row[use->second];
        const auto &load = row[use->second - 1];
        const auto &store = row[use->second + 1];
        if (copy.op != Op::copy || !copy.origin || type(copy.type).kind != hir::TypeKind::Vec ||
            !scalar_index_call(row[index->second], copy.type) ||
            load.op != Op::load || copy.inputs.front() != *load.result ||
            store.op != Op::store || store.inputs.front() != *copy.result ||
            use->second + 1 >= index->second) continue;
        const auto &anchor = f.slots[load.slot.value];
        const auto &temporary = f.slots[store.slot.value];
        if (anchor.inout || anchor.parameter || !anchor.owner ||
            anchor.owner->kind != hir::OwnerKind::binding || !temporary.owner ||
            temporary.owner->kind != hir::OwnerKind::temporary ||
            temporary.owner->identity != copy.origin->value) continue;
        // Other emission proofs can elide a Binding's physical owner while
        // keeping its NativeIR type and owner identity. Do not use such a
        // binding as the owning anchor for a second elision.
        if (borrowed_pattern_slots.contains(load.slot) ||
            projected_vec_temporaries.contains(load.slot) ||
            (borrowed_vec_reads && borrowed_vec_reads->bindings.contains(load.slot)) ||
            borrowed_pattern_copies.contains(*copy.result) ||
            projected_vec_copies.contains(*copy.result) ||
            projected_vec_temporaries.contains(store.slot)) continue;

        // Keep proving the original slot lives until the old Destroy, even
        // past the element read. A later sibling call could otherwise rebind
        // it and shorten the lifetime of the original receiver.
        for (size_t n = use->second + 2; n < row.size(); ++n) {
          const auto &i = row[n];
          if (n == index->second || n == at) continue;
          if (i.op == Op::destroy && i.slot == store.slot) {
            if (n > at) candidates.push_back({*copy.result, store.slot});
            break;
          }
          switch (i.op) {
          case Op::constant: case Op::load: case Op::borrow:
          case Op::begin_borrow: case Op::end_borrow:
          case Op::ownership_begin: case Op::ownership_end: case Op::load_indirect:
            continue;
          case Op::unary: case Op::binary: case Op::convert:
            if (index_integer(type(i.type).kind)) continue;
            break;
          case Op::function:
            if (i.inputs.empty()) continue;
            break;
          case Op::store_indirect: {
            auto target = definitions.find(i.inputs.front());
            if (target != definitions.end()) {
              const auto &address = row[target->second];
              if (address.op == Op::address && !owning(address.type) &&
                  !f.slots[address.slot.value].inout) continue;
            }
            break;
          }
          default: break;
          }
          break;
        }
      }
    }
    if (candidates.empty() && capture_pairs.empty()) return;

    std::map<ValueId, size_t> uses;
    std::map<LocalSlotId, size_t> accesses;
    auto count_candidate = [&](const Candidate &candidate) {
      uses.emplace(candidate.copy, 0);
      accesses.emplace(candidate.temporary, 0);
    };
    for (const auto &candidate : candidates) count_candidate(candidate);
    for (const auto &[first, second] : capture_pairs) {
      count_candidate(first);
      count_candidate(second);
    }
    auto count_use = [&](ValueId id) {
      if (auto found = uses.find(id); found != uses.end()) ++found->second;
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
    auto verified = [&](const Candidate &candidate) {
      return uses.at(candidate.copy) == 2 && accesses.at(candidate.temporary) == 2;
    };
    auto mark = [&](const Candidate &candidate) {
      borrowed_index_receivers.insert(candidate.copy);
      borrowed_index_temporary.emplace(candidate.temporary, candidate.copy);
    };
    for (const auto &candidate : candidates)
      if (verified(candidate)) mark(candidate);
    for (const auto &[first, second] : capture_pairs) {
      if (!verified(first) || !verified(second)) continue;
      mark(first);
      mark(second);
      borrowed_index_receivers_with_live_copy.insert(second.copy);
    }
    if (borrowed_index_receivers.size() == 2 &&
        borrowed_index_receivers_with_live_copy.size() == 1)
      paired_capture_read_functions.push_back(functions.at(f.symbol));
  }

  void version_paired_capture_reads(llvm::Function &f) {
    if (!f.hasLocalLinkage() || f.arg_empty() || !f.getReturnType()->isIntegerTy() ||
        std::any_of(std::next(f.arg_begin()), f.arg_end(),
                    [](const auto &arg) { return !arg.getType()->isIntegerTy(); }))
      return;
    llvm::SmallVector<llvm::InsertValueInst *, 4> constructions;
    for (auto &use : f.uses()) {
      auto *insert = llvm::dyn_cast<llvm::InsertValueInst>(use.getUser());
      if (!insert || insert->getInsertedValueOperand() != &f ||
          insert->getNumIndices() != 1 || insert->getIndices().front() != 0)
        return;
      constructions.push_back(insert);
    }
    if (constructions.empty()) return;
    llvm::SmallVector<llvm::BranchInst *, 4> arcs;
    for (auto &block : f) {
      for (auto &i : block) {
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(&i)) {
          auto *target = call->getCalledFunction();
          if (!target ||
              (target->getName() != "lang_gc_runtime_poll_v1" &&
               target->getName() != "lang_native_panic_v1" &&
               target->getName() != "lang_vec_retain_v1" &&
               target->getName() != "lang_vec_release_v1"))
            return;
        }
        if (auto *branch = llvm::dyn_cast<llvm::BranchInst>(&i);
            branch && branch->getMetadata("lang.vec.index.arc"))
          arcs.push_back(branch);
      }
    }
    if (arcs.size() != 4) return;

    // Keep the original observer/atomic path out of the leaf. The borrow
    // path keeps its two saturation checks and exact Panic order while LLVM
    // can reuse the first read's bounds and data when there are no callbacks.
    llvm::ValueToValueMapTy clone;
    auto *fallback = llvm::CloneFunction(&f, clone);
    fallback->setName(f.getName() + ".capture.arc");
    fallback->setLinkage(llvm::GlobalValue::InternalLinkage);
    fallback->addFnAttr(llvm::Attribute::Cold);
    fallback->addFnAttr(llvm::Attribute::NoInline);
    for (auto *branch : arcs) {
      llvm::cast<llvm::BranchInst>(clone[branch])->setCondition(builder.getTrue());
      branch->setCondition(builder.getFalse());
    }
    // Weak capability and observer addresses are fixed by the link. Select
    // the code pointer here, with the original environment and function ABI.
    for (auto *value : constructions) {
      builder.SetInsertPoint(value);
      auto *code = builder.CreateSelect(vec_rc_requires_runtime(), fallback, &f);
      value->setOperand(1, code);
    }
  }

  void emit_index_receiver_arc(llvm::Value *receiver, bool retain,
                               bool live_copy = false) {
    // The site proof puts the copy and its only destroy on one path, and the
    // linked observer decision is invariant. The two actions therefore share
    // that decision directly; neither needs to load temporary active storage.
    auto *fn = builder.GetInsertBlock()->getParent();
    auto *old = llvm::BasicBlock::Create(context, "vec.index.runtime", fn);
    auto *next = llvm::BasicBlock::Create(context, "vec.index.done", fn);
    auto *borrow = retain ? llvm::BasicBlock::Create(context, "vec.index.check", fn) : next;
    auto *branch = builder.CreateCondBr(index_receiver_runtime_required, old, borrow);
    branch->setMetadata("lang.vec.index.arc", llvm::MDNode::get(context, {}));
    builder.SetInsertPoint(old);
    runtime(retain ? "lang_vec_retain_v1" : "lang_vec_release_v1", builder.getVoidTy(), {receiver});
    builder.CreateBr(next);
    if (retain) {
      builder.SetInsertPoint(borrow);
      auto *refs = vec_field(receiver, 0, builder.getInt64Ty());
      // The first omitted retain is still logically live here. Check for
      // saturation at this Copy, after the first element's bounds checks.
      const auto maximum = ~uint64_t{0};
      auto *limit = llvm::ConstantInt::get(builder.getInt64Ty(),
                                           live_copy ? maximum - 1 : maximum);
      auto *saturated = live_copy ? builder.CreateICmpUGE(refs, limit)
                                  : builder.CreateICmpEQ(refs, limit);
      guard(saturated, 7, {SourceSnapshotId{0}, 0, 0});
      builder.CreateBr(next);
    }
    builder.SetInsertPoint(next);
  }

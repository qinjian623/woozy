  std::set<ValueId> borrowed_index_receivers;
  std::map<LocalSlotId, ValueId> borrowed_index_temporary;
  llvm::Value *index_receiver_runtime_required = nullptr;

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
    borrowed_index_temporary.clear();
    index_receiver_runtime_required = nullptr;
    if (!single_thread_vec_refs || f.async) return;

    struct Candidate { ValueId copy; LocalSlotId temporary; };
    std::vector<Candidate> candidates;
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
    if (candidates.empty()) return;

    std::map<ValueId, size_t> uses;
    std::map<LocalSlotId, size_t> accesses;
    for (const auto &candidate : candidates) {
      uses.emplace(candidate.copy, 0);
      accesses.emplace(candidate.temporary, 0);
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
    for (const auto &candidate : candidates) {
      if (uses.at(candidate.copy) == 2 && accesses.at(candidate.temporary) == 2) {
        borrowed_index_receivers.insert(candidate.copy);
        borrowed_index_temporary.emplace(candidate.temporary, candidate.copy);
      }
    }
  }

  void emit_index_receiver_arc(llvm::Value *receiver, bool retain) {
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
      auto *maximum = llvm::ConstantInt::get(builder.getInt64Ty(), ~uint64_t{0});
      guard(builder.CreateICmpEQ(refs, maximum), 7, {SourceSnapshotId{0}, 0, 0});
      builder.CreateBr(next);
    }
    builder.SetInsertPoint(next);
  }

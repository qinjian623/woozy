  std::optional<std::set<SymbolId>> vec_push_wrappers;
  std::map<const ir::Instruction *, LocalSlotId> transferred_vec_pushes;

  // Accept only a direct, ordinary two-argument wrapper that forwards both
  // parameters, in order, to the intrinsic. Borrow markers have no native effect.
  bool is_vec_push_wrapper(const ir::Function &f) {
    using ir::Op;
    const auto &signature = type(f.signature);
    if (f.async || !f.handlers.empty() || f.blocks.size() != 1 ||
        f.slots.size() != 2 || signature.throws_type ||
        signature.parameters.size() != 2 ||
        type(signature.result).kind != hir::TypeKind::Unit)
      return false;
    for (const auto &parameter : signature.parameters)
      if (parameter.mode != hir::ParamMode::ordinary) return false;
    const auto &block = f.blocks.front();
    if (!block.parameters.empty() || block.terminator.kind != ir::Exit::return_)
      return false;
    std::map<ValueId, unsigned> forwarded;
    bool pushed = false;
    for (const auto &i : block.instructions) {
      switch (i.op) {
      case Op::load: {
        const auto &s = f.slots[i.slot.value];
        if (!s.parameter || s.inout || s.owning_parameter) return false;
        forwarded.emplace(*i.result, *s.parameter);
        break;
      }
      case Op::borrow: {
        const auto argument = forwarded.find(i.inputs[0]);
        if (argument == forwarded.end()) return false;
        forwarded.emplace(*i.result, argument->second);
        break;
      }
      case Op::system_call:
        if (pushed || i.system != hir::SystemOperation::vec_push ||
            i.inputs.size() != 2)
          return false;
        for (unsigned n = 0; n < i.inputs.size(); ++n) {
          const auto argument = forwarded.find(i.inputs[n]);
          if (argument == forwarded.end() || argument->second != n)
            return false;
        }
        pushed = true;
        break;
      case Op::constant:
        if (type(i.type).kind != hir::TypeKind::Unit) return false;
        break;
      case Op::begin_borrow: case Op::end_borrow:
      case Op::ownership_begin: case Op::ownership_end:
        break;
      default:
        return false;
      }
    }
    return pushed;
  }

  void identify_transferred_vec_pushes(const ir::Function &f) {
    using ir::Op;
    transferred_vec_pushes.clear();
    if (!closed_layout_world || f.async) return;
    if (!vec_push_wrappers) {
      vec_push_wrappers.emplace();
      for (const auto &candidate : input.functions)
        if (is_vec_push_wrapper(candidate))
          vec_push_wrappers->insert(candidate.symbol);
    }
    struct Candidate {
      const ir::Instruction *call;
      ValueId value;
      LocalSlotId slot;
    };
    std::vector<Candidate> candidates;
    for (const auto &block : f.blocks) {
      const auto &row = block.instructions;
      for (size_t p = 3; p < row.size(); ++p) {
        const auto &call = row[p];
        if (call.op != Op::call || !call.origin || call.inputs.size() != 3) continue;
        const auto &create = row[p - 3];
        const auto &store = row[p - 2];
        const auto &borrow = row[p - 1];
        if ((create.op != Op::struct_init && create.op != Op::enum_init &&
             create.op != Op::vec_init) ||
            store.op != Op::store || borrow.op != Op::begin_borrow ||
            store.inputs[0] != *create.result || borrow.inputs[0] != *create.result ||
            borrow.slot != store.slot || call.inputs[2] != *create.result)
          continue;
        const auto &slot = f.slots[store.slot.value];
        if (slot.parameter || slot.inout || !slot.owner ||
            slot.owner->kind != hir::OwnerKind::temporary || !owning(slot.type))
          continue;
        const auto &origin = call_origin(call.origin, call.source);
        if (origin.kind == hir::CalleeKind::direct && origin.direct_symbol &&
            vec_push_wrappers->contains(*origin.direct_symbol))
          candidates.push_back({&call, *create.result, store.slot});
      }
    }
    if (candidates.empty()) return;

    std::map<ValueId, size_t> uses;
    std::vector<size_t> accesses(f.slots.size()), destroys(f.slots.size());
    for (const auto &block : f.blocks) {
      for (const auto &i : block.instructions) {
        for (auto input : i.inputs) ++uses[input];
        switch (i.op) {
        case Op::load: case Op::address: case Op::store: case Op::move:
        case Op::take: case Op::begin_borrow: case Op::iteration_begin:
        case Op::iteration_end: case Op::iteration_test:
        case Op::iteration_read: case Op::iteration_next:
          ++accesses[i.slot.value];
          break;
        case Op::destroy:
          ++destroys[i.slot.value];
          break;
        default:
          break;
        }
      }
      for (auto input : block.terminator.inputs) ++uses[input];
    }
    for (const auto &candidate : candidates) {
      // Store, BeginBorrow and push are the only uses of the temporary.
      // Keep its real owner through the runtime call. A successful push
      // transfers that reference, so the original cleanup is then inactive.
      if (uses[candidate.value] == 3 && accesses[candidate.slot.value] == 2 &&
          destroys[candidate.slot.value] == 1)
        transferred_vec_pushes.emplace(candidate.call, candidate.slot);
    }
  }

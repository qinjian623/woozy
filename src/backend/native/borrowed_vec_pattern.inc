  // The verifiers have already checked the original owning slots, exits, and
  // enum tag facts. Keep those logical operations intact for validation. In a
  // closed Native build, two stack slots may share one actual Vec reference
  // when one is the private, still-live switch subject and the other a
  // read-only projection.
  std::set<ValueId> borrowed_pattern_copies;
  std::set<LocalSlotId> borrowed_pattern_slots;

  void find_borrowed_vec_patterns(const ir::Function &f) {
    borrowed_pattern_copies.clear();
    borrowed_pattern_slots.clear();
    const auto &h = input.hir.module();
    if (!closed_gc_world)
      return;

    using ir::Op;
    // Only one straight-line arm is optimized by this proof. All failure
    // edges keep the original subject. In the selected arm the pattern slot
    // is destroyed before the subject, with no user calls or callbacks in
    // between.
    std::vector<size_t> incoming(f.blocks.size());
    std::vector<size_t> predecessor(f.blocks.size());
    for (size_t b = 0; b < f.blocks.size(); ++b)
      for (auto target : f.blocks[b].terminator.targets) {
        ++incoming[target.value];
        predecessor[target.value] = b;
      }

    struct Candidate {
      size_t block;
      LocalSlotId binding;
      const ir::Instruction *test;
      const ir::Instruction *copy;
    };
    std::vector<Candidate> candidates;
    for (size_t b = 1; b < f.blocks.size(); ++b) {
      const auto &row = f.blocks[b].instructions;
      if (incoming[b] != 1 || row.size() < 4 ||
          row[0].op != Op::enum_payload || row[1].op != Op::copy ||
          row[2].op != Op::store || row[1].inputs[0] != *row[0].result ||
          row[2].inputs[0] != *row[1].result ||
          type(row[1].type).kind != hir::TypeKind::Vec)
        continue;
      const auto &binding = f.slots[row[2].slot.value];
      if (binding.parameter || binding.inout || !binding.owner ||
          binding.owner->kind != hir::OwnerKind::binding)
        continue;
      const auto &entry = f.blocks[predecessor[b]];
      if (entry.terminator.kind != ir::Exit::conditional ||
          entry.terminator.targets[0].value != b || entry.instructions.empty())
        continue;
      const auto &test = entry.instructions.back();
      if (test.op != Op::enum_test || test.result != entry.terminator.inputs[0] ||
          test.variant != row[0].variant || test.inputs != row[0].inputs)
        continue;
      candidates.push_back({b, row[2].slot, &test, &row[1]});
    }
    if (candidates.empty())
      return;

    struct Use {
      const ir::Instruction *instruction;
      size_t operand;
    };
    std::map<ValueId, const ir::Instruction *> definitions;
    std::map<ValueId, std::vector<Use>> uses;
    std::vector<std::vector<const ir::Instruction *>> accesses(f.slots.size());
    std::vector<size_t> stores(f.slots.size());
    for (const auto &block : f.blocks) {
      for (const auto &i : block.instructions) {
        if (i.result)
          definitions.emplace(*i.result, &i);
        for (size_t arg = 0; arg < i.inputs.size(); ++arg)
          uses[i.inputs[arg]].push_back({&i, arg});
        if (i.op == Op::store)
          ++stores[i.slot.value];
        switch (i.op) {
        case Op::load: case Op::store: case Op::address: case Op::move:
        case Op::take: case Op::destroy: case Op::begin_borrow:
        case Op::iteration_begin: case Op::iteration_end: case Op::iteration_test:
        case Op::iteration_read: case Op::iteration_next:
          accesses[i.slot.value].push_back(&i);
          break;
        default:
          break;
        }
      }
      for (auto value : block.terminator.inputs)
        uses[value].push_back({nullptr, 0});
    }
    auto scalar = [&](TypeId id) {
      switch (type(id).kind) {
      case hir::TypeKind::Unit: case hir::TypeKind::Bool:
      case hir::TypeKind::SignedInt: case hir::TypeKind::UnsignedInt:
      case hir::TypeKind::Isize: case hir::TypeKind::Usize: case hir::TypeKind::Float:
        return true;
      default:
        return false;
      }
    };
    auto local_scalar = [&](LocalSlotId id) {
      const auto &s = f.slots[id.value];
      return !s.inout && scalar(s.type);
    };
    auto local_address = [&](ValueId value) {
      auto it = definitions.find(value);
      return it != definitions.end() && it->second->op == Op::address &&
             local_scalar(it->second->slot);
    };
    auto unique_user = [&](ValueId value, Op op) -> const ir::Instruction * {
      auto it = uses.find(value);
      if (it == uses.end() || it->second.size() != 1)
        return nullptr;
      const auto &use = it->second[0];
      return use.instruction && use.operand == 0 && use.instruction->op == op
                 ? use.instruction : nullptr;
    };
    auto safe_arm = [&](const Candidate &candidate, LocalSlotId subject) {
      const auto &row = f.blocks[candidate.block].instructions;
      if (unique_user(*row[0].result, Op::copy) != &row[1] ||
          unique_user(*row[1].result, Op::store) != &row[2])
        return false;
      size_t accounted = 1;
      bool saw_read = false, finished = false;
      for (size_t pos = 3; pos < row.size(); ++pos) {
        const auto &i = row[pos];
        if (i.op == Op::destroy && i.slot == candidate.binding) {
          ++accounted;
          // The temporary must remain the owner through the entire arm,
          // including this cleanup. No other effect can intervene.
          finished = pos + 2 == row.size() &&
                     row[pos + 1].op == Op::destroy &&
                     row[pos + 1].slot == subject;
          break;
        }
        if (i.op == Op::load && i.slot == candidate.binding) {
          const auto *borrow = unique_user(*i.result, Op::borrow);
          const auto *read = borrow ? unique_user(*borrow->result, Op::vec_read)
                                    : nullptr;
          if (!read || !scalar(read->type))
            return false;
          ++accounted;
          saw_read = true;
          continue;
        }
        if (i.op == Op::borrow || i.op == Op::vec_read) {
          // Both ends of this SSA chain must start at the exact pattern slot.
          auto source = definitions.find(i.inputs[0]);
          if (source == definitions.end()) return false;
          if (i.op == Op::vec_read) {
            if (source->second->op != Op::borrow) return false;
            source = definitions.find(source->second->inputs[0]);
          }
          if (source == definitions.end() || source->second->op != Op::load ||
              source->second->slot != candidate.binding)
            return false;
          continue;
        }
        switch (i.op) {
        case Op::constant: case Op::unary: case Op::binary: case Op::convert:
          if (!scalar(i.type)) return false;
          break;
        case Op::load: case Op::store: case Op::address:
          if (!local_scalar(i.slot)) return false;
          break;
        case Op::load_indirect: case Op::store_indirect:
          if (!local_address(i.inputs[0])) return false;
          break;
        case Op::ownership_begin: case Op::ownership_end: case Op::exit_begin:
        case Op::save_output:
          break;
        default:
          return false;
        }
      }
      return finished && saw_read && accounted == accesses[candidate.binding.value].size();
    };

    for (const auto &candidate : candidates) {
      const auto &entry = f.blocks[predecessor[candidate.block]].instructions;
      auto definition = definitions.find(candidate.test->inputs[0]);
      const auto *load = definition == definitions.end() ? nullptr : definition->second;
      const auto entry_load = load && load->op == Op::load
                                  ? std::find_if(entry.begin(), entry.end(), [&](const auto &i) {
                                      return &i == load;
                                    })
                                  : entry.end();
      for (auto store = entry.begin(); store != entry.end(); ++store) {
        const auto &i = *store;
        if (i.op != Op::store || stores[i.slot.value] != 1)
          continue;
        // An iterator's private Option can be stored then reloaded before
        // the tag test. Accept the exact load after the initializing store.
        const bool loaded_subject =
            entry_load != entry.end() && store < entry_load && load->slot == i.slot;
        if (!loaded_subject && i.inputs != candidate.test->inputs) continue;
        const auto &slot = f.slots[i.slot.value];
        if (!slot.owner || slot.inout || slot.parameter ||
            type(slot.type).kind != hir::TypeKind::NominalEnum)
          continue;
        if (!loaded_subject &&
            (slot.owner->kind != hir::OwnerKind::temporary ||
             h.nodes[slot.owner->identity].kind() == hir::NodeKind::read))
          continue;
        // Reject any extra store, address, move or early cleanup.
        bool live_on_edge = true;
        for (const auto *access : accesses[i.slot.value])
          if (access != &i && !(loaded_subject && access == load) &&
              access->op != Op::destroy)
            live_on_edge = false;
        for (const auto &before_test : entry)
          if (before_test.op == Op::destroy && before_test.slot == i.slot)
            live_on_edge = false;
        if (live_on_edge && safe_arm(candidate, i.slot)) {
          borrowed_pattern_copies.insert(*candidate.copy->result);
          borrowed_pattern_slots.insert(candidate.binding);
        }
      }
    }
  }

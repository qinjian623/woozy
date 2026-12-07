  // The verifiers have already checked the original owning slots, exits, and
  // enum tag facts. Keep those logical operations intact for validation. In a
  // closed Native build, two stack slots may share one actual Vec reference
  // when one is the private, still-live switch subject and the other a
  // read-only projection. An immediate move-return may instead take the
  // subject's one reference to a newly built String.
  std::set<ValueId> borrowed_pattern_copies;
  std::set<LocalSlotId> borrowed_pattern_slots;
  std::map<LocalSlotId, LocalSlotId> transferred_pattern_subjects;
  std::map<ValueId, LocalSlotId> checked_pattern_transfers;
  std::set<LocalSlotId> borrowed_text_patterns;
  std::map<size_t, std::vector<LocalSlotId>> restore_text_patterns_at_exit;
  std::map<const ir::Instruction *, std::vector<LocalSlotId>> restore_text_patterns_before;

  // The original enum copy already validated and retained this owner on
  // the exact matched tag. String is not a traced GC edge, so the same
  // stack-only borrowing is valid whether or not the program needs GC.
  // Test overflow at the original projection copy.
  llvm::Value *text_pattern_initial_owner(llvm::Value *value) {
    auto *owner = builder.CreateExtractValue(value, {3});
    auto *entry = builder.GetInsertBlock();
    auto *function = entry->getParent();
    auto *choose = llvm::BasicBlock::Create(context, "pattern.text.choose", function);
    auto *inspect = llvm::BasicBlock::Create(context, "pattern.text.inspect", function);
    auto *retain = llvm::BasicBlock::Create(context, "pattern.text.retain", function);
    auto *done = llvm::BasicBlock::Create(context, "pattern.text.done", function);
    builder.CreateCondBr(builder.CreateIsNull(owner), done, choose);
    builder.SetInsertPoint(choose);
    auto *unobserved = builder.CreateAnd(builder.CreateIsNull(vec_observer()),
        builder.CreateIsNotNull(single_thread_vec_marker()));
    builder.CreateCondBr(unobserved, inspect, retain);
    builder.SetInsertPoint(inspect);
    auto *refs = builder.CreateLoad(builder.getInt64Ty(), owner);
    refs->setAlignment(llvm::Align(8));
    refs->setAtomic(llvm::AtomicOrdering::Monotonic);
    auto *invalid = builder.CreateICmpUGE(builder.CreateSub(refs, builder.getInt64(1)),
                                         builder.getInt64(UINT64_MAX - 1));
    builder.CreateCondBr(invalid, retain, done);
    builder.SetInsertPoint(retain);
    runtime("lang_handle_retain_v1", builder.getVoidTy(), {owner});
    builder.CreateBr(done);
    builder.SetInsertPoint(done);
    auto *owned = builder.CreatePHI(builder.getInt1Ty(), 3);
    owned->addIncoming(builder.getFalse(), entry);
    owned->addIncoming(builder.getFalse(), inspect);
    owned->addIncoming(builder.getTrue(), retain);
    return owned;
  }

  void restore_text_pattern(LocalSlotId slot) {
    auto *function = builder.GetInsertBlock()->getParent();
    auto *restore = llvm::BasicBlock::Create(context, "pattern.text.restore", function);
    auto *done = llvm::BasicBlock::Create(context, "pattern.text.owned", function);
    auto *flag = active.at(slot.value);
    builder.CreateCondBr(builder.CreateLoad(builder.getInt1Ty(), flag), done, restore);
    builder.SetInsertPoint(restore);
    auto id = current_function->slots.at(slot.value).type;
    copy_value(id, builder.CreateLoad(lower_type(id), slots.at(slot.value)));
    builder.CreateStore(builder.getTrue(), flag);
    builder.CreateBr(done);
    builder.SetInsertPoint(done);
  }

  void copy_or_transfer_pattern_payload(TypeId payload, llvm::Value *value,
                                        LocalSlotId subject) {
    const auto compact = *vec_swap_take_compact_owner(payload);
    const auto kind = type(payload).kind;
    auto *owner = kind == hir::TypeKind::NominalStruct
                      ? builder.CreateExtractValue(value, {0})
                      : value;
    auto *fn = builder.GetInsertBlock()->getParent();
    auto *inspect = llvm::BasicBlock::Create(context, "pattern.transfer.inspect", fn);
    auto *transfer = llvm::BasicBlock::Create(context, "pattern.transfer.move", fn);
    auto *copy = llvm::BasicBlock::Create(context, "pattern.transfer.copy", fn);
    auto *done = llvm::BasicBlock::Create(context, "pattern.transfer.done", fn);
    auto *eligible = builder.CreateAnd(builder.CreateIsNotNull(owner),
                                       builder.CreateNot(vec_rc_requires_runtime()));
    if (compact)
      eligible = builder.CreateAnd(eligible,
          builder.CreateIsNotNull(single_thread_owner_marker(true)));
    builder.CreateCondBr(eligible, inspect, copy);
    builder.SetInsertPoint(inspect);
    auto *refs = builder.CreateLoad(builder.getInt64Ty(), owner);
    refs->setAlignment(llvm::Align(8));
    if (!compact) vec_memory(refs, true);
    // The original projection creates one extra strong reference. Preserve
    // its overflow behavior before reusing the owned subject's reference.
    auto *room = builder.CreateICmpULT(builder.CreateSub(refs, builder.getInt64(1)),
                                       builder.getInt64(UINT64_MAX - 1));
    builder.CreateCondBr(room, transfer, copy);
    builder.SetInsertPoint(transfer);
    builder.CreateStore(builder.getFalse(), active.at(subject.value));
    builder.CreateBr(done);
    builder.SetInsertPoint(copy);
    copy_value(payload, value);
    builder.CreateBr(done);
    builder.SetInsertPoint(done);
  }

  void find_borrowed_vec_patterns(const ir::Function &f) {
    borrowed_pattern_copies.clear();
    borrowed_pattern_slots.clear();
    transferred_pattern_subjects.clear();
    checked_pattern_transfers.clear();
    borrowed_text_patterns.clear();
    restore_text_patterns_at_exit.clear();
    restore_text_patterns_before.clear();
    const auto &h = input.hir.module();
    if (!closed_layout_world || f.async)
      return;

    using ir::Op;
    // Start with an exact, single-predecessor tag match. Each operation
    // below separately proves how long the subject can hold the projection.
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
      const auto &arm = f.blocks[b];
      const auto &row = arm.instructions;
      if (incoming[b] != 1 || row.size() < 4 ||
          row[0].op != Op::enum_payload || row[1].op != Op::copy ||
          row[2].op != Op::store || row[1].inputs[0] != *row[0].result ||
          row[2].inputs[0] != *row[1].result ||
          (type(row[1].type).kind != hir::TypeKind::Vec &&
           type(row[1].type).kind != hir::TypeKind::String &&
           !(single_thread_vec_refs && vec_swap_take_compact_owner(row[1].type))))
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

    // Initially cover native constructors whose successful result carries one
    // freshly allocated, ordinary String (or the ownerless empty string).
    // This avoids alias/resource callbacks and observable retain overflow.
    auto fresh_text_result = [](const ir::Instruction *producer) {
      if (!producer || producer->op != Op::system_call || !producer->system)
        return false;
      switch (*producer->system) {
      case hir::SystemOperation::text_from_bytes:
      case hir::SystemOperation::text_from_bytes_range:
      case hir::SystemOperation::text_from_rune:
        return true;
      default:
        return false;
      }
    };
    auto text_result_shape = [&](TypeId id, TypeId payload, SymbolId selected) {
      const auto &result = type(id);
      const auto &decl = aggregates.declaration(id);
      const auto &variants = decl.variants;
      if (result.type_args.size() != 2 || result.type_args[0] != payload ||
          decl.params.size() != 2 || variants.size() != 2 ||
          variants[0].symbol != selected || variants[0].payload.size() != 1 ||
          variants[1].payload.size() != 1)
        return false;
      const auto &error = type(result.type_args[1]);
      const auto &ok_payload = type(variants[0].payload[0].type);
      const auto &error_payload = type(variants[1].payload[0].type);
      return error.kind == hir::TypeKind::SignedInt && error.bits == 32 &&
             ok_payload.kind == hir::TypeKind::TypeParameter &&
             ok_payload.declaration == decl.params[0].symbol &&
             error_payload.kind == hir::TypeKind::TypeParameter &&
             error_payload.declaration == decl.params[1].symbol;
    };
    auto safe_transfer = [&](const Candidate &candidate, LocalSlotId subject,
                             std::optional<LocalSlotId> moved_source = {}) {
      const auto &arm = f.blocks[candidate.block];
      const auto &row = arm.instructions;
      if (row.size() != (moved_source ? 11u : 10u) ||
          arm.terminator.kind != ir::Exit::return_ || row[3].op != Op::move)
        return false;
      if (moved_source && (row[10].op != Op::destroy || row[10].slot != *moved_source))
        return false;
      // Only an immediate return that already moves the binding. No calls,
      // cleanup, extra projection, address or other exit can use this owner.
      if (unique_user(*row[0].result, Op::copy) != &row[1] ||
          unique_user(*row[1].result, Op::store) != &row[2] ||
          accesses[candidate.binding.value].size() != 3 ||
          row[3].slot != candidate.binding ||
          !row[3].result || row[4].op != Op::store || row[5].op != Op::take ||
          row[5].slot != row[4].slot ||
          row[4].slot == subject || row[4].slot == candidate.binding ||
          accesses[row[4].slot.value].size() != 2 ||
          row[6].op != Op::exit_begin || !row[6].exit ||
          row[6].exit->kind != hir::ExitKind::return_ ||
          row[7].op != Op::save_output ||
          row[8].op != Op::destroy || row[8].slot != candidate.binding ||
          row[9].op != Op::destroy || row[9].slot != subject)
        return false;
      const auto result = *row[3].result;
      const auto uses_only_result = [result](const std::vector<ValueId> &inputs) {
        return inputs.size() == 1 && inputs.front() == result;
      };
      return uses_only_result(row[4].inputs) && uses_only_result(row[6].inputs) &&
             uses_only_result(row[7].inputs) && uses_only_result(arm.terminator.inputs) &&
             uses[result].size() == 4;
    };

    // Check an already owned Option whose only live payload is the selected
    // field, then follow its exact defining ownership moves. The swap-take
    // producer checks copy effects and refcount room itself. For an ordinary
    // pop, the Copy instruction still needs those checks before transferring
    // the subject's reference.
    auto guarded_option_transfer = [&](const Candidate &candidate,
                                       const ir::Instruction &subject_store,
                                       const ir::Instruction *subject_move,
                                       hir::SystemOperation expected) {
      if (!single_thread_vec_refs || !subject_move || subject_move->op != Op::move)
        return false;
      const auto subject = subject_store.slot;
      const auto source = subject_move->slot;
      if (subject == source || candidate.binding == source ||
          !safe_transfer(candidate, subject, source)) return false;
      const auto &option = type(f.slots[subject.value].type);
      const auto &declaration = aggregates.declaration(f.slots[subject.value].type);
      if (option.type_args.size() != 1 || option.type_args[0] != candidate.copy->type ||
          declaration.params.size() != 1 || declaration.variants.size() != 2 ||
          !declaration.variants[0].payload.empty() ||
          declaration.variants[1].symbol != candidate.test->variant ||
          declaration.variants[1].payload.size() != 1)
        return false;
      const auto &payload = type(declaration.variants[1].payload[0].type);
      if (payload.kind != hir::TypeKind::TypeParameter ||
          payload.declaration != declaration.params[0].symbol)
        return false;
      const auto &source_slot = f.slots[source.value];
      if (source_slot.parameter || source_slot.inout || stores[source.value] != 1 ||
          source_slot.type != f.slots[subject.value].type)
        return false;
      const ir::Instruction *source_store = nullptr;
      for (const auto *access : accesses[source.value]) {
        if (access->op == Op::store) source_store = access;
        else if (access != subject_move && access->op != Op::destroy) return false;
      }
      if (!source_store || source_store->inputs.size() != 1) return false;
      const auto origin = definitions.find(source_store->inputs[0]);
      if (origin == definitions.end()) return false;
      const auto *producer = origin->second;
      if (producer->op != Op::system_call ||
          producer->system != expected ||
          uses[*producer->result].size() != 2)
        return false;
      const ir::Instruction *temporary_store = nullptr;
      for (const auto &use : uses[*producer->result]) {
        if (use.instruction == source_store) continue;
        if (!use.instruction || use.instruction->op != Op::store) return false;
        temporary_store = use.instruction;
      }
      if (!temporary_store || temporary_store->slot == subject ||
          temporary_store->slot == source ||
          temporary_store->slot == candidate.binding ||
          stores[temporary_store->slot.value] != 1)
        return false;
      const ir::Instruction *take = nullptr;
      for (const auto *access : accesses[temporary_store->slot.value]) {
        if (access->op == Op::take && !take) take = access;
        else if (access != temporary_store) return false;
      }
      if (!take) return false;

      // No instructions that could mutate an alias or produce callbacks
      // between the checked result and the matched successful projection.
      const std::array chain{producer, temporary_store, take, source_store,
                             subject_move, &subject_store, candidate.test};
      size_t next = 0;
      for (const auto &i : f.blocks[predecessor[candidate.block]].instructions) {
        if (next < chain.size() && &i == chain[next]) { ++next; continue; }
        if (next == 0) continue;
        if (i.op != Op::ownership_begin && i.op != Op::ownership_end &&
            i.op != Op::end_borrow) return false;
      }
      return next == chain.size();
    };

    // A selected String can borrow the enum's retained payload until the
    // first effect on each path. Restore the ordinary owner before that
    // effect, so even reentrant calls see the original reference count.
    auto plan_text_comparison = [&](const Candidate &candidate) {
      if (!single_thread_vec_refs || !f.handlers.empty()) return;
      const auto &row = f.blocks[candidate.block].instructions;
      if (unique_user(*row[0].result, Op::copy) != &row[1] ||
          unique_user(*row[1].result, Op::store) != &row[2])
        return;
      const ir::Instruction *load = nullptr;
      for (const auto *access : accesses[candidate.binding.value]) {
        if (access == &row[2] || access->op == Op::destroy ||
            access->op == Op::begin_borrow) continue;
        if (access->op != Op::load || load) return;
        load = access;
      }
      if (!load) return;
      const auto *borrow = unique_user(*load->result, Op::borrow);
      if (!borrow) return;
      for (const auto *access : accesses[candidate.binding.value])
        if (access->op == Op::begin_borrow &&
            (access->inputs.size() != 1 || access->inputs[0] != *borrow->result))
          return;
      const ir::Instruction *comparison = nullptr;
      for (const auto &use : uses[*borrow->result]) {
        if (!use.instruction) return;
        const auto &i = *use.instruction;
        if (i.op == Op::begin_borrow) continue;
        if (comparison) return;
        if (i.op == Op::call && i.origin && use.operand != 0) {
          const auto &origin = call_origin(i.origin, i.source);
          if (origin.kind != hir::CalleeKind::direct || !origin.direct_symbol ||
              !string_comparison(*origin.direct_symbol))
            return;
        } else if (i.op != Op::binary || i.binary < hir::BinaryOp::equal ||
                   i.binary > hir::BinaryOp::greater_equal ||
                   type(i.type).kind != hir::TypeKind::Bool) {
          return;
        }
        comparison = &i;
      }
      if (!comparison) return;

      auto passive = [&](const ir::Instruction &i) {
        switch (i.op) {
        case Op::load: case Op::borrow: case Op::constant: case Op::field_read:
        case Op::ownership_begin: case Op::ownership_end: case Op::exit_begin:
        case Op::begin_borrow: case Op::end_borrow: case Op::save_output:
          return true;
        case Op::function:
          return i.inputs.empty();
        case Op::unary: case Op::binary: case Op::convert:
          return scalar(i.type);
        case Op::store:
          return local_scalar(i.slot);
        case Op::vec_read:
          return type(definitions.at(i.inputs[0])->type).kind == hir::TypeKind::Vec &&
                 !owning(i.type);
        default:
          return false;
        }
      };
      auto compare = row.begin() + 3;
      while (compare != row.end() && &*compare != comparison) {
        if (!passive(*compare)) return;
        ++compare;
      }
      if (compare == row.end()) return;

      std::vector<const ir::Instruction *> before;
      std::vector<size_t> exits;
      std::vector<std::pair<size_t, size_t>> pending{
          {candidate.block, static_cast<size_t>(compare - row.begin()) + 1}};
      std::set<size_t> visited;
      bool clean_exit = false;
      while (!pending.empty()) {
        const auto [b, first] = pending.back();
        pending.pop_back();
        if (!visited.insert(b).second) return;
        const auto &block = f.blocks[b];
        size_t next = first;
        for (; next < block.instructions.size(); ++next) {
          const auto &i = block.instructions[next];
          if (i.op == Op::destroy && i.slot == candidate.binding) {
            clean_exit = true;
            break;
          }
          if (!passive(i)) {
            before.push_back(&i);
            break;
          }
        }
        if (next != block.instructions.size()) continue;
        const auto &exit = block.terminator;
        // No shared blocks or backedges while the slot is only borrowed.
        if ((exit.kind == ir::Exit::branch || exit.kind == ir::Exit::conditional) &&
            std::all_of(exit.targets.begin(), exit.targets.end(), [&](auto target) {
              return incoming[target.value] == 1;
            })) {
          for (auto target : exit.targets) pending.emplace_back(target.value, 0);
        } else {
          exits.push_back(b);
        }
      }
      if (!clean_exit) return;
      for (const auto *i : before)
        restore_text_patterns_before[i].push_back(candidate.binding);
      for (auto b : exits)
        restore_text_patterns_at_exit[b].push_back(candidate.binding);
      borrowed_text_patterns.insert(candidate.binding);
      borrowed_pattern_copies.insert(*candidate.copy->result);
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
        if (!live_on_edge)
          continue;
        if (type(candidate.copy->type).kind == hir::TypeKind::String) {
          if (!loaded_subject && fresh_text_result(load) && load->origin &&
              load->origin->value == slot.owner->identity &&
              text_result_shape(slot.type, candidate.copy->type, candidate.test->variant) &&
              safe_transfer(candidate, i.slot)) {
            borrowed_pattern_copies.insert(*candidate.copy->result);
            transferred_pattern_subjects.emplace(candidate.binding, i.slot);
          } else if (!loaded_subject && load && load->op == Op::vec_read &&
                     type(definitions.at(load->inputs[0])->type).kind == hir::TypeKind::Vec) {
            // VecRead copied the enum and retained this active variant's
            // String. Never rely on an inferred last arm or on a read-only
            // Vec projection masquerading as an owning enum.
            plan_text_comparison(candidate);
          }
        } else if (!loaded_subject &&
                   (guarded_option_transfer(candidate, i, load,
                                            hir::SystemOperation::vec_try_swap_take) ||
                    guarded_option_transfer(candidate, i, load,
                                            hir::SystemOperation::vec_try_erase_trivial))) {
          borrowed_pattern_copies.insert(*candidate.copy->result);
          transferred_pattern_subjects.emplace(candidate.binding, i.slot);
        } else if (!loaded_subject && guarded_option_transfer(
                       candidate, i, load, hir::SystemOperation::vec_pop)) {
          checked_pattern_transfers.emplace(*candidate.copy->result, i.slot);
        } else if (type(candidate.copy->type).kind == hir::TypeKind::Vec &&
                   safe_arm(candidate, i.slot)) {
          borrowed_pattern_copies.insert(*candidate.copy->result);
          borrowed_pattern_slots.insert(candidate.binding);
        }
      }
    }
  }

  std::optional<std::map<SymbolId, TypeId>> compact_box_accessors;
  std::set<ValueId> borrowed_box_elements;

  // Recognize verified wrappers around exactly one direct compact-cell access.
  // The value is the exact Box receiver type used by the one system call.
  std::optional<TypeId> compact_box_accessor(const ir::Function &f) {
    using ir::Op;
    const auto &sig = type(f.signature);
    const auto arity = sig.parameters.size();
    if (f.async || !f.handlers.empty() || f.blocks.size() != 1 ||
        sig.throws_type || (arity != 1 && arity != 2) || f.slots.size() != arity)
      return std::nullopt;
    const auto hf = hir_functions.find(f.symbol);
    if (hf == hir_functions.end() || !hf->second->captures.empty())
      return std::nullopt;
    for (size_t i = 0; i < arity; ++i)
      if (f.slots[i].parameter != i || f.slots[i].inout ||
          f.slots[i].owning_parameter ||
          sig.parameters[i].mode != hir::ParamMode::ordinary)
        return std::nullopt;
    const auto receiver = sig.parameters[0].type;
    const auto &box = type(receiver);
    if (box.kind != hir::TypeKind::NominalStruct || box.type_args.size() != 1)
      return std::nullopt;
    const auto element = box.type_args[0];
    if (!compact_box_element(element) ||
        (arity == 1 && sig.result != element) ||
        (arity == 2 && (sig.parameters[1].type != element ||
                        type(sig.result).kind != hir::TypeKind::Unit)))
      return std::nullopt;
    const auto fields = aggregates.fields(receiver);
    if (fields.size() != 1) return std::nullopt;
    const auto &cell = type(fields.front().type);
    if (cell.kind != hir::TypeKind::BoxCell ||
        cell.type_args != std::vector<TypeId>{element})
      return std::nullopt;
    const auto &block = f.blocks.front();
    if (!block.parameters.empty() || block.terminator.kind != ir::Exit::return_)
      return std::nullopt;
    const auto operation = arity == 1 ? hir::SystemOperation::box_cell_get
                                     : hir::SystemOperation::box_cell_set;
    std::map<ValueId, size_t> formals;
    std::set<ValueId> canonical_units;
    std::optional<ValueId> system_result;
    bool found = false;
    for (const auto &i : block.instructions) {
      switch (i.op) {
      case Op::load:
        if (!i.result || i.slot.value >= arity) return std::nullopt;
        formals.emplace(*i.result, i.slot.value);
        break;
      case Op::borrow: {
        if (!i.result || i.inputs.size() != 1) return std::nullopt;
        const auto formal = formals.find(i.inputs[0]);
        if (formal == formals.end()) return std::nullopt;
        formals.emplace(*i.result, formal->second);
        break;
      }
      case Op::begin_borrow: case Op::end_borrow:
      case Op::ownership_begin: case Op::ownership_end:
        break;
      case Op::constant:
        if (type(i.type).kind != hir::TypeKind::Unit) return std::nullopt;
        if (i.result) canonical_units.insert(*i.result);
        break;
      case Op::system_call:
        if (found || !i.result || i.system != operation ||
            i.inputs.size() != arity)
          return std::nullopt;
        for (size_t n = 0; n < arity; ++n) {
          const auto formal = formals.find(i.inputs[n]);
          if (formal == formals.end() || formal->second != n)
            return std::nullopt;
        }
        system_result = *i.result;
        if (type(i.type).kind == hir::TypeKind::Unit)
          canonical_units.insert(*i.result);
        found = true;
        break;
      default:
        return std::nullopt;
      }
    }
    const auto &returned = block.terminator.inputs;
    if (!found || returned.size() != 1) return std::nullopt;
    if (arity == 1) {
      if (!system_result || returned[0] != *system_result) return std::nullopt;
    } else if (!canonical_units.contains(returned[0])) {
      return std::nullopt;
    }
    return receiver;
  }

  void identify_borrowed_box_elements(const ir::Function &f) {
    using ir::Op;
    borrowed_box_elements.clear();
    if (!closed_gc_world || !single_thread_vec_refs || f.async ||
        !f.handlers.empty() || !borrowed_text_patterns.empty())
      return;
    if (!compact_box_accessors) {
      compact_box_accessors.emplace();
      for (const auto &fn : input.functions)
        if (const auto receiver = compact_box_accessor(fn))
          compact_box_accessors->emplace(fn.symbol, *receiver);
    }
    if (compact_box_accessors->empty()) return;
    struct Access { ValueId value; LocalSlotId temporary; };
    std::vector<Access> accesses;
    for (const auto &block : f.blocks) {
      const auto &row = block.instructions;
      std::map<ValueId, const ir::Instruction *> definitions;
      for (size_t n = 0; n + 1 < row.size(); ++n) {
        const auto &read = row[n];
        if (read.result) definitions.emplace(*read.result, &read);
        if (read.op != Op::vec_read || !read.result) continue;
        const auto &store = row[n + 1];
        if (store.op != Op::store || store.inputs != std::vector<ValueId>{*read.result})
          continue;
        const auto &temporary = f.slots[store.slot.value];
        if (!temporary.owner || temporary.owner->kind != hir::OwnerKind::temporary)
          continue;
        const auto receiver = definitions.find(read.inputs[0]);
        if (receiver == definitions.end() || receiver->second->op != Op::borrow ||
            type(receiver->second->type).kind != hir::TypeKind::Vec)
          continue;
        const auto definition = definitions.find(receiver->second->inputs[0]);
        if (definition == definitions.end() || definition->second->op != Op::load)
          continue;
        const auto root = definition->second->slot;
        const auto &anchor = f.slots[root.value];
        if (anchor.parameter || anchor.inout || !anchor.owner ||
            anchor.owner->kind != hir::OwnerKind::binding)
          continue;
        // A read-plan slot is its binding slot, not the temporary here. Check
        // the value itself and both the Vec anchor and the actual temporary.
        auto conflicts = [&](ValueId value, LocalSlotId slot) {
          if (projected_vec_reads.contains(value) ||
              projected_vec_temporaries.contains(slot) ||
              borrowed_pattern_slots.contains(slot))
            return true;
          return borrowed_vec_reads &&
              (borrowed_vec_reads->reads.contains(value) ||
               borrowed_vec_reads->bindings.contains(slot));
        };
        if (conflicts(*read.result, root) ||
            conflicts(*read.result, store.slot))
          continue;

        bool borrowed = false;
        bool called = false;
        // Keep proving the lifetime until Destroy, even after the call.
        // A later argument in the expression might otherwise mutate the Vec.
        for (size_t next = n + 2; next < row.size(); ++next) {
          const auto &effect = row[next];
          switch (effect.op) {
          case Op::ownership_begin: case Op::ownership_end: case Op::end_borrow:
            continue;
          case Op::begin_borrow:
            if (!borrowed && effect.slot == store.slot && effect.inputs == store.inputs) {
              borrowed = true;
              continue;
            }
            break;
          case Op::load:
            if (index_integer(type(effect.type).kind) && !f.slots[effect.slot.value].inout)
              continue;
            break;
          case Op::constant:
            if (index_integer(type(effect.type).kind)) continue;
            break;
          case Op::binary:
            if (index_integer(type(effect.type).kind) &&
                (effect.binary == hir::BinaryOp::add ||
                 effect.binary == hir::BinaryOp::subtract ||
                 effect.binary == hir::BinaryOp::multiply))
              continue;
            break;
          case Op::store:
            if (index_integer(type(f.slots[effect.slot.value].type).kind) &&
                !f.slots[effect.slot.value].inout)
              continue;
            break;
          case Op::call:
            if (!called && borrowed && effect.origin && effect.inputs.size() >= 2 &&
                effect.inputs[1] == *read.result) {
              const auto &call = call_origin(effect.origin, effect.source);
              if (call.kind == hir::CalleeKind::direct && call.direct_symbol) {
                const auto accessor =
                    compact_box_accessors->find(*call.direct_symbol);
                if (accessor != compact_box_accessors->end() &&
                    accessor->second == read.type) {
                  called = true;
                  continue;
                }
              }
            }
            break;
          case Op::destroy:
            if (borrowed && called && effect.slot == store.slot)
              accesses.push_back({*read.result, store.slot});
            break;
          default:
            break;
          }
          break;
        }
      }
    }

    if (accesses.empty()) return;
    std::map<ValueId, size_t> uses;
    std::map<LocalSlotId, size_t> accesses_by_slot;
    std::map<LocalSlotId, size_t> destroys;
    for (const auto &block : f.blocks) {
      for (const auto &i : block.instructions) {
        for (auto value : i.inputs) ++uses[value];
        switch (i.op) {
        case Op::load: case Op::address: case Op::store: case Op::move:
        case Op::begin_borrow: case Op::take:
        case Op::iteration_begin: case Op::iteration_end: case Op::iteration_test:
        case Op::iteration_read: case Op::iteration_next:
          ++accesses_by_slot[i.slot];
          break;
        case Op::destroy:
          ++destroys[i.slot];
          break;
        default:
          break;
        }
      }
      for (auto value : block.terminator.inputs) ++uses[value];
    }
    for (const auto &access : accesses)
      if (uses[access.value] == 3 &&
          accesses_by_slot[access.temporary] == 2 &&
          destroys[access.temporary] == 1)
        borrowed_box_elements.insert(access.value);
  }

  llvm::Value *emit_borrowed_box_element(const ir::Instruction &i,
                                         llvm::Value *vec, TypeId element,
                                         llvm::Value *index) {
    auto *value = checked_vec_load(vec, element, index);
    auto *owner = builder.CreateExtractValue(value, {0});
    auto *null = llvm::ConstantPointerNull::get(builder.getPtrTy());
    auto *allowed = builder.CreateAnd(
        builder.CreateNot(vec_rc_requires_runtime()),
        builder.CreateAnd(builder.CreateICmpNE(single_thread_owner_marker(true), null),
                          builder.CreateICmpNE(owner, null)));
    auto blocks = gc_free_vec_begin(allowed);
    auto *ready = llvm::BasicBlock::Create(context, "box.element.borrowed",
                                          builder.GetInsertBlock()->getParent());
    auto *refs = builder.CreateLoad(builder.getInt64Ty(), owner);
    auto *invalid = builder.CreateICmpUGE(builder.CreateSub(refs, builder.getInt64(1)),
                                          builder.getInt64(~uint64_t{1}));
    builder.CreateCondBr(invalid, blocks.fallback, ready);
    builder.SetInsertPoint(ready);
    builder.CreateBr(blocks.done);
    builder.SetInsertPoint(blocks.fallback);
    copy_value(element, value);
    auto *owned_end = builder.GetInsertBlock();
    builder.CreateBr(blocks.done);
    builder.SetInsertPoint(blocks.done);
    auto *owned = builder.CreatePHI(builder.getInt1Ty(), 2);
    owned->addIncoming(builder.getFalse(), ready);
    owned->addIncoming(builder.getTrue(), owned_end);
    getter_temporary_owned.emplace(*i.result, owned);
    return value;
  }

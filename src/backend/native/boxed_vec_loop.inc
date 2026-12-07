  struct BoxLoop {
    LocalSlotId index, vec;
    const ir::Instruction *limit;
    TypeId box, payload;
    size_t header;
    std::vector<const ir::Instruction *> update;
  };

  static bool box_loop_marker(ir::Op op) {
    return op == ir::Op::ownership_begin || op == ir::Op::ownership_end ||
           op == ir::Op::begin_borrow || op == ir::Op::end_borrow;
  }

  bool unit_box_loop_step(const ir::BasicBlock &step, LocalSlotId index,
                          size_t header, TypeId word) {
    using ir::Op;
    const auto &r = step.instructions;
    return step.parameters.empty() && step.terminator.kind == ir::Exit::branch &&
        step.terminator.targets[0].value == header && r.size() >= 5 &&
        r[0].op == Op::address && r[0].slot == index && r[0].type == word &&
        r[1].op == Op::load_indirect && r[1].type == word &&
        r[1].inputs == std::vector<ValueId>{*r[0].result} &&
        r[2].op == Op::constant && r[2].type == word && r[2].bits == 1 &&
        r[3].op == Op::binary && r[3].binary == hir::BinaryOp::add &&
        r[3].type == word && r[3].inputs == std::vector<ValueId>{*r[1].result, *r[2].result} &&
        r[4].op == Op::store_indirect &&
        r[4].inputs == std::vector<ValueId>{*r[0].result, *r[3].result} &&
        std::all_of(r.begin() + 5, r.end(), [](const auto &i) { return box_loop_marker(i.op); });
  }

  // Reuse the proof that the two accesses borrow the same compact Box. Only
  // nonescaping scalar computations and verified get/set calls may run while
  // the Vec descriptor is cached. Match lowered operations, not names.
  std::optional<BoxLoop> match_box_loop_body(const ir::Function &f,
      const ir::BasicBlock &body, const ir::Instruction &index,
      const ir::Instruction &limit, size_t header) {
    using ir::Op;
    const auto &row = body.instructions;
    std::vector<size_t> reads;
    for (size_t n = 0; n < row.size(); ++n)
      if (row[n].op == Op::vec_read) reads.push_back(n);
    if (reads.size() != 2) return std::nullopt;
    const auto first = reads[0], second = reads[1];
    const auto &get_box = row[first];
    const auto &set_box = row[second];
    if (!get_box.result || !set_box.result || second + 1 >= row.size() ||
        first < 3 || second < first + 5)
      return std::nullopt;
    const auto fusion = fused_box_reads.find(*set_box.result);
    if (fusion == fused_box_reads.end() || fusion->second != *get_box.result)
      return std::nullopt;
    const auto operands = box_read_operands(f, row, first);
    if (!operands || operands->index != index.slot) return std::nullopt;

    const auto box_type = get_box.type;
    const auto payload_type = type(box_type).type_args.front();
    if (!index_integer(type(payload_type).kind)) return std::nullopt;
    const auto read_temp = row[first + 1].slot;
    const auto write_temp = row[second + 1].slot;
    BoxLoop loop{index.slot, operands->root, &limit, box_type, payload_type, header, {}};
    std::set<ValueId> scalars;
    std::map<ValueId, SymbolId> callees;
    bool getter = false, setter = false;
    for (size_t n = 0; n < row.size(); ++n) {
      if (n == first - 3) { n = first + 1; continue; }
      if (n == second - 3) { n = second + 1; continue; }
      const auto &i = row[n];
      if (box_loop_marker(i.op)) continue;
      if (i.op == Op::destroy && (i.slot == read_temp || i.slot == write_temp)) continue;
      if (i.op == Op::function && i.result && i.inputs.empty()) {
        callees.emplace(*i.result, i.function);
        continue;
      }
      if (i.op == Op::call) {
        if (!i.origin || !i.result || (i.inputs.size() != 2 && i.inputs.size() != 3))
          return std::nullopt;
        const auto callee = callees.find(i.inputs[0]);
        const auto &origin = call_origin(i.origin, i.source);
        if (callee == callees.end() || origin.kind != hir::CalleeKind::direct ||
            origin.direct_symbol != callee->second ||
            !compact_box_accessors->contains(callee->second) ||
            compact_box_accessors->at(callee->second) != box_type)
          return std::nullopt;
        callees.erase(callee);
        if (!getter && i.inputs.size() == 2 && i.inputs[1] == *get_box.result) {
          getter = true;
        } else if (getter && !setter && i.inputs.size() == 3 &&
                   i.inputs[1] == *set_box.result && scalars.contains(i.inputs[2])) {
          setter = true;
        } else {
          return std::nullopt;
        }
      } else {
        switch (i.op) {
        case Op::constant:
          if (!index_integer(type(i.type).kind)) return std::nullopt;
          break;
        case Op::load: case Op::store:
          if (f.slots[i.slot.value].inout ||
              !index_integer(type(f.slots[i.slot.value].type).kind) ||
              (i.op == Op::store && (i.slot == index.slot ||
               (limit.op == Op::load && i.slot == limit.slot))))
            return std::nullopt;
          break;
        case Op::binary:
          if (!index_integer(type(i.type).kind) ||
              (i.binary != hir::BinaryOp::add && i.binary != hir::BinaryOp::subtract &&
               i.binary != hir::BinaryOp::multiply))
            return std::nullopt;
          break;
        default: return std::nullopt;
        }
        if (!std::all_of(i.inputs.begin(), i.inputs.end(),
                        [&](auto id) { return scalars.contains(id); }))
          return std::nullopt;
      }
      loop.update.push_back(&i);
      if (i.result && index_integer(type(i.type).kind)) scalars.insert(*i.result);
    }
    if (!getter || !setter || !callees.empty()) return std::nullopt;
    return loop;
  }

  std::map<size_t, BoxLoop> identify_box_loops(const ir::Function &f) {
    using ir::Op;
    std::map<size_t, BoxLoop> loops;
    if (!single_thread_vec_refs || fused_box_reads.empty() ||
        !borrowed_text_patterns.empty()) return loops;
    std::vector<std::vector<size_t>> incoming(f.blocks.size());
    for (size_t from = 0; from < f.blocks.size(); ++from)
      for (auto to : f.blocks[from].terminator.targets)
        incoming[to.value].push_back(from);

    for (size_t head = 1; head < f.blocks.size(); ++head) {
      const auto &header = f.blocks[head];
      const auto &r = header.instructions;
      const auto &condition = header.terminator;
      if (incoming[head].size() != 2 || !header.parameters.empty() ||
          condition.kind != ir::Exit::conditional || r.size() < 3 ||
          r[0].op != Op::load || type(r[0].type).kind != hir::TypeKind::Usize ||
          f.slots[r[0].slot.value].inout ||
          (r[1].op != Op::constant && r[1].op != Op::load) ||
          r[1].type != r[0].type ||
          (r[1].op == Op::load && (r[1].slot == r[0].slot || f.slots[r[1].slot.value].inout)) ||
          r[2].op != Op::binary || r[2].binary != hir::BinaryOp::less ||
          r[2].inputs != std::vector<ValueId>{*r[0].result, *r[1].result} ||
          condition.inputs != std::vector<ValueId>{*r[2].result} ||
          !std::all_of(r.begin() + 3, r.end(), [](const auto &i) { return box_loop_marker(i.op); }))
        continue;
      const auto body = condition.targets[0].value;
      const auto done = condition.targets[1].value;
      if (body == head || done == head || done == body ||
          incoming[body] != std::vector<size_t>{head} || !f.blocks[body].parameters.empty() ||
          f.blocks[body].terminator.kind != ir::Exit::branch)
        continue;
      const auto step = f.blocks[body].terminator.targets[0].value;
      if (step == head || step == body || step == done ||
          incoming[step] != std::vector<size_t>{body} ||
          !unit_box_loop_step(f.blocks[step], r[0].slot, head, r[0].type))
        continue;
      const auto &edges = incoming[head];
      if (edges[0] != step && edges[1] != step) continue;
      const auto before = edges[0] == step ? edges[1] : edges[0];
      if (before == done || f.blocks[before].terminator.kind != ir::Exit::branch)
        continue;
      if (auto loop = match_box_loop_body(f, f.blocks[body], r[0], r[1], head))
        loops.emplace(before, std::move(*loop));
    }
    return loops;
  }

  void emit_box_loop(const BoxLoop &loop, llvm::BasicBlock *original) {
    using ir::Op;
    auto *i64 = builder.getInt64Ty();
    auto *ptr = builder.getPtrTy();
    auto *fn = original->getParent();
    auto block = [&](const char *name) { return llvm::BasicBlock::Create(context, name, fn); };
    auto *check = block("box.loop.check");
    auto *bounds = block("box.loop.bounds");
    auto *next = block("box.loop.next");
    auto *inspect = block("box.loop.inspect");
    auto *update = block("box.loop.update");
    auto *resume = block("box.loop.resume");
    auto *index_slot = slots.at(loop.index.value);
    auto *start = builder.CreateLoad(i64, index_slot);
    llvm::Value *stop = loop.limit->op == Op::constant
        ? static_cast<llvm::Value *>(builder.getInt64(loop.limit->bits))
        : builder.CreateLoad(i64, slots.at(loop.limit->slot.value));
    builder.CreateCondBr(builder.CreateICmpULT(start, stop), check, original);

    builder.SetInsertPoint(check);
    auto *vec = builder.CreateLoad(ptr, slots.at(loop.vec.value));
    auto *enabled = builder.CreateAnd(gc_free_vec_allowed(), gc_free_vec_local_allowed());
    enabled = builder.CreateAnd(enabled, builder.CreateIsNotNull(single_thread_owner_marker(true)));
    enabled = builder.CreateAnd(enabled, builder.CreateIsNotNull(vec));
    builder.CreateCondBr(enabled, bounds, original);

    builder.SetInsertPoint(bounds);
    auto *data = vec_field(vec, 5, ptr);
    const auto cell_stride = stride(loop.box);
    llvm::Value *safe = builder.CreateICmpULE(stop, vec_field(vec, 1, i64));
    safe = builder.CreateAnd(safe, builder.CreateICmpULE(stop, vec_field(vec, 2, i64)));
    safe = builder.CreateAnd(safe, builder.CreateIsNotNull(data));
    safe = builder.CreateAnd(safe, builder.CreateICmpULE(
        stop, builder.getInt64(INT64_MAX / cell_stride + 1)));
    safe = builder.CreateAnd(safe, builder.CreateICmpEQ(
        vec_field(vec, 3, i64), builder.getInt64(cell_stride)));
    safe = builder.CreateAnd(safe, builder.CreateICmpEQ(
        vec_field(vec, 6, ptr), value_op(loop.box, true)));
    safe = builder.CreateAnd(safe, builder.CreateICmpEQ(
        vec_field(vec, 7, ptr), value_op(loop.box, false)));
    builder.CreateCondBr(safe, next, original);

    builder.SetInsertPoint(next);
    auto *index = builder.CreatePHI(i64, 2);
    index->addIncoming(start, bounds);
    auto *slot = builder.CreateGEP(lower_type(loop.box), data, index);
    auto *owner = builder.CreateLoad(ptr, slot);
    vec_memory(owner, false);
    builder.CreateCondBr(builder.CreateIsNotNull(owner), inspect, resume);
    builder.SetInsertPoint(inspect);
    auto *refs = builder.CreateLoad(i64, owner);
    builder.CreateCondBr(builder.CreateICmpUGE(builder.CreateAdd(refs, builder.getInt64(1)),
                                               builder.getInt64(2)), update, resume);

    builder.SetInsertPoint(update);
    auto *address = compact_box_payload(owner);
    std::map<ValueId, llvm::Value *> scalar;
    for (const auto *i : loop.update) {
      llvm::Value *value = nullptr;
      switch (i->op) {
      case Op::call:
        if (i->inputs.size() == 2) {
          auto *load = builder.CreateLoad(lower_type(loop.payload), address);
          vec_memory(load, false);
          value = load;
        } else {
          vec_memory(builder.CreateStore(scalar.at(i->inputs[2]), address), false);
        }
        break;
      case Op::constant: value = llvm::ConstantInt::get(lower_type(i->type), i->bits); break;
      case Op::load:
        value = i->slot == loop.index ? static_cast<llvm::Value *>(index)
                                     : builder.CreateLoad(lower_type(i->type), slots.at(i->slot.value));
        break;
      case Op::store: builder.CreateStore(scalar.at(i->inputs[0]), slots.at(i->slot.value)); break;
      case Op::binary: {
        auto *left = scalar.at(i->inputs[0]);
        auto *right = scalar.at(i->inputs[1]);
        if (i->binary == hir::BinaryOp::add) value = builder.CreateAdd(left, right);
        else if (i->binary == hir::BinaryOp::subtract) value = builder.CreateSub(left, right);
        else value = builder.CreateMul(left, right);
        break;
      }
      default: fail("unexpected operation in checked compact Box loop");
      }
      if (i->result && value) scalar.emplace(*i->result, value);
    }
    auto *after = builder.CreateAdd(index, builder.getInt64(1));
    index->addIncoming(after, update);
    builder.CreateCondBr(builder.CreateICmpULT(after, stop), next, resume);

    builder.SetInsertPoint(resume);
    auto *at = builder.CreatePHI(i64, 3);
    at->addIncoming(index, next);
    at->addIncoming(index, inspect);
    at->addIncoming(after, update);
    builder.CreateStore(at, index_slot);
    // Both completion and failure revisit the unmodified header, never the
    // precheck. The original loop owns the range test, cleanup and Panic.
    builder.CreateBr(original);
  }

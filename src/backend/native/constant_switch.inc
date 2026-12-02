  struct ConstantSwitch {
    uint64_t first;
    std::vector<uint64_t> values;
    uint64_t otherwise;
  };

  unsigned switch_integer_width(TypeId id) const {
    auto value = type(id);
    switch (value.kind) {
    case hir::TypeKind::SignedInt:
    case hir::TypeKind::UnsignedInt:
    case hir::TypeKind::Isize:
    case hir::TypeKind::Usize:
      return hir::bit_width(value, input.hir.config());
    default:
      return 0;
    }
  }

  // The verified CFG still contains the original comparisons, returns and
  // ownership checks. Match only an entire function with one read-only integer
  // parameter and terminal constant arms: no branch can skip a real operation.
  std::optional<ConstantSwitch> constant_switch(const ir::Function &f,
                                                const hir::Type &sig) const {
    constexpr size_t minimum_cases = 4; // A few compares need no data load.
    if (f.slots.size() != 1 || f.blocks.size() < 2 * minimum_cases + 1 ||
        !f.handlers.empty() || sig.throws_type || sig.parameters.size() != 1 ||
        sig.parameters[0].mode != hir::ParamMode::ordinary)
      return std::nullopt;
    const auto &slot = f.slots.front();
    const auto key_type = sig.parameters[0].type;
    const auto width = switch_integer_width(key_type);
    const auto result_width = switch_integer_width(sig.result);
    if (!width || width > 64 || !result_width || result_width > 64 ||
        slot.parameter != 0 || slot.inout || slot.owner || slot.owning_parameter ||
        slot.type != key_type)
      return std::nullopt;
    const auto &entry = f.blocks.front();
    if (entry.instructions.size() != 3) return std::nullopt;
    const auto &read = entry.instructions.front();
    if (read.op != ir::Op::load || read.slot.value != 0 ||
        read.type != key_type || !read.result)
      return std::nullopt;

    const auto mask = UINT64_MAX >> (64 - width);
    const auto bias = signed_(type(key_type)) ? uint64_t{1} << (width - 1) : 0;
    auto terminal_constant = [&](const ir::BasicBlock &block) -> std::optional<uint64_t> {
      const auto &exit = block.terminator;
      if (!block.parameters.empty() || block.instructions.size() != 1 ||
          exit.kind != ir::Exit::return_ || exit.exit || exit.inputs.size() != 1)
        return std::nullopt;
      const auto &value = block.instructions.front();
      if (value.op != ir::Op::constant || value.type != sig.result ||
          value.result != exit.inputs.front())
        return std::nullopt;
      return value.bits;
    };

    std::vector<bool> visited(f.blocks.size());
    std::map<uint64_t, uint64_t> cases;
    size_t block_id = 0;
    for (;;) {
      if (visited[block_id]) return std::nullopt;
      visited[block_id] = true;
      const auto &block = f.blocks[block_id];
      const auto &exit = block.terminator;
      if (exit.kind != ir::Exit::conditional) break;
      const size_t prefix = block_id == 0 ? 1 : 0;
      if (!block.parameters.empty() || exit.targets.size() != 2 ||
          exit.inputs.size() != 1 || block.instructions.size() != prefix + 2)
        return std::nullopt;
      const auto &key = block.instructions[prefix];
      const auto &compare = block.instructions[prefix + 1];
      if (key.op != ir::Op::constant || key.type != key_type || !key.result ||
          compare.op != ir::Op::binary || compare.binary != hir::BinaryOp::equal ||
          compare.inputs.size() != 2 || compare.inputs[0] != *read.result ||
          compare.inputs[1] != *key.result ||
          compare.result != exit.inputs.front())
        return std::nullopt;

      const auto hit = exit.targets[0].value;
      if (visited[hit]) return std::nullopt;
      visited[hit] = true;
      const auto value = terminal_constant(f.blocks[hit]);
      if (!value || !cases.emplace((key.bits & mask) ^ bias, *value).second)
        return std::nullopt;
      block_id = exit.targets[1].value;
    }
    const auto fallback = terminal_constant(f.blocks[block_id]);
    // No holes, duplicate keys, or unrelated blocks. The table is proportional
    // to the number of source cases, and the fallback is the original result.
    if (!fallback || cases.size() < minimum_cases ||
        f.blocks.size() != 2 * cases.size() + 1 ||
        cases.rbegin()->first - cases.begin()->first != cases.size() - 1)
      return std::nullopt;

    ConstantSwitch plan{cases.begin()->first ^ bias, {}, *fallback};
    plan.values.reserve(cases.size());
    for (const auto &[key, value] : cases)
      plan.values.push_back(value);
    return plan;
  }

  void emit_constant_switch(llvm::Function *fn, const ConstantSwitch &plan) {
    auto *argument = fn->getArg(0);
    auto *key = llvm::cast<llvm::IntegerType>(argument->getType());
    auto *result = llvm::cast<llvm::IntegerType>(fn->getReturnType());
    std::vector<llvm::Constant *> rows;
    rows.reserve(plan.values.size());
    for (uint64_t bits : plan.values)
      rows.push_back(llvm::ConstantInt::get(result, bits));
    auto *layout = llvm::ArrayType::get(result, rows.size());
    auto *table = new llvm::GlobalVariable(
        module, layout, true, llvm::GlobalValue::PrivateLinkage,
        llvm::ConstantArray::get(layout, rows), "lang.constant.switch");
    table->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);

    builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", fn));
    gc_poll();
    // Modular subtraction works for negative and unsigned high keys alike.
    // Extend the index, not the operand, so a full i8 domain has length 256.
    auto *index = builder.CreateZExtOrTrunc(
        builder.CreateSub(argument, llvm::ConstantInt::get(key, plan.first)),
        builder.getInt64Ty());
    auto *defined = llvm::BasicBlock::Create(context, "switch.lookup", fn);
    auto *fallback = llvm::BasicBlock::Create(context, "switch.default", fn);
    builder.CreateCondBr(builder.CreateICmpULT(index, builder.getInt64(rows.size())),
                         defined, fallback);
    builder.SetInsertPoint(defined);
    auto *address = builder.CreateInBoundsGEP(layout, table, {builder.getInt64(0), index});
    builder.CreateRet(builder.CreateLoad(result, address));
    builder.SetInsertPoint(fallback);
    builder.CreateRet(llvm::ConstantInt::get(result, plan.otherwise));
  }

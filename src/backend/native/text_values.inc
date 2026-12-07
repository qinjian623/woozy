  // One reserved Vec slot append shared by the public vec_push operation and
  // by the replaced transferred-push call path. Returns false, leaving the
  // builder untouched, when the slot shape or the ownership proof is not
  // matched; the caller then keeps the runtime ABI call.
  //
  // lang_vec_push_v1 rejects an active iteration pin before its overflow
  // check, then either grows storage or copies one element slot and publishes
  // max(initialized,new_length) before the new length. With room already
  // reserved that becomes one typed store: allocation size equal to the
  // published stride, no zero-sized slot, and ABI alignment within the
  // 16-byte Vec payload guarantee. Growth keeps the runtime's own pin,
  // overflow and alias handling, so a full slot (including length == max(u64))
  // still panics where the runtime does.
  //
  // A non-owning slot publishes no ownership edge. An owning slot takes the
  // same arm only in a closed standalone single-thread executable whose element
  // has a complete built-in drop and no reachable ownership graph edge. Such a
  // Vec is never registered with the collector, so the element bits are the
  // whole transfer and the runtime's critical region has no traced publication
  // to protect; the value word was already retained by the caller or is the
  // moved original owner. Graph-carrying, foreign, threaded, unknown,
  // open-world and unmatched-layout cases keep the runtime call.
  bool reserved_vec_push(llvm::Value *vec, llvm::Value *value, TypeId element,
                         SourceSpan span) {
    auto *layout = lower_type(element);
    const auto &data_layout = module.getDataLayout();
    const uint64_t bytes = data_layout.getTypeAllocSize(layout).getFixedValue();
    if (bytes == 0 || bytes != stride(element) ||
        data_layout.getABITypeAlign(layout).value() > 16)
      return false;
    if (owning(element) &&
        !(closed_gc_world && single_thread_vec_refs &&
          gc_builtin_drop_without_graph(element)))
      return false;
    auto *function = builder.GetInsertBlock()->getParent();
    auto block = [&](const char *name) {
      return llvm::BasicBlock::Create(context, name, function);
    };
    auto *fast = block("vec.push.reserved");
    auto *grow = block("vec.push.grow_storage");
    auto *done = block("vec.push.done");
    auto *length = vec_field(vec, 1, builder.getInt64Ty());
    auto *capacity = vec_field(vec, 8, builder.getInt64Ty());
    auto *room = builder.CreateICmpULT(length, capacity);
    if (owning(element)) {
      // The graph-free proof describes the canonical descriptor only. Match
      // the runtime set helper's stride and payload callback and take the
      // runtime entry whenever an observer, an unmarked runtime, or a
      // non-canonical descriptor could require the original critical region.
      auto *matching_drop = builder.CreateICmpEQ(
          vec_field(vec, 7, builder.getPtrTy()), value_op(element, false));
      auto *matching_stride = builder.CreateICmpEQ(
          vec_field(vec, 3, builder.getInt64Ty()),
          builder.getInt64(stride(element)));
      auto *eligible = builder.CreateAnd(
          builder.CreateNot(vec_rc_requires_runtime()),
          builder.CreateAnd(matching_drop, matching_stride));
      room = builder.CreateAnd(room, eligible);
    }
    builder.CreateCondBr(room, fast, grow);

    builder.SetInsertPoint(grow);
    runtime("lang_vec_push_v1", builder.getVoidTy(),
            {vec, element_storage(element, value)});
    builder.CreateBr(done);

    builder.SetInsertPoint(fast);
    // Same acquire pin check as the runtime; it runs before any element or
    // header byte changes. length < capacity means length + 1 cannot wrap.
    auto *iterations = builder.CreateLoad(
        builder.getInt64Ty(), builder.CreateStructGEP(vec_type, vec, 4));
    iterations->setAtomic(llvm::AtomicOrdering::Acquire);
    iterations->setAlignment(llvm::Align(8));
    vec_memory(iterations, true);
    guard(builder.CreateICmpNE(iterations, builder.getInt64(0)), 8, span);
    auto *data = vec_field(vec, 5, builder.getPtrTy());
    auto *address = builder.CreateGEP(layout, data, length);
    vec_memory(builder.CreateStore(value, address), false);
    // Publish the appended element before extending the initialized prefix and
    // then the length, exactly as append_value does.
    auto *next = builder.CreateAdd(length, builder.getInt64(1));
    auto *initialized = vec_field(vec, 2, builder.getInt64Ty());
    auto *kept = builder.CreateSelect(
        builder.CreateICmpULT(initialized, next), next, initialized);
    vec_memory(builder.CreateStore(
                   kept, builder.CreateStructGEP(vec_type, vec, 2)),
               true);
    vec_memory(builder.CreateStore(
                   next, builder.CreateStructGEP(vec_type, vec, 1)),
               true);
    builder.CreateBr(done);
    builder.SetInsertPoint(done);
    return true;
  }
  void call_vec_pin_runtime(llvm::Value *vec, bool begin) {
    if (begin) runtime("lang_vec_begin_v1", builder.getInt64Ty(), {vec});
    else runtime("lang_vec_end_v1", builder.getVoidTy(), {vec});
  }

  llvm::Function *vec_pin_begin_fast = nullptr, *vec_pin_end_fast = nullptr;

  llvm::Function *vec_pin_counter(bool begin) {
    auto *&cached = begin ? vec_pin_begin_fast : vec_pin_end_fast;
    if (cached) return cached;
    auto *function = llvm::Function::Create(
        llvm::FunctionType::get(builder.getVoidTy(), {builder.getPtrTy()}, false),
        llvm::GlobalValue::InternalLinkage,
        begin ? "lang.vec.pin.begin" : "lang.vec.pin.end", module);
    cached = function;
    function->addFnAttr(llvm::Attribute::NoInline);
    llvm::IRBuilderBase::InsertPointGuard saved(builder);
    builder.SetCurrentDebugLocation({});
    builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", function));
    auto *vec = function->getArg(0);
    auto *check = llvm::BasicBlock::Create(context, "vec.pin.check", function);
    auto *update = llvm::BasicBlock::Create(context, "vec.pin.update", function);
    auto *fallback = llvm::BasicBlock::Create(context, "vec.pin.runtime", function);
    auto *done = llvm::BasicBlock::Create(context, "vec.pin.done", function);
    // The layout marker and lack of an observer are required for the same
    // ordinary counter update used by retain and release.
    builder.CreateCondBr(vec_rc_requires_runtime(), fallback, check);
    builder.SetInsertPoint(check);
    auto *iterations = builder.CreateStructGEP(vec_type, vec, 4);
    auto *count = builder.CreateLoad(builder.getInt64Ty(), iterations);
    count->setAlignment(llvm::Align(8));
    vec_memory(count, true);
    // Keep the original Panic and event path for invalid counts.
    auto *limit = builder.getInt64(begin ? ~uint64_t{0} : 0);
    builder.CreateCondBr(builder.CreateICmpEQ(count, limit), fallback, update);
    builder.SetInsertPoint(update);
    auto *next = begin ? builder.CreateAdd(count, builder.getInt64(1))
                       : builder.CreateSub(count, builder.getInt64(1));
    auto *store = builder.CreateStore(next, iterations);
    store->setAlignment(llvm::Align(8));
    vec_memory(store, true);
    builder.CreateBr(done);
    builder.SetInsertPoint(fallback);
    call_vec_pin_runtime(vec, begin);
    builder.CreateBr(done);
    builder.SetInsertPoint(done);
    builder.CreateRetVoid();
    return function;
  }

  void update_vec_pin(llvm::Value *vec, bool begin) {
    if (single_thread_vec_refs) {
      builder.CreateCall(vec_pin_counter(begin), {vec});
    } else {
      call_vec_pin_runtime(vec, begin);
    }
  }

  llvm::Value *value_address(TypeId id, llvm::Value *value) {
    auto *address = storage(lower_type(id));
    builder.CreateStore(value, address);
    return address;
  }
  llvm::Value *text_span_equal(llvm::Value *left, llvm::Value *right,
                               llvm::Value *bytes, llvm::Value *valid) {
    // Immutable views with the same start and byte length are equal.
    auto *known_equal = builder.CreateOr(builder.CreateICmpEQ(left, right),
                                        builder.CreateICmpEQ(bytes, builder.getInt64(0)));
    auto *needs_compare = builder.CreateAnd(valid, builder.CreateNot(known_equal));
    auto *entry = builder.GetInsertBlock();
    auto *function = entry->getParent();
    auto *compare = llvm::BasicBlock::Create(context, "text.equal.compare", function);
    auto *done = llvm::BasicBlock::Create(context, "text.equal.done", function);
    builder.CreateCondBr(needs_compare, compare, done);
    builder.SetInsertPoint(compare);
    auto *equal = runtime("lang_text_bytes_equal_v1", builder.getInt1Ty(),
                          {left, right, bytes});
    builder.CreateBr(done);
    builder.SetInsertPoint(done);
    auto *result = builder.CreatePHI(builder.getInt1Ty(), 2);
    result->addIncoming(valid, entry);
    result->addIncoming(equal, compare);
    return result;
  }
  llvm::Value *text_equal(llvm::Value *a, llvm::Value *b) {
    auto *left = builder.CreateExtractValue(a, {0});
    auto *right = builder.CreateExtractValue(b, {0});
    auto *bytes = builder.CreateExtractValue(a, {1});
    auto *same_length = builder.CreateICmpEQ(bytes, builder.CreateExtractValue(b, {1}));
    return text_span_equal(left, right, bytes, same_length);
  }
  llvm::Value *text_binary(const ir::Instruction &i, llvm::Value *a,
                            llvm::Value *b) {
    using B = hir::BinaryOp;
    if (i.binary == B::equal || i.binary == B::not_equal) {
      auto *equal = text_equal(a, b);
      return i.binary == B::equal ? equal : builder.CreateNot(equal);
    }
    const auto input_type = value_types.at(i.inputs[0]);
    auto *left = value_address(input_type, a), *right = value_address(input_type, b);
    if (i.binary == B::add) {
      auto *out = storage(lower_type(i.type));
      start_lifetime(out);
      runtime("lang_text_concat_v1", builder.getVoidTy(), {out, left, right});
      auto *loaded = builder.CreateLoad(lower_type(i.type), out);
      end_lifetime(out);
      return loaded;
    }
    auto *order = runtime("lang_text_compare_v1", builder.getInt32Ty(), {left, right});
    auto *zero = builder.getInt32(0);
    switch (i.binary) {
    case B::less: return builder.CreateICmpSLT(order, zero);
    case B::less_equal: return builder.CreateICmpSLE(order, zero);
    case B::greater: return builder.CreateICmpSGT(order, zero);
    case B::greater_equal: return builder.CreateICmpSGE(order, zero);
    default: fail("invalid verified text operator");
    }
    return nullptr;
  }
  // Shared packed cursor read used by both the text system call and String
  // iteration_read. The address callback is evaluated only on the slow path,
  // so the fast path does not materialise a temporary text descriptor.
  llvm::Value *text_cursor_read(
      llvm::Value *text, llvm::Value *cursor,
      const std::function<llvm::Value *()> &address) {
      // A bounded lead byte whose continuation bytes and scalar value are the
      // ones the runtime decoder accepts produces the runtime's packed result
      // inline. Bounds, overlong, surrogate and range checks repeat that
      // decoder exactly; every other case, including a truncated tail at the
      // end of the text, keeps the runtime call and its panic behavior.
      auto *bytes = builder.CreateExtractValue(text, {1});
      if (cursor->getType() != builder.getInt64Ty())
        cursor = builder.CreateIntCast(cursor, builder.getInt64Ty(), false);
      auto *function = builder.GetInsertBlock()->getParent();
      auto create = [&](const char *name) {
        return llvm::BasicBlock::Create(context, name, function);
      };
      auto *inspect = create("text.read.inspect");
      auto *second_lead = create("text.read.second");
      auto *third_lead = create("text.read.third");
      auto *fourth_lead = create("text.read.fourth");
      auto *two = create("text.read.two");
      auto *three = create("text.read.three");
      auto *four = create("text.read.four");
      auto *slow = create("text.read.runtime");
      auto *done = create("text.read.done");
      builder.CreateCondBr(
          builder.CreateICmpULT(cursor, bytes), inspect, slow);
      builder.SetInsertPoint(inspect);
      auto *data = builder.CreateExtractValue(text, {0});
      auto *byte = builder.CreateLoad(
          builder.getInt8Ty(),
          builder.CreateGEP(builder.getInt8Ty(), data, cursor));
      auto *packed = builder.CreateOr(
          builder.CreateShl(
              builder.CreateZExt(byte, builder.getInt64Ty()),
              builder.getInt64(32)),
          builder.getInt64(1));
      builder.CreateCondBr(
          builder.CreateICmpULT(byte, builder.getInt8(0x80)), done, second_lead);
      builder.SetInsertPoint(second_lead);
      // The four-byte lead range ends the chain because 0xf5..0xff are not
      // scalar prefixes; anything left over belongs to the runtime.
      auto *remaining = builder.CreateSub(bytes, cursor);
      auto *code = builder.CreateZExt(byte, builder.getInt32Ty());
      auto classify = [&](llvm::BasicBlock *from, llvm::BasicBlock *target,
                          uint32_t low, uint32_t high, uint64_t need,
                          llvm::BasicBlock *otherwise) {
        builder.SetInsertPoint(from);
        auto *ready = builder.CreateAnd(
            builder.CreateAnd(
                builder.CreateICmpUGE(code, builder.getInt32(low)),
                builder.CreateICmpULE(code, builder.getInt32(high))),
            builder.CreateICmpUGE(remaining, builder.getInt64(need)));
        builder.CreateCondBr(ready, target, otherwise);
      };
      classify(second_lead, two, 0xc2, 0xdf, 2, third_lead);
      classify(third_lead, three, 0xe0, 0xef, 3, fourth_lead);
      classify(fourth_lead, four, 0xf0, 0xf4, 4, slow);
      auto decode = [&](llvm::BasicBlock *target, uint32_t width) {
        builder.SetInsertPoint(target);
        auto *rune = builder.CreateAnd(
            code, builder.getInt32((1u << (7 - width)) - 1));
        // A continuation byte has tag 0b10, so (byte ^ 0x80) has both top
        // bits clear. OR the XOR results: the tag pair stays clear only when
        // every byte is a continuation. ANDing the raw bytes would instead
        // accept 0b11 next to 0b10.
        llvm::Value *marks = nullptr;
        for (uint32_t index = 1; index < width; ++index) {
          auto *address = builder.CreateGEP(
              builder.getInt8Ty(), data,
              builder.CreateAdd(cursor, builder.getInt64(index)));
          auto *value = builder.CreateZExt(
              builder.CreateLoad(builder.getInt8Ty(), address),
              builder.getInt32Ty());
          rune = builder.CreateOr(
              builder.CreateShl(rune, builder.getInt32(6)),
              builder.CreateAnd(value, builder.getInt32(0x3f)));
          auto *mark = builder.CreateXor(value, builder.getInt32(0x80));
          marks = marks ? builder.CreateOr(marks, mark) : mark;
        }
        auto *minimum = builder.getInt32(
            width == 2 ? 0x80 : width == 3 ? 0x800 : 0x10000);
        auto *valid = builder.CreateAnd(
            builder.CreateICmpEQ(
                builder.CreateAnd(marks, builder.getInt32(0xc0)),
                builder.getInt32(0)),
            builder.CreateAnd(
                builder.CreateICmpUGE(rune, minimum),
                builder.CreateAnd(
                    builder.CreateICmpULE(rune, builder.getInt32(0x10ffff)),
                    builder.CreateICmpUGE(
                        builder.CreateSub(rune, builder.getInt32(0xd800)),
                        builder.getInt32(0x800)))));
        auto *decoded = builder.CreateOr(
            builder.CreateShl(builder.CreateZExt(rune, builder.getInt64Ty()),
                              builder.getInt64(32)),
            builder.getInt64(width));
        builder.CreateCondBr(valid, done, slow);
        return decoded;
      };
      auto *two_packed = decode(two, 2);
      auto *three_packed = decode(three, 3);
      auto *four_packed = decode(four, 4);
      builder.SetInsertPoint(slow);
      auto *decoded = runtime("lang_text_cursor_read_v1",
                              builder.getInt64Ty(), {address(), cursor});
      auto *slow_end = builder.GetInsertBlock();
      builder.CreateBr(done);
      builder.SetInsertPoint(done);
      auto *result = builder.CreatePHI(builder.getInt64Ty(), 5);
      result->addIncoming(packed, inspect);
      result->addIncoming(two_packed, two);
      result->addIncoming(three_packed, three);
      result->addIncoming(four_packed, four);
      result->addIncoming(decoded, slow_end);
      return result;
  }
  // Positive domain proof for the specialized Vec.make fill below. Every
  // reachable member of the owning enum must be a value kind whose copy and
  // drop are generated by this backend from the built-in scalar, String and
  // handle operations. Foreign C resources, async Task handles, function
  // environments, Weak controls, dyn trait boxes and unknown types stay on the
  // ordinary constructor path; recursive value graphs are handled because the
  // existing generated copy/drop/GC switch is already complete for them.
  bool payload_free_fill_member(TypeId id, std::set<uint64_t> &visited,
                                unsigned depth) {
    if (depth > 64) return false;
    const auto &t = type(id);
    switch (t.kind) {
    case hir::TypeKind::Unit:
    case hir::TypeKind::Bool:
    case hir::TypeKind::SignedInt:
    case hir::TypeKind::UnsignedInt:
    case hir::TypeKind::Float:
    case hir::TypeKind::String:
    case hir::TypeKind::Isize:
    case hir::TypeKind::Usize:
    case hir::TypeKind::ThreadHandle:
    case hir::TypeKind::MutexHandle:
    case hir::TypeKind::CondvarHandle:
    case hir::TypeKind::AtomicI64Handle:
    case hir::TypeKind::IpcHandle:
      return true;
    case hir::TypeKind::Vec:
    case hir::TypeKind::Slice:
    case hir::TypeKind::BoxCell:
      return t.type_args.size() == 1 &&
             payload_free_fill_member(t.type_args[0], visited, depth + 1);
    case hir::TypeKind::NominalStruct:
    case hir::TypeKind::NominalEnum: {
      // Recursive value graphs are supported by the existing generated
      // copy/drop/GC switch. Visit each aggregate once; an edge back to an
      // already proven aggregate contributes nothing new.
      if (!visited.insert(id.value).second) return true;
      if (t.kind == hir::TypeKind::NominalStruct) {
        for (auto field : aggregates.fields(id))
          if (!payload_free_fill_member(field.type, visited, depth + 1))
            return false;
      } else {
        for (const auto &variant : aggregates.declaration(id).variants)
          for (auto field : aggregates.fields(id, variant.symbol))
            if (!payload_free_fill_member(field.type, visited, depth + 1))
              return false;
      }
      return true;
    }
    default:
      return false;
    }
  }
  // Every payload-free variant discriminator of an otherwise owning concrete
  // nominal enum whose emitted layout puts the i32 tag first and keeps the
  // selected payload slot empty. An empty result means the ordinary
  // empty-constructor plus resize path must be kept.
  std::vector<unsigned> payload_free_enum_variants(TypeId id) {
    std::vector<unsigned> result;
    if (type(id).kind != hir::TypeKind::NominalEnum || !owning(id))
      return result;
    auto *layout = llvm::dyn_cast<llvm::StructType>(lower_type(id));
    if (!layout || layout->getNumElements() < 1 ||
        layout->getElementType(0) != builder.getInt32Ty())
      return result;
    const auto &variants = aggregates.declaration(id).variants;
    if (variants.empty()) return result;
    for (size_t index = 0; index < variants.size(); ++index)
      if (aggregates.fields(id, variants[index].symbol).empty())
        result.push_back(static_cast<unsigned>(index));
    if (result.empty()) return result;
    for (auto index : result) {
      const auto slot = enum_payload_slot(id, index);
      if (slot >= layout->getNumElements()) return {};
      auto *payload = llvm::dyn_cast<llvm::StructType>(layout->getElementType(slot));
      if (!payload || payload->getNumElements() != 0) return {};
    }
    std::set<uint64_t> visited;
    visited.insert(id.value);
    for (const auto &variant : variants)
      for (auto field : aggregates.fields(id, variant.symbol))
        if (!payload_free_fill_member(field.type, visited, 1))
          return {};
    return result;
  }
  void publish_vec_swap_take(llvm::Value *vec, llvm::Value *last) {
    vec_memory(builder.CreateStore(last, builder.CreateStructGEP(vec_type, vec, 2)), true);
    vec_memory(builder.CreateStore(last, builder.CreateStructGEP(vec_type, vec, 1)), true);
  }

  llvm::Value *runtime_vec_swap_take(llvm::Value *vec, llvm::Value *index,
                                    llvm::Type *layout, SourceSpan span) {
    const auto bytes = module.getDataLayout().getTypeAllocSize(layout).getFixedValue();
    auto *out = storage(bytes == 0 ? builder.getInt8Ty() : layout);
    start_lifetime(out);
    runtime("lang_vec_swap_take_v1", builder.getVoidTy(),
            {vec, index, out, builder.getInt64(span.snapshot.value),
             builder.getInt64(span.begin_byte), builder.getInt64(span.end_byte)});
    auto *moved = builder.CreateLoad(layout, out);
    end_lifetime(out);
    return moved;
  }

  // The result identifies the prefix of the one strong owner in the slot.
  // Accept a bare Vec or BoxCell, and the same pointer in one nominal field.
  // In particular, do not inspect arbitrary aggregate ARC callback layouts.
  std::optional<bool> vec_swap_take_compact_owner(TypeId element) {
    auto value = type(element);
    if (value.kind == hir::TypeKind::NominalStruct) {
      const auto fields = aggregates.fields(element);
      if (fields.size() != 1) return {};
      value = type(fields.front().type);
    }
    if (value.kind == hir::TypeKind::Vec) return false;
    if (value.kind == hir::TypeKind::BoxCell && value.type_args.size() == 1)
      return compact_box_element(value.type_args.front());
    return {};
  }

  llvm::Value *try_vec_swap_take(llvm::Value *vec, llvm::Value *index,
                                TypeId element, TypeId result_type, SourceSpan span,
                                bool ordered = false) {
    if (!single_thread_vec_refs || type_owns_c_resource(element, true))
      return stdlib_variant(result_type, 0, nullptr);
    const auto compact = vec_swap_take_compact_owner(element);
    if (!compact) return stdlib_variant(result_type, 0, nullptr);
    auto *layout = lower_type(element);
    auto *structure = llvm::dyn_cast<llvm::StructType>(layout);
    if (!layout->isPointerTy() &&
        (!structure || structure->getNumElements() != 1 ||
         !structure->getElementType(0)->isPointerTy()))
      return stdlib_variant(result_type, 0, nullptr);
    const auto &data_layout = module.getDataLayout();
    const auto bytes = data_layout.getTypeAllocSize(layout).getFixedValue();
    if (bytes != data_layout.getPointerSize() || bytes != stride(element) ||
        data_layout.getABITypeAlign(layout).value() > 16)
      return stdlib_variant(result_type, 0, nullptr);

    auto *function = builder.GetInsertBlock()->getParent();
    auto *inspect = llvm::BasicBlock::Create(context, "vec.try_swap.descriptor", function);
    auto *owners = llvm::BasicBlock::Create(context, "vec.try_swap.owners", function);
    auto *counts = llvm::BasicBlock::Create(context, "vec.try_swap.counts", function);
    auto *swap = llvm::BasicBlock::Create(context, "vec.try_swap.move", function);
    auto *decline = llvm::BasicBlock::Create(context, "vec.try_swap.decline", function);
    auto *done = llvm::BasicBlock::Create(context, "vec.try_swap.done", function);
    auto *allowed = builder.CreateAnd(builder.CreateIsNotNull(vec),
                                      builder.CreateNot(vec_rc_requires_runtime()));
    // An ordered shift keeps no intermediate graph at a safepoint.
    // Only the finalized whole-program proof permits this implementation.
    if (ordered) allowed = builder.CreateAnd(allowed, gc_free_vec_allowed());
    if (*compact)
      allowed = builder.CreateAnd(allowed,
          builder.CreateIsNotNull(single_thread_owner_marker(true)));
    builder.CreateCondBr(allowed, inspect, decline);

    builder.SetInsertPoint(inspect);
    auto *length = vec_field(vec, 1, builder.getInt64Ty());
    auto *initialized = vec_field(vec, 2, builder.getInt64Ty());
    auto *iterations = builder.CreateLoad(builder.getInt64Ty(),
        builder.CreateStructGEP(vec_type, vec, 4));
    iterations->setAtomic(llvm::AtomicOrdering::Acquire);
    iterations->setAlignment(llvm::Align(8));
    vec_memory(iterations, true);
    auto *last = builder.CreateSub(length, builder.getInt64(1));
    llvm::Value *valid = builder.CreateICmpULT(index, length);
    if (!ordered)
      valid = builder.CreateAnd(valid, builder.CreateICmpNE(index, last));
    valid = builder.CreateAnd(valid, builder.CreateICmpEQ(initialized, length));
    valid = builder.CreateAnd(valid, builder.CreateICmpEQ(iterations, builder.getInt64(0)));
    auto *slot_size = vec_field(vec, 3, builder.getInt64Ty());
    auto *data = vec_field(vec, 5, builder.getPtrTy());
    auto *copy = vec_field(vec, 6, builder.getPtrTy());
    auto *drop = vec_field(vec, 7, builder.getPtrTy());
    valid = builder.CreateAnd(valid, builder.CreateICmpEQ(slot_size, builder.getInt64(bytes)));
    valid = builder.CreateAnd(valid, builder.CreateIsNotNull(data));
    valid = builder.CreateAnd(valid, builder.CreateICmpEQ(copy, value_op(element, true)));
    valid = builder.CreateAnd(valid, builder.CreateICmpEQ(drop, value_op(element, false)));
    builder.CreateCondBr(valid, owners, decline);

    builder.SetInsertPoint(owners);
    auto *selected = builder.CreateGEP(layout, data, index);
    auto *moved = builder.CreateLoad(layout, selected);
    vec_memory(moved, false);
    auto *moved_owner = structure ? builder.CreateExtractValue(moved, {0}) : moved;
    llvm::LoadInst *replacement = nullptr;
    llvm::Value *replacement_owner = nullptr;
    auto *nonnull = builder.CreateIsNotNull(moved_owner);
    if (!ordered) {
      replacement = builder.CreateLoad(layout, builder.CreateGEP(layout, data, last));
      vec_memory(replacement, false);
      replacement_owner = structure ? builder.CreateExtractValue(replacement, {0}) : replacement;
      nonnull = builder.CreateAnd(nonnull, builder.CreateIsNotNull(replacement_owner));
    }
    builder.CreateCondBr(nonnull, counts, decline);

    builder.SetInsertPoint(counts);
    // Preserve the original fallback's saturation behavior, including when
    // the two slots share an owner. For ordered erase only the removed owner
    // gains transient references in rotate/pop_last.
    constexpr uint64_t transient_owners = 16;
    auto room = [&](llvm::Value *owner) {
      auto *address = builder.CreateStructGEP(*compact ? handle_type : vec_type, owner, 0);
      auto *refs = builder.CreateLoad(builder.getInt64Ty(), address);
      refs->setAlignment(llvm::Align(8));
      if (!*compact) vec_memory(refs, true);
      return builder.CreateICmpULT(builder.CreateSub(refs, builder.getInt64(1)),
                                    builder.getInt64(UINT64_MAX - transient_owners));
    };
    auto *owner_ok = room(moved_owner);
    if (replacement_owner)
      owner_ok = builder.CreateAnd(owner_ok, room(replacement_owner));
    builder.CreateCondBr(owner_ok, swap, decline);

    builder.SetInsertPoint(swap);
    llvm::Value *taken = moved;
    if (ordered) {
      auto *shift = llvm::BasicBlock::Create(context, "vec.erase.move", function);
      auto *publish = llvm::BasicBlock::Create(context, "vec.erase.publish", function);
      builder.CreateCondBr(builder.CreateICmpULT(index, last), shift, publish);
      builder.SetInsertPoint(shift);
      auto *after = builder.CreateGEP(layout, selected, builder.getInt64(1));
      auto *count = builder.CreateSub(last, index);
      auto *length = builder.CreateMul(count, builder.getInt64(bytes));
      builder.CreateMemMove(selected, llvm::MaybeAlign(bytes), after,
                            llvm::MaybeAlign(bytes), length);
      builder.CreateBr(publish);
      builder.SetInsertPoint(publish);
      publish_vec_swap_take(vec, last);
    } else {
      taken = emit_gc_free_vec_move([&]() -> llvm::Value * {
        vec_memory(builder.CreateStore(replacement, selected), false);
        publish_vec_swap_take(vec, last);
        return moved;
      }, [&] { return runtime_vec_swap_take(vec, index, layout, span); });
    }
    auto *some = stdlib_variant(result_type, 1, taken);
    auto *success = builder.GetInsertBlock();
    builder.CreateBr(done);

    builder.SetInsertPoint(decline);
    auto *none = stdlib_variant(result_type, 0, nullptr);
    builder.CreateBr(done);
    builder.SetInsertPoint(done);
    auto *result = builder.CreatePHI(some->getType(), 2);
    result->addIncoming(some, success);
    result->addIncoming(none, decline);
    return result;
  }

  llvm::Value *try_vec_take_option_with_state(const ir::Instruction &i,
                                             llvm::ArrayRef<llvm::Value *> args) {
    auto *layout = lower_type(i.type);
    auto *none = llvm::Constant::getNullValue(layout);
    if (!single_thread_vec_refs ||
        !gc_type_graph_acyclic(i.type) || type_owns_c_resource(i.type, true))
      return none;

    const auto &signature = type(i.signature);
    const auto cursor_type = signature.parameters[2].type;
    const auto state_type = signature.parameters[3].type;
    if (!compact_box_element(state_type))
      return none;
    const auto fields = aggregates.fields(cursor_type);
    if (fields.size() != 1)
      return none;
    const auto &cell_type = type(fields.front().type);
    if (cell_type.kind != hir::TypeKind::BoxCell ||
        cell_type.type_args.size() != 1 || cell_type.type_args[0] != state_type)
      return none;

    const auto element = type(i.type).type_args.at(0);
    const auto compact_owner = vec_swap_take_compact_owner(element);
    if (!compact_owner)
      return none;
    const auto &data_layout = module.getDataLayout();
    const auto bytes = data_layout.getTypeAllocSize(layout).getFixedValue();
    if (bytes != stride(i.type) || data_layout.getABITypeAlign(layout).value() > 16)
      return none;

    auto *vec = args[0];
    auto *index = args[1];
    auto *cell = builder.CreateExtractValue(args[2], {0});
    auto *i64 = builder.getInt64Ty();
    auto *function = builder.GetInsertBlock()->getParent();
    auto block = [&](const char *name) {
      return llvm::BasicBlock::Create(context, name, function);
    };
    auto *inspect = block("vec.take_option.inspect");
    auto *read = block("vec.take_option.read");
    auto *count = block("vec.take_option.count");
    auto *publish = block("vec.take_option.publish");
    auto *decline = block("vec.take_option.decline");
    auto *done = block("vec.take_option.done");

    auto *allowed = builder.CreateAnd(gc_free_vec_local_allowed(),
        builder.CreateIsNotNull(single_thread_owner_marker(true)));
    allowed = builder.CreateAnd(allowed, builder.CreateIsNotNull(vec));
    allowed = builder.CreateAnd(allowed, builder.CreateIsNotNull(cell));
    builder.CreateCondBr(allowed, inspect, decline);

    builder.SetInsertPoint(inspect);
    auto *length = vec_field(vec, 1, i64);
    auto *initialized = vec_field(vec, 2, i64);
    auto *iterations = builder.CreateLoad(i64, builder.CreateStructGEP(vec_type, vec, 4));
    iterations->setAtomic(llvm::AtomicOrdering::Acquire);
    iterations->setAlignment(llvm::Align(8));
    vec_memory(iterations, true);
    auto *data = vec_field(vec, 5, builder.getPtrTy());
    llvm::Value *valid = builder.CreateICmpULT(index, length);
    valid = builder.CreateAnd(valid, builder.CreateICmpEQ(initialized, length));
    valid = builder.CreateAnd(valid, builder.CreateICmpEQ(iterations, builder.getInt64(0)));
    valid = builder.CreateAnd(valid, builder.CreateIsNotNull(data));
    valid = builder.CreateAnd(valid,
        builder.CreateICmpEQ(vec_field(vec, 3, i64), builder.getInt64(bytes)));
    valid = builder.CreateAnd(valid,
        builder.CreateICmpEQ(vec_field(vec, 6, builder.getPtrTy()), value_op(i.type, true)));
    valid = builder.CreateAnd(valid,
        builder.CreateICmpEQ(vec_field(vec, 7, builder.getPtrTy()), value_op(i.type, false)));
    builder.CreateCondBr(valid, read, decline);

    builder.SetInsertPoint(read);
    auto *slot = builder.CreateGEP(layout, data, index);
    auto *value = builder.CreateLoad(layout, slot);
    vec_memory(value, false);
    auto *payload = builder.CreateExtractValue(value, {enum_payload_slot(i.type, 1), 0});
    auto *owner = type(element).kind == hir::TypeKind::NominalStruct
        ? builder.CreateExtractValue(payload, {0}) : payload;
    auto *some = builder.CreateICmpEQ(builder.CreateExtractValue(value, {0}),
                                     builder.getInt32(1));
    // An inactive enum payload may contain undefined bytes.
    auto *present = builder.CreateSelect(some, builder.CreateIsNotNull(owner),
                                         builder.getFalse());
    builder.CreateCondBr(present, count, decline);

    builder.SetInsertPoint(count);
    auto *refs = builder.CreateLoad(i64, owner);
    refs->setAlignment(llvm::Align(8));
    if (!*compact_owner) vec_memory(refs, true);
    auto *room = builder.CreateICmpULT(builder.CreateSub(refs, builder.getInt64(1)),
                                      builder.getInt64(UINT64_MAX - 1));
    builder.CreateCondBr(room, publish, decline);

    builder.SetInsertPoint(publish);
    // The original retain had room and the new state has no ARC edges.
    // Publish the next cursor before clearing the slot. There is no call or
    // safepoint while moving the slot's one reference to the returned value.
    vec_memory(builder.CreateStore(args[3], compact_box_payload(cell)), false);
    vec_memory(builder.CreateStore(none, slot), false);
    builder.CreateBr(done);

    builder.SetInsertPoint(decline);
    builder.CreateBr(done);
    builder.SetInsertPoint(done);
    auto *result = builder.CreatePHI(layout, 2);
    result->addIncoming(value, publish);
    result->addIncoming(none, decline);
    return result;
  }

  llvm::Value *value_system_call(const ir::Instruction &i,
                                  llvm::ArrayRef<llvm::Value *> args) {
    using hir::SystemOperation;
    const auto sig = type(i.signature);
    auto pointer = [&](unsigned index) { return value_address(sig.parameters[index].type, args[index]); };
    switch (*i.system) {
    case SystemOperation::vec_keep_copy_effects: {
      if (!single_thread_vec_refs) return builder.getTrue();
      const auto element = call_origin(i.origin, i.source).type_args.at(0);
      if (!owning(element) || type_owns_c_resource(element, true))
        return builder.getTrue();
      return vec_rc_requires_runtime();
    }
    case SystemOperation::map_probe_requires_copy:
      return builder.getInt1(type_owns_c_resource(sig.parameters[0].type, true));
    case SystemOperation::unicode_normalize:
    case SystemOperation::unicode_casefold: {
      auto *out = storage(lower_type(i.type));
      start_lifetime(out);
      llvm::Value *status = nullptr;
      if (*i.system == SystemOperation::unicode_normalize)
        status = runtime("lang_unicode_normalize_v1", builder.getInt64Ty(),
                         {out, pointer(0), args[1]});
      else
        status = runtime("lang_unicode_casefold_v1", builder.getInt64Ty(),
                         {out, pointer(0)});
      guard(builder.CreateICmpSLT(status, builder.getInt64(0)), 10, i.source);
      auto *loaded = builder.CreateLoad(lower_type(i.type), out);
      end_lifetime(out);
      return loaded;
    }
    case SystemOperation::unicode_boundaries:
      return runtime("lang_unicode_grapheme_boundaries_v1", builder.getPtrTy(), {pointer(0)});
    case SystemOperation::text_len: return builder.CreateExtractValue(args[0], {2});
    case SystemOperation::text_byte_len: return builder.CreateExtractValue(args[0], {1});
    case SystemOperation::text_byte_at: {
      auto *bytes = builder.CreateExtractValue(args[0], {1});
      guard(builder.CreateICmpUGE(args[1], bytes), 4, i.source);
      auto *data = builder.CreateExtractValue(args[0], {0});
      auto *address = builder.CreateGEP(builder.getInt8Ty(), data, args[1]);
      return builder.CreateLoad(builder.getInt8Ty(), address);
    }
    case SystemOperation::text_find_byte_in_string: {
      auto *data = builder.CreateExtractValue(args[0], {0});
      auto *bytes = builder.CreateExtractValue(args[0], {1});
      return runtime("lang_text_find_byte_in_string_v1", builder.getInt64Ty(),
                     {data, bytes, args[1], args[2]});
    }
    case SystemOperation::text_find_byte_before: {
      auto *data = builder.CreateExtractValue(args[0], {0});
      auto *bytes = builder.CreateExtractValue(args[0], {1});
      return runtime("lang_text_find_byte_before_v1", builder.getInt64Ty(),
                     {data, bytes, args[1], args[2]});
    }
    case SystemOperation::text_find_ascii_markers: {
      auto *data = builder.CreateExtractValue(args[0], {0});
      auto *bytes = builder.CreateExtractValue(args[0], {1});
      return runtime("lang_text_find_ascii_markers_v1", builder.getInt64Ty(),
                     {data, bytes, args[1], args[2], args[3]});
    }
    case SystemOperation::text_match_at: {
      auto *bytes = builder.CreateExtractValue(args[0], {1});
      auto *start = args[1];
      auto *needle_bytes = builder.CreateExtractValue(args[2], {1});
      // Use a wrapping subtraction and a non-inbounds GEP. Only a range that
      // fits in the source may reach the byte comparison.
      auto *remaining = builder.CreateSub(bytes, start);
      auto *valid = builder.CreateAnd(builder.CreateICmpULE(start, bytes),
                                     builder.CreateICmpULE(needle_bytes, remaining));
      auto *value_data = builder.CreateExtractValue(args[0], {0});
      auto *needle_data = builder.CreateExtractValue(args[2], {0});
      auto *data = builder.CreateGEP(builder.getInt8Ty(), value_data, start);
      return text_span_equal(data, needle_data, needle_bytes, valid);
    }
    case SystemOperation::text_cursor_at: {
      // Valid UTF-8 has one byte per scalar exactly when it is ASCII.
      // Endpoints also need no decoding. Keep all other cases, including an
      // out-of-range index, on the checked runtime path.
      auto *bytes = builder.CreateExtractValue(args[0], {1});
      auto *length = builder.CreateExtractValue(args[0], {2});
      auto *index = args[1];
      auto *end = builder.CreateICmpEQ(index, length);
      auto *direct = builder.CreateOr(
          builder.CreateOr(builder.CreateICmpEQ(index, builder.getInt64(0)), end),
          builder.CreateAnd(builder.CreateICmpEQ(bytes, length),
                            builder.CreateICmpULT(index, length)));
      auto *offset = builder.CreateSelect(end, bytes, index);
      auto *entry = builder.GetInsertBlock();
      auto *slow = llvm::BasicBlock::Create(context, "text.offset.runtime", entry->getParent());
      auto *done = llvm::BasicBlock::Create(context, "text.offset.done", entry->getParent());
      builder.CreateCondBr(direct, done, slow);
      builder.SetInsertPoint(slow);
      auto *decoded = runtime("lang_text_cursor_at_v1", builder.getInt64Ty(),
                              {pointer(0), index});
      auto *slow_end = builder.GetInsertBlock();
      builder.CreateBr(done);
      builder.SetInsertPoint(done);
      auto *result = builder.CreatePHI(builder.getInt64Ty(), 2);
      result->addIncoming(offset, entry);
      result->addIncoming(decoded, slow_end);
      return result;
    }
    case SystemOperation::text_cursor_read_back:
      return runtime("lang_text_cursor_read_back_v1", builder.getInt64Ty(), {pointer(0), args[1]});
    case SystemOperation::text_cursor_read:
      return text_cursor_read(args[0], args[1],
                              [&] { return pointer(0); });
    case SystemOperation::text_count_rune:
      return runtime("lang_text_count_rune_v1", builder.getInt64Ty(), {pointer(0), args[1]});
    case SystemOperation::text_find_rune:
      return runtime("lang_text_find_rune_v1", builder.getInt64Ty(),
                     {pointer(0), args[1], args[2]});
    case SystemOperation::text_classify_ascii:
    case SystemOperation::text_append_unmarked_ascii: {
      auto *offset = storage(builder.getInt64Ty());
      start_lifetime(offset);
      auto *present = *i.system == SystemOperation::text_classify_ascii
          ? runtime("lang_text_classify_ascii_v1", builder.getInt1Ty(),
                    {pointer(0), args[1], offset})
          : runtime("lang_text_append_unmarked_ascii_v1", builder.getInt1Ty(),
                    {args[0], pointer(1), args[2], offset});
      auto *classification = stdlib_option(i.type, present, [&] {
        return builder.CreateLoad(builder.getInt64Ty(), offset);
      });
      end_lifetime(offset);
      return classification;
    }
    case SystemOperation::text_find_byte:
      return runtime("lang_text_find_byte_v1", builder.getInt64Ty(), {args[0], args[1], args[2]});
    case SystemOperation::text_bytes:
      return runtime("lang_text_bytes_v1", builder.getPtrTy(), {pointer(0)});
    case SystemOperation::text_append_doubled_ascii:
      runtime("lang_text_append_doubled_ascii_v1", builder.getVoidTy(),
              {args[0], pointer(1), args[2], builder.CreateZExt(args[3], builder.getInt32Ty())});
      return llvm::ConstantInt::get(builder.getInt8Ty(), 0);
    case SystemOperation::text_append_utf8_range:
      runtime("lang_text_append_utf8_range_v1", builder.getVoidTy(),
              {args[0], pointer(1), args[2], args[3]});
      return llvm::ConstantInt::get(builder.getInt8Ty(), 0);
    case SystemOperation::text_append_cursor_range:
      runtime("lang_text_append_cursor_range_v1", builder.getVoidTy(),
              {args[0], pointer(1), args[2], args[3]});
      return llvm::ConstantInt::get(builder.getInt8Ty(), 0);
    case SystemOperation::text_join_ranges: {
      auto *out = storage(lower_type(i.type));
      start_lifetime(out);
      runtime("lang_text_join_ranges_v1", builder.getVoidTy(),
              {out, pointer(0), args[1], pointer(2)});
      auto *loaded = builder.CreateLoad(lower_type(i.type), out);
      end_lifetime(out);
      return loaded;
    }
    case SystemOperation::text_compact: {
      auto *out = storage(lower_type(i.type));
      start_lifetime(out);
      runtime("lang_text_compact_v1", builder.getVoidTy(), {out, pointer(0)});
      auto *loaded = builder.CreateLoad(lower_type(i.type), out);
      end_lifetime(out);
      return loaded;
    }
    case SystemOperation::text_cursor_slice: {
      // A static ASCII view is already canonical: no owner, one byte per
      // scalar, and only single-byte offsets. Slicing it keeps the same
      // storage and scalar count, so compose the descriptor as typed SSA
      // without an output slot, allocation, or reference-count traffic.
      // Empty, owned, multibyte, and every invalid range keep the checked
      // runtime call, including its Panic and owner handling.
      auto *data = builder.CreateExtractValue(args[0], {0});
      auto *bytes = builder.CreateExtractValue(args[0], {1});
      auto *length = builder.CreateExtractValue(args[0], {2});
      auto *owner = builder.CreateExtractValue(args[0], {3});
      auto *start = args[1];
      auto *end = args[2];
      if (start->getType() != builder.getInt64Ty())
        start = builder.CreateIntCast(start, builder.getInt64Ty(), false);
      if (end->getType() != builder.getInt64Ty())
        end = builder.CreateIntCast(end, builder.getInt64Ty(), false);
      // The descriptor must be a readable static view; a nonempty span then
      // implies data is non-null. Anything else belongs to the runtime.
      auto *typed_ready = builder.CreateAnd(
          builder.CreateAnd(builder.CreateIsNull(owner),
                            builder.CreateIsNotNull(data)),
          builder.CreateAnd(
              builder.CreateICmpEQ(bytes, length),
              builder.CreateAnd(builder.CreateICmpULT(start, end),
                                builder.CreateICmpULE(end, bytes))));
      auto *function = builder.GetInsertBlock()->getParent();
      auto *typed = llvm::BasicBlock::Create(context, "text.slice.typed", function);
      auto *slow = llvm::BasicBlock::Create(context, "text.slice.runtime", function);
      auto *done = llvm::BasicBlock::Create(context, "text.slice.done", function);
      builder.CreateCondBr(typed_ready, typed, slow);
      builder.SetInsertPoint(typed);
      auto *span = builder.CreateSub(end, start);
      llvm::Value *result = llvm::UndefValue::get(lower_type(i.type));
      result = builder.CreateInsertValue(
          result, builder.CreateGEP(builder.getInt8Ty(), data, start), {0});
      result = builder.CreateInsertValue(result, span, {1});
      result = builder.CreateInsertValue(result, span, {2});
      result = builder.CreateInsertValue(
          result, llvm::ConstantPointerNull::get(builder.getPtrTy()), {3});
      auto *typed_end = builder.GetInsertBlock();
      builder.CreateBr(done);
      builder.SetInsertPoint(slow);
      auto *out = storage(lower_type(i.type));
      start_lifetime(out);
      runtime("lang_text_cursor_slice_v1", builder.getVoidTy(),
              {out, pointer(0), start, end});
      auto *loaded = builder.CreateLoad(lower_type(i.type), out);
      end_lifetime(out);
      auto *slow_end = builder.GetInsertBlock();
      builder.CreateBr(done);
      builder.SetInsertPoint(done);
      auto *value = builder.CreatePHI(lower_type(i.type), 2);
      value->addIncoming(result, typed_end);
      value->addIncoming(loaded, slow_end);
      return value;
    }
    case SystemOperation::text_from_packed_ascii: {
      auto *word_type = builder.getInt64Ty();
      auto *length = builder.CreateLShr(args[3], builder.getInt64(56));
      auto *bits = builder.CreateOr(builder.CreateOr(args[0], args[1]),
                                    builder.CreateOr(args[2], args[3]));
      auto *non_ascii = builder.CreateICmpNE(
          builder.CreateAnd(bits, builder.getInt64(0x8080808080808080ULL)),
          builder.getInt64(0));
      guard(builder.CreateOr(builder.CreateICmpUGT(length, builder.getInt64(31)),
                             non_ascii), 4, i.source);
      auto *words_type = llvm::ArrayType::get(word_type, 4);
      auto *words = storage(words_type);
      start_lifetime(words);
      for (unsigned index = 0; index != 4; ++index) {
        auto *word = args[index];
        if (!module.getDataLayout().isLittleEndian()) {
          auto *swap = llvm::Intrinsic::getOrInsertDeclaration(
              &module, llvm::Intrinsic::bswap, {word_type});
          word = builder.CreateCall(swap, {word});
        }
        auto *address = builder.CreateInBoundsGEP(
            words_type, words, {builder.getInt32(0), builder.getInt32(index)});
        builder.CreateStore(word, address);
      }
      // The ownerless descriptor is only an input to the copying operation.
      // The returned descriptor owns its separate compact allocation.
      auto *layout = lower_type(i.type);
      llvm::Value *source_value = llvm::Constant::getNullValue(layout);
      source_value = builder.CreateInsertValue(source_value, words, {0});
      source_value = builder.CreateInsertValue(source_value, length, {1});
      source_value = builder.CreateInsertValue(source_value, length, {2});
      auto *source = storage(layout);
      auto *out = storage(layout);
      start_lifetime(source);
      start_lifetime(out);
      builder.CreateStore(source_value, source);
      runtime("lang_text_compact_v1", builder.getVoidTy(), {out, source});
      auto *loaded = builder.CreateLoad(layout, out);
      end_lifetime(out);
      end_lifetime(source);
      end_lifetime(words);
      return loaded;
    }
    case SystemOperation::text_cursor_compact:
    case SystemOperation::unicode_text_take: {
      auto *out = storage(lower_type(i.type));
      start_lifetime(out);
      const char *name = *i.system == SystemOperation::text_cursor_compact
                             ? "lang_text_cursor_compact_v1"
                             : "lang_unicode_text_take_v1";
      runtime(name, builder.getVoidTy(), {out, pointer(0), args[1], args[2]});
      auto *loaded = builder.CreateLoad(lower_type(i.type), out);
      end_lifetime(out);
      return loaded;
    }
    case SystemOperation::text_from_bytes_range: {
      const auto text = type(i.type).type_args.at(0);
      auto *out = storage(lower_type(text));
      start_lifetime(out);
      auto *status = runtime("lang_csv_text_from_range_v1", builder.getInt64Ty(),
                             {out, args[0], args[1], args[2]});
      auto *result = stdlib_result(i.type, status,
          [&] { return builder.CreateLoad(lower_type(text), out); });
      end_lifetime(out);
      return result;
    }
    case SystemOperation::text_from_bytes:
    case SystemOperation::text_from_rune:
    case SystemOperation::text_take_bytes: {
      const auto text = type(i.type).type_args.at(0);
      auto *out = storage(lower_type(text));
      start_lifetime(out);
      const char *name = *i.system == SystemOperation::text_from_bytes
                             ? "lang_text_from_bytes_v1"
                         : *i.system == SystemOperation::text_take_bytes
                             ? "lang_text_take_bytes_v1"
                             : "lang_text_from_rune_v1";
      auto *status = runtime(name, builder.getInt64Ty(), {out, args[0]});
      auto *result = stdlib_result(i.type, status,
          [&] { return builder.CreateLoad(lower_type(text), out); });
      end_lifetime(out);
      return result;
    }
    default: break;
    }
    auto element = [&] {
      if (type(i.type).kind == hir::TypeKind::Vec) return type(i.type).type_args.at(0);
      return type(sig.parameters.at(0).type).type_args.at(0);
    };
    switch (*i.system) {
    case SystemOperation::vec_empty:
    case SystemOperation::vec_make:
    case SystemOperation::vec_new_reserved: {
      auto t = element();
      // A filled unmanaged Vec can allocate its descriptor and payload under
      // one pool lock and then reuse the established trivial fill. Owned or
      // graph-carrying elements keep the original constructor/registration
      // sequence. The runtime still guards the test observer and falls back
      // to the canonical empty Vec plus resize for its event order.
      if (*i.system == SystemOperation::vec_make &&
          !owning(t) && !has_strong_edge(t)) {
        auto *value = runtime("lang_vec_new_filled_unmanaged_v1",
                              builder.getPtrTy(),
                              {args[0], builder.getInt64(stride(t)),
                               element_storage(t, args[1])});
        gc_register_vec(value, t);
        return value;
      }
      // An owning nominal enum whose actual discriminator selects a
      // payload-free variant needs no per-element copy or drop during the
      // fill. This stays inside the existing closed GC world: outside it
      // (O0/debug, hosted, package, async, foreign or non-Linux), emit exactly
      // the original constructor and resize sequence. Inside the closed world
      // the runtime marker/no-observer predicate and the actual tag test
      // select the optimized arm. Membership and later Member values keep the
      // ordinary owning callbacks.
      //
      // The canonical empty Vec plus resize path allocates a temporary
      // stride-sized snapshot when the element has a copy callback. This
      // payload-free fill does not run that callback, so a very large owning
      // stride may no longer need that old temporary snapshot allocation in
      // the optimized arm; low-memory behavior of that nested snapshot
      // allocation is therefore not exercised here. A pool-pair miss still
      // uses the runtime's original unpublished descriptor/payload retry.
      // Zero length keeps the runtime's empty-descriptor ordering, and an
      // out-of-range count keeps the canonical overflow fallback and Panic.
      if (*i.system == SystemOperation::vec_make && closed_gc_world &&
          owning(t)) {
        const auto variants = payload_free_enum_variants(t);
        if (!variants.empty()) {
          auto *fill = element_storage(t, args[1]);
          auto *tag = builder.CreateExtractValue(args[1], {0});
          auto *matches =
              builder.CreateICmpEQ(tag, builder.getInt32(variants.front()));
          for (size_t n = 1; n < variants.size(); ++n)
            matches = builder.CreateOr(
                matches,
                builder.CreateICmpEQ(tag, builder.getInt32(variants[n])));
          auto *take = builder.CreateAnd(
              builder.CreateNot(vec_rc_requires_runtime()), matches);
          auto *function = builder.GetInsertBlock()->getParent();
          auto *fast = llvm::BasicBlock::Create(
              context, "vec.make.payload_free", function);
          auto *general = llvm::BasicBlock::Create(
              context, "vec.make.owner_general", function);
          auto *done = llvm::BasicBlock::Create(
              context, "vec.make.owner_done", function);
          builder.CreateCondBr(take, fast, general);

          builder.SetInsertPoint(fast);
          auto *filled = runtime("lang_vec_new_filled_unmanaged_v1",
                                 builder.getPtrTy(),
                                 {args[0], builder.getInt64(stride(t)), fill});
          // The fill selected a payload-free variant, so no element callback
          // ran and no owner edge was created. Restore the canonical
          // callbacks before the collector can observe the descriptor; later
          // set/resize/push and final release use the owning element path.
          auto *copy_store = builder.CreateStore(
              value_op(t, true),
              builder.CreateStructGEP(vec_type, filled, 6));
          vec_memory(copy_store, true);
          auto *drop_store = builder.CreateStore(
              value_op(t, false),
              builder.CreateStructGEP(vec_type, filled, 7));
          vec_memory(drop_store, true);
          builder.CreateBr(done);

          builder.SetInsertPoint(general);
          auto *general_value = runtime(
              "lang_vec_new_v1", builder.getPtrTy(),
              {builder.getInt64(0), builder.getInt64(stride(t)),
               value_op(t, true), value_op(t, false)});
          runtime("lang_vec_resize_v1", builder.getVoidTy(),
                  {general_value, args[0], fill});
          builder.CreateBr(done);

          builder.SetInsertPoint(done);
          auto *value = builder.CreatePHI(builder.getPtrTy(), 2);
          value->addIncoming(filled, fast);
          value->addIncoming(general_value, general);
          gc_register_vec(value, t);
          return value;
        }
      }
      auto callback = [&](bool copy) -> llvm::Value * {
        return owning(t) ? static_cast<llvm::Value *>(value_op(t, copy))
                         : llvm::ConstantPointerNull::get(builder.getPtrTy());
      };
      const bool reserved = *i.system == SystemOperation::vec_new_reserved;
      auto *value = runtime(reserved ? "lang_vec_new_reserved_v1" : "lang_vec_new_v1",
                            builder.getPtrTy(), {reserved ? args[0] : builder.getInt64(0),
                                builder.getInt64(stride(t)), callback(true), callback(false)});
      if (*i.system == SystemOperation::vec_make)
        runtime("lang_vec_resize_v1", builder.getVoidTy(), {value, args[0], element_storage(t, args[1])});
      gc_register_vec(value, t);
      return value;
    }
    case SystemOperation::vec_empty_reserved_exact: {
      const auto t = element();
      auto *size = builder.getInt64(stride(t));
      auto *minimum = args[0];
      auto fallback = [&] {
        auto callback = [&](bool copy) -> llvm::Value * {
          return owning(t) ? static_cast<llvm::Value *>(value_op(t, copy))
                           : null_pointer();
        };
        gc_poll();
        auto *value = runtime("lang_vec_new_v1", builder.getPtrTy(),
                              {builder.getInt64(0), size, callback(true), callback(false)});
        gc_register_vec(value, t);
        auto *function = builder.GetInsertBlock()->getParent();
        auto *reserve = llvm::BasicBlock::Create(context, "vec.reserve", function);
        auto *done = llvm::BasicBlock::Create(context, "vec.reserve.done", function);
        builder.CreateCondBr(builder.CreateICmpNE(minimum, builder.getInt64(0)),
                             reserve, done);
        builder.SetInsertPoint(reserve);
        gc_poll();
        runtime("lang_vec_reserve_v1", builder.getVoidTy(), {value, minimum});
        builder.CreateBr(done);
        builder.SetInsertPoint(done);
        return value;
      };
      // Keep the two original wrapper polls and their registration order in
      // programs that can activate the collector. Decide the fast arm only
      // after all functions have been checked for possible GC registration.
      if (owning(t) || has_strong_edge(t) || !gc_controller_unneeded())
        return fallback();
      auto *nonempty_reserve = builder.CreateICmpNE(minimum, builder.getInt64(0));
      return emit_gc_free_vec_move([&] {
        return runtime("lang_vec_new_exact_reserved_unmanaged_v1",
                       builder.getPtrTy(), {minimum, size});
      }, fallback, nonempty_reserve);
    }
    case SystemOperation::vec_len: return vec_field(args[0], 1, builder.getInt64Ty());
    case SystemOperation::vec_capacity: return vec_field(args[0], 8, builder.getInt64Ty());
    case SystemOperation::vec_reserve:
      runtime("lang_vec_reserve_v1", builder.getVoidTy(), {args[0], args[1]}); break;
    case SystemOperation::vec_push: {
      auto t = element();
      auto *copy = copy_value(t, args[1]);
      // The borrowed argument is retained exactly once above, and that single
      // reference is what the append publishes. The reserved arm below reuses
      // the span this operation's inline slot path has always reported; the
      // owning arm keeps the default span the runtime ABI call it replaces
      // attributes a pin Panic to.
      if (reserved_vec_push(args[0], copy, t,
                            owning(t) ? SourceSpan{SourceSnapshotId{0}, 0, 0}
                                      : i.source))
        break;
      runtime("lang_vec_push_v1", builder.getVoidTy(),
              {args[0], element_storage(t, copy)});
      break;
    }
    case SystemOperation::vec_try_swap_take:
      return try_vec_swap_take(args[0], args[1], element(), i.type, i.source);
    case SystemOperation::vec_try_take_option_with_state:
      return try_vec_take_option_with_state(i, args);
    case SystemOperation::map_swap_take: {
      // This operation returns an element, even when that element is a Vec.
      const auto t = i.type;
      auto *layout = lower_type(t);
      if (type_owns_c_resource(t, true)) {
        guard(builder.getTrue(), 10, i.source);
        return llvm::UndefValue::get(layout);
      }
      const auto &data_layout = module.getDataLayout();
      const auto bytes = data_layout.getTypeAllocSize(layout).getFixedValue();
      const bool typed = bytes != 0 && bytes == stride(t) &&
                         data_layout.getABITypeAlign(layout).value() <= 16;
      auto inline_swap_take = [&] {
        auto *vec = args[0], *index = args[1];
        auto *length = vec_field(vec, 1, builder.getInt64Ty());
        auto *initialized = vec_field(vec, 2, builder.getInt64Ty());
        // The runtime rejects a partial prefix even when index is initialized.
        guard(builder.CreateOr(builder.CreateICmpUGE(index, length),
                               builder.CreateICmpNE(initialized, length)),
              4, i.source);
        auto *iterations = builder.CreateLoad(
            builder.getInt64Ty(), builder.CreateStructGEP(vec_type, vec, 4));
        iterations->setAtomic(llvm::AtomicOrdering::Acquire);
        iterations->setAlignment(llvm::Align(8));
        vec_memory(iterations, true);
        guard(builder.CreateICmpNE(iterations, builder.getInt64(0)), 8, i.source);
        auto *last = builder.CreateSub(length, builder.getInt64(1));
        auto *data = vec_field(vec, 5, builder.getPtrTy());
        auto *selected = builder.CreateGEP(layout, data, index);
        auto *moved = builder.CreateLoad(layout, selected);
        vec_memory(moved, false);
        auto *function = builder.GetInsertBlock()->getParent();
        auto *replace = llvm::BasicBlock::Create(context, "vec.swap_take.replace", function);
        auto *publish = llvm::BasicBlock::Create(context, "vec.swap_take.publish", function);
        builder.CreateCondBr(builder.CreateICmpNE(index, last), replace, publish);
        builder.SetInsertPoint(replace);
        auto *replacement = builder.CreateLoad(layout, builder.CreateGEP(layout, data, last));
        vec_memory(replacement, false);
        vec_memory(builder.CreateStore(replacement, selected), false);
        builder.CreateBr(publish);
        builder.SetInsertPoint(publish);
        publish_vec_swap_take(vec, last);
        return moved;
      };
      auto runtime_swap_take = [&] {
        return runtime_vec_swap_take(args[0], args[1], layout, i.source);
      };
      if (!typed) return runtime_swap_take();
      if (!owning(t)) return inline_swap_take();
      if (!closed_gc_world) return runtime_swap_take();
      return emit_gc_free_vec_move(inline_swap_take, runtime_swap_take);
    }
    case SystemOperation::vec_pop: {
      const auto t = element();
      auto *layout = lower_type(t);
      const auto &slot_layout = module.getDataLayout();
      const uint64_t bytes = slot_layout.getTypeAllocSize(layout).getFixedValue();
      const bool owner = owning(t);
      // A typed load must cover the runtime slot and stay within its alignment.
      const bool typed = bytes != 0 && bytes == stride(t) &&
                         slot_layout.getABITypeAlign(layout).value() <= 16;
      auto inline_pop = [&] {
        auto *length = vec_field(args[0], 1, builder.getInt64Ty());
        // The empty pop reports None before any pin check. The success branch
        // is stdlib_option's own block, so the moved SSA value is the payload;
        // no out scratch or lifetime is needed.
        return stdlib_option(
            i.type, builder.CreateICmpNE(length, builder.getInt64(0)),
            [&]() -> llvm::Value * {
              // Same acquire pin check as the runtime: panic before any element
              // or header byte changes.
              auto *iterations = builder.CreateLoad(
                  builder.getInt64Ty(),
                  builder.CreateStructGEP(vec_type, args[0], 4));
              iterations->setAtomic(llvm::AtomicOrdering::Acquire);
              iterations->setAlignment(llvm::Align(8));
              vec_memory(iterations, true);
              guard(builder.CreateICmpNE(iterations, builder.getInt64(0)), 8,
                    owner ? SourceSpan{SourceSnapshotId{0}, 0, 0} : i.source);
              auto *last = builder.CreateSub(length, builder.getInt64(1));
              auto *data = vec_field(args[0], 5, builder.getPtrTy());
              auto *address = builder.CreateGEP(layout, data, last);
              auto *moved = builder.CreateLoad(layout, address);
              vec_memory(moved, false);
              // Publish the shorter prefix before the moved bytes leave the
              // Vec; pop never shrinks storage.
              vec_memory(builder.CreateStore(
                             last,
                             builder.CreateStructGEP(vec_type, args[0], 1)),
                         true);
              auto *initialized = vec_field(args[0], 2, builder.getInt64Ty());
              auto *kept = builder.CreateSelect(
                  builder.CreateICmpUGT(initialized, last), last, initialized);
              vec_memory(builder.CreateStore(
                             kept,
                             builder.CreateStructGEP(vec_type, args[0], 2)),
                         true);
              return moved;
            });
      };
      if (!owner && typed) return inline_pop();

      auto runtime_pop = [&] {
        auto *out = storage(bytes == 0 ? builder.getInt8Ty() : layout);
        start_lifetime(out);
        auto *present = runtime("lang_vec_pop_v1", builder.getInt1Ty(), {args[0], out});
        auto *result = stdlib_option(i.type, present,
            [&] { return builder.CreateLoad(layout, out); });
        end_lifetime(out);
        return result;
      };
      if (!closed_gc_world || !typed) return runtime_pop();

      // Publishing a shorter owning prefix normally requires a critical
      // section. A concrete element graph with no type cycle cannot place this
      // Vec in a collected cycle through the moved element, so the proven
      // single-thread world may publish the adjacent typed prefix stores
      // directly. Keep the existing whole-program permission; the local arm
      // additionally requires the linked runtime marker and no strong Vec
      // observer. Every registration, pressure update, safepoint and callback
      // stays in place.
      auto *allowed = gc_free_vec_allowed();
      if (single_thread_vec_refs && gc_type_graph_acyclic(t))
        allowed = builder.CreateOr(allowed, gc_free_vec_local_allowed());
      return emit_gc_free_vec_move(inline_pop, runtime_pop, allowed, false);
    }
    case SystemOperation::vec_resize: {
      auto t = element();
      const auto kind = type(t).kind;
      const bool scalar = kind == hir::TypeKind::SignedInt ||
                          kind == hir::TypeKind::UnsignedInt ||
                          kind == hir::TypeKind::Isize ||
                          kind == hir::TypeKind::Usize ||
                          kind == hir::TypeKind::Float;
      auto *vec = args[0];
      auto *length = args[1];
      auto *fill = args[2];
      if (!scalar || owning(t)) {
        runtime("lang_vec_resize_v1", builder.getVoidTy(),
                {vec, length, element_storage(t, fill)});
        break;
      }

      // A scalar fill is already an SSA snapshot. Within capacity, preserve
      // the runtime's no-op and iteration-pin order around a typed fill loop.
      auto *function = builder.GetInsertBlock()->getParent();
      auto block = [&](const char *name) {
        return llvm::BasicBlock::Create(context, name, function);
      };
      auto *changed = block("vec.resize.changed");
      auto *slow = block("vec.resize.grow_storage");
      auto *in_place = block("vec.resize.in_place");
      auto *shorten = block("vec.resize.shorten");
      auto *loop = block("vec.resize.fill");
      auto *publish = block("vec.resize.publish");
      auto *done = block("vec.resize.done");
      auto *old = vec_field(vec, 1, builder.getInt64Ty());
      builder.CreateCondBr(builder.CreateICmpEQ(length, old), done, changed);
      builder.SetInsertPoint(changed);
      auto *capacity = vec_field(vec, 8, builder.getInt64Ty());
      builder.CreateCondBr(builder.CreateICmpUGT(length, capacity), slow,
                           in_place);

      builder.SetInsertPoint(slow);
      runtime("lang_vec_resize_v1", builder.getVoidTy(),
              {vec, length, element_storage(t, fill)});
      builder.CreateBr(done);

      builder.SetInsertPoint(in_place);
      auto *iterations = vec_field(vec, 4, builder.getInt64Ty());
      iterations->setAtomic(llvm::AtomicOrdering::Acquire);
      iterations->setAlignment(llvm::Align(8));
      guard(builder.CreateICmpNE(iterations, builder.getInt64(0)), 8, i.source);
      auto *data = vec_field(vec, 5, builder.getPtrTy());
      auto *ready = builder.GetInsertBlock();
      builder.CreateCondBr(builder.CreateICmpULT(length, old), shorten, loop);

      builder.SetInsertPoint(shorten);
      auto *initialized = vec_field(vec, 2, builder.getInt64Ty());
      auto *keep = builder.CreateSelect(
          builder.CreateICmpULT(initialized, length), initialized, length);
      builder.CreateBr(publish);

      builder.SetInsertPoint(loop);
      auto *index = builder.CreatePHI(builder.getInt64Ty(), 2);
      index->addIncoming(old, ready);
      auto *address = builder.CreateGEP(lower_type(t), data, index);
      vec_memory(builder.CreateStore(fill, address), false);
      auto *next = builder.CreateAdd(index, builder.getInt64(1));
      index->addIncoming(next, loop);
      auto *back_edge = builder.CreateCondBr(
          builder.CreateICmpEQ(next, length), publish, loop);
      if (module.getTargetTriple().str() == "x86_64-unknown-linux-gnu" &&
          machine->getOptLevel() == llvm::CodeGenOptLevel::Default) {
        // Keep the optimized fill loop within an x86 instruction cache line.
        auto *alignment = llvm::MDNode::get(
            context, {llvm::MDString::get(context, "llvm.loop.align"),
                      llvm::ConstantAsMetadata::get(builder.getInt32(64))});
        auto *loop_id = llvm::MDNode::getDistinct(context, {nullptr, alignment});
        loop_id->replaceOperandWith(0, loop_id);
        back_edge->setMetadata(llvm::LLVMContext::MD_loop, loop_id);
      }

      builder.SetInsertPoint(publish);
      auto *prefix = builder.CreatePHI(builder.getInt64Ty(), 2);
      prefix->addIncoming(keep, shorten);
      prefix->addIncoming(length, loop);
      vec_memory(builder.CreateStore(
                     prefix, builder.CreateStructGEP(vec_type, vec, 2)), true);
      vec_memory(builder.CreateStore(
                     length, builder.CreateStructGEP(vec_type, vec, 1)), true);
      builder.CreateBr(done);
      builder.SetInsertPoint(done);
      break;
    }
    case SystemOperation::vec_clear: {
      if (owning(element())) {
        runtime("lang_vec_clear_v1", builder.getVoidTy(), {args[0]});
        break;
      }
      auto *length = vec_field(args[0], 1, builder.getInt64Ty());
      auto *initialized = vec_field(args[0], 2, builder.getInt64Ty());
      auto *present = builder.CreateICmpNE(
          builder.CreateOr(length, initialized), builder.getInt64(0));
      auto *function = builder.GetInsertBlock()->getParent();
      auto *clear = llvm::BasicBlock::Create(context, "vec.clear", function);
      auto *done = llvm::BasicBlock::Create(context, "vec.cleared", function);
      builder.CreateCondBr(present, clear, done);
      builder.SetInsertPoint(clear);
      auto *iterations = builder.CreateLoad(
          builder.getInt64Ty(),
          builder.CreateStructGEP(vec_type, args[0], 4));
      iterations->setAtomic(llvm::AtomicOrdering::Acquire);
      iterations->setAlignment(llvm::Align(8));
      vec_memory(iterations, true);
      guard(builder.CreateICmpNE(iterations, builder.getInt64(0)), 8, i.source);
      for (unsigned field : {2u, 1u}) {
        auto *address = builder.CreateStructGEP(vec_type, args[0], field);
        vec_memory(builder.CreateStore(builder.getInt64(0), address), true);
      }
      builder.CreateBr(done);
      builder.SetInsertPoint(done);
      break;
    }
    case SystemOperation::vec_can_discard_trivial: {
      auto *copy = vec_field(args[0], 6, builder.getPtrTy());
      auto *drop = vec_field(args[0], 7, builder.getPtrTy());
      auto *iterations = vec_field(args[0], 4, builder.getInt64Ty());
      iterations->setAtomic(llvm::AtomicOrdering::Acquire);
      iterations->setAlignment(llvm::Align(8));
      auto *no_owners = builder.CreateAnd(builder.CreateIsNull(copy), builder.CreateIsNull(drop));
      auto *unpinned = builder.CreateICmpEQ(iterations, builder.getInt64(0));
      return builder.CreateAnd(builder.CreateAnd(no_owners, unpinned),
                               builder.CreateIsNull(vec_observer()));
    }
    case SystemOperation::vec_try_move_trivial:
      return runtime("lang_vec_try_move_trivial_v1", builder.getInt1Ty(),
                     {args[0], args[1], args[2], args[3]});
    case SystemOperation::vec_extend_trivial:
      return runtime("lang_vec_extend_trivial_v1", builder.getInt1Ty(),
                     {args[0], args[1]});
    case SystemOperation::vec_try_clone_reserved_trivial: {
      // The fused allocation is only for Vecs that need neither element
      // callbacks nor GC registration.
      const auto t = element();
      if (owning(t) || has_strong_edge(t))
        return stdlib_variant(i.type, 0, nullptr);
      auto *clone = runtime("lang_vec_try_clone_reserved_trivial_v1",
                            builder.getPtrTy(), {args[0]});
      return stdlib_option(i.type, builder.CreateICmpNE(clone, null_pointer()),
                           [&] { return clone; });
    }
    case SystemOperation::vec_try_erase_trivial: {
      const auto t = element();
      if (owning(t))
        return try_vec_swap_take(args[0], args[1], t, i.type, i.source, true);
      if (!closed_gc_world || !direct_vec_element(t) || has_strong_edge(t) ||
          type_owns_c_resource(t))
        return stdlib_variant(i.type, 0, nullptr);

      auto *layout = lower_type(t);
      if (module.getDataLayout().getABITypeAlign(layout).value() > 16)
        return stdlib_variant(i.type, 0, nullptr);

      auto *vec = args[0];
      auto *index = args[1];
      auto *length = vec_field(vec, 1, builder.getInt64Ty());
      auto *initialized = vec_field(vec, 2, builder.getInt64Ty());
      auto *layout_matches = builder.CreateAnd(
          builder.CreateAnd(
              builder.CreateIsNull(vec_field(vec, 6, builder.getPtrTy())),
              builder.CreateIsNull(vec_field(vec, 7, builder.getPtrTy()))),
          builder.CreateICmpEQ(vec_field(vec, 3, builder.getInt64Ty()),
                               builder.getInt64(stride(t))));
      auto *iterations = builder.CreateLoad(
          builder.getInt64Ty(), builder.CreateStructGEP(vec_type, vec, 4));
      iterations->setAtomic(llvm::AtomicOrdering::Acquire);
      iterations->setAlignment(llvm::Align(8));
      vec_memory(iterations, true);
      // A rejected fast path leaves the descriptor untouched. The public
      // path retains its original check order and Panic source locations.
      auto *valid = builder.CreateAnd(builder.CreateICmpULT(index, length),
                                      builder.CreateICmpEQ(initialized, length));
      auto *unobserved = builder.CreateIsNull(vec_observer());
      auto *eligible = builder.CreateAnd(
          builder.CreateAnd(layout_matches, unobserved),
          builder.CreateAnd(valid,
                            builder.CreateICmpEQ(iterations, builder.getInt64(0))));
      return stdlib_option(i.type, eligible, [&]() -> llvm::Value * {
        auto *last = builder.CreateSub(length, builder.getInt64(1));
        auto *data = vec_field(vec, 5, builder.getPtrTy());
        auto *target = builder.CreateGEP(layout, data, index);
        auto *removed = builder.CreateLoad(layout, target);
        vec_memory(removed, false);
        auto *function = builder.GetInsertBlock()->getParent();
        auto *entry = builder.GetInsertBlock();
        auto *move = llvm::BasicBlock::Create(context, "vec.erase.move", function);
        auto *publish = llvm::BasicBlock::Create(context, "vec.erase.publish", function);
        builder.CreateCondBr(builder.CreateICmpULT(index, last), move, publish);
        builder.SetInsertPoint(move);
      const auto slot_bytes = stride(t);
      // Move complete blocks with four baseline x86-64 vector registers.
      // Load each overlapping source block before writing its destination,
      // then handle the remaining slots as values.
      constexpr uint64_t block_bytes = 64;
      llvm::Value *first_tail = index;
      auto *tail = move;
      if (slot_bytes < block_bytes && block_bytes % slot_bytes == 0) {
        const auto lanes = block_bytes / slot_bytes;
        auto *unit = builder.getInt64(lanes);
        auto *count = builder.CreateSub(last, index);
        auto *full_end = builder.CreateSub(last, builder.CreateURem(count, unit));
        auto *wide = llvm::BasicBlock::Create(context, "vec.erase.wide", function);
        auto *tail_check = llvm::BasicBlock::Create(context, "vec.erase.tail_check", function);
        tail = llvm::BasicBlock::Create(context, "vec.erase.tail", function);
        builder.CreateCondBr(builder.CreateICmpULT(index, full_end), wide, tail_check);

        builder.SetInsertPoint(wide);
        auto *position = builder.CreatePHI(builder.getInt64Ty(), 2);
        position->addIncoming(index, move);
        auto *next = builder.CreateAdd(position, unit);
        auto *to = builder.CreateGEP(layout, data, position);
        auto *from = builder.CreateGEP(layout, to, builder.getInt64(1));
        auto *block = llvm::FixedVectorType::get(builder.getInt8Ty(), block_bytes);
        auto *payload = builder.CreateAlignedLoad(block, from, llvm::Align(1));
        vec_memory(payload, false);
        vec_memory(builder.CreateAlignedStore(payload, to, llvm::Align(1)), false);
        position->addIncoming(next, wide);
        builder.CreateCondBr(builder.CreateICmpULT(next, full_end), wide, tail_check);

        builder.SetInsertPoint(tail_check);
        auto *remaining = builder.CreatePHI(builder.getInt64Ty(), 2);
        remaining->addIncoming(index, move);
        remaining->addIncoming(next, wide);
        first_tail = remaining;
        builder.CreateCondBr(builder.CreateICmpULT(first_tail, last), tail, publish);
        entry = tail_check;
      }
      builder.SetInsertPoint(tail);
      auto *position = builder.CreatePHI(builder.getInt64Ty(), 2);
        position->addIncoming(first_tail, entry);
        auto *next = builder.CreateAdd(position, builder.getInt64(1));
        auto *from = builder.CreateGEP(layout, data, next);
        auto *to = builder.CreateGEP(layout, data, position);
        auto *replacement = builder.CreateLoad(layout, from);
        vec_memory(replacement, false);
        vec_memory(builder.CreateStore(replacement, to), false);
        position->addIncoming(next, tail);
        builder.CreateCondBr(builder.CreateICmpULT(next, last), tail, publish);
        builder.SetInsertPoint(publish);
        vec_memory(builder.CreateStore(last, builder.CreateStructGEP(vec_type, vec, 2)), true);
        vec_memory(builder.CreateStore(last, builder.CreateStructGEP(vec_type, vec, 1)), true);
        return removed;
      });
    }
    case SystemOperation::vec_rotate_right_one: {
      // Preserve observable foreign retain and release calls in the source loop.
      const auto t = element();
      if (type_owns_c_resource(t)) return builder.getFalse();
      // A closed O2 executable knows every concrete direct element has no
      // layout-derived element callback. Confirm that, the published stride
      // and the absent test observer at run time before skipping the runtime
      // entry; any other descriptor keeps the exact original dispatch.
      if (closed_gc_world && direct_vec_element(t)) {
        auto *vec = args[0];
        auto *layout = builder.CreateAnd(
            builder.CreateAnd(
                builder.CreateIsNull(vec_field(vec, 6, builder.getPtrTy())),
                builder.CreateIsNull(vec_field(vec, 7, builder.getPtrTy()))),
            builder.CreateICmpEQ(vec_field(vec, 3, builder.getInt64Ty()),
                                 builder.getInt64(stride(t))));
        auto *eligible =
            builder.CreateAnd(layout, builder.CreateNot(vec_rc_requires_runtime()));
        return emit_gc_free_vec_move(
            [&]() -> llvm::Value * {
              // With no copy/drop callbacks the runtime only checks the inclusive
              // endpoint against length and initialized, then declines before the
              // pin check. Keep both checks and the original unlocated vec-index
              // Panic, then return the same false result.
              auto *last = builder.CreateSelect(
                  builder.CreateICmpULT(args[1], args[2]), args[2], args[1]);
              emit_vec_check(vec, last, SourceSpan{SourceSnapshotId{0}, 0, 0});
              return builder.getFalse();
            },
            [&] {
              return runtime("lang_vec_rotate_right_one_v1", builder.getInt1Ty(),
                             {vec, args[1], args[2]});
            },
            eligible, false);
      }
      return runtime("lang_vec_rotate_right_one_v1", builder.getInt1Ty(),
                     {args[0], args[1], args[2]});
    }
    case SystemOperation::vec_pin_begin: update_vec_pin(args[0], true); break;
    case SystemOperation::vec_pin_end: update_vec_pin(args[0], false); break;
    default: fail("invalid verified value operation");
    }
    return builder.getInt8(0);
  }

  // Private std/box operations. The public Box[A] value carries exactly one
  // private BoxCell[A] handle. A single static predicate decides whether the
  // handle is a compact fixed-payload cell or the legacy one-element Vec, and
  // the same predicate is used by copy/drop, Weak and GC. The fallback path
  // keeps the real Vec element callbacks, checked access and registration;
  // the compact path is a direct payload load/store at handle + 32.
  llvm::Value *box_system_call(const ir::Instruction &i,
                               llvm::ArrayRef<llvm::Value *> args) {
    using hir::SystemOperation;
    if (!i.system ||
        (*i.system != SystemOperation::box_cell_new &&
         *i.system != SystemOperation::box_cell_get &&
         *i.system != SystemOperation::box_cell_set))
      return nullptr;
    const auto &signature = type(i.signature);
    if (signature.kind != hir::TypeKind::Function || signature.throws_type)
      fail("Box cell operation signature is invalid");
    auto element_of = [&](TypeId box) -> TypeId {
      const auto &t = type(box);
      if (t.kind != hir::TypeKind::NominalStruct ||
          t.type_args.size() != 1)
        fail("Box cell operation received a non-Box value");
      const auto element = t.type_args[0];
      if (type(element).kind == hir::TypeKind::TypeParameter)
        fail("Box cell operation requires a concrete element type");
      // The operation is private to the canonical Box shape: exactly one
      // private field of BoxCell[T]. This prevents a same-named or future
      // multi-field Box from being addressed as a single cell.
      const auto fields = aggregates.fields(box);
      if (fields.size() != 1)
        fail("Box cell operation target is not the canonical Box shape");
      const auto &cell = type(fields.front().type);
      if (cell.kind != hir::TypeKind::BoxCell ||
          cell.type_args.size() != 1 || cell.type_args[0] != element)
        fail("Box cell operation target field is not BoxCell[T]");
      return element;
    };
    // Mirrors runtime/native/box_cell.hpp version 1. The compiler cannot
    // include the freestanding runtime header, so the two sides stay in sync
    // through the private ABI constants and the final runtime link tests.
    constexpr uint64_t kBoxCellPayloadOffset = 32;
    constexpr uint64_t kBoxCellMaxPayloadAlign = 8;
    auto *i64 = builder.getInt64Ty();
    auto *i8 = builder.getInt8Ty();
    auto payload = [&](llvm::Value *cell) {
      return builder.CreateGEP(i8, cell,
                               builder.getInt64(kBoxCellPayloadOffset));
    };
    auto layout_of = [&](TypeId element) {
      auto *layout = lower_type(element);
      if (!layout->isSized()) fail("Box cell element has no fixed layout");
      const auto &data_layout = module.getDataLayout();
      const auto bytes = data_layout.getTypeAllocSize(layout);
      if (bytes.isScalable()) fail("Box cell element has a scalable layout");
      return std::pair<uint64_t, uint64_t>{
          bytes.getFixedValue(),
          data_layout.getABITypeAlign(layout).value()};
    };
    auto callbacks = [&](TypeId element, bool copy) -> llvm::Value * {
      return owning(element) ? static_cast<llvm::Value *>(value_op(element, copy))
                             : llvm::ConstantPointerNull::get(
                                   builder.getPtrTy());
    };

    if (*i.system == SystemOperation::box_cell_new) {
      if (args.size() != 1 || signature.parameters.size() != 1)
        fail("Box cell new requires one value");
      const auto element = element_of(i.type);
      const auto [bytes, align] = layout_of(element);
      llvm::Value *cell = nullptr;
      if (compact_box_element(element)) {
        // The compact ABI is the reviewed runtime contract: non-empty,
        // alignment <= 8 and exactly one LangHandle + payload allocation.
        if (bytes == 0 || align > kBoxCellMaxPayloadAlign ||
            kBoxCellPayloadOffset % align != 0)
          fail("compact Box element violates the fixed cell ABI");
        cell = runtime("lang_box_cell_new_v1", builder.getPtrTy(),
                       {builder.getInt64(bytes), builder.getInt64(align)});
        auto *store = builder.CreateStore(args[0], payload(cell));
        store->setAlignment(llvm::Align(align));
        vec_memory(store, false);
      } else {
        // Existing one-element Vec fallback: allocate, publish one fully
        // initialized element, then register exactly like vec_init.
        auto *value = runtime(
            "lang_vec_new_v1", builder.getPtrTy(),
            {builder.getInt64(1), builder.getInt64(stride(element)),
             callbacks(element, true), callbacks(element, false)});
        auto *data = vec_field(value, 5, builder.getPtrTy());
        auto *copied = copy_value(element, args[0]);
        auto *source = element_storage(element, copied);
        vec_memory(builder.CreateMemCpy(data, llvm::MaybeAlign(1), source,
                                        llvm::MaybeAlign(1), bytes),
                   false);
        vec_memory(builder.CreateStore(
                       builder.getInt64(1),
                       builder.CreateStructGEP(vec_type, value, 2)),
                   true);
        gc_register_vec(value, element);
        cell = value;
      }
      auto *result = llvm::Constant::getNullValue(lower_type(i.type));
      return builder.CreateInsertValue(result, cell, {0});
    }

    if (signature.parameters.empty())
      fail("Box cell operation has no Box argument");
    const auto element = element_of(signature.parameters[0].type);
    const auto [bytes, align] = layout_of(element);
    auto *cell = builder.CreateExtractValue(args[0], {0});
    if (*i.system == SystemOperation::box_cell_get) {
      if (args.size() != 1) fail("Box cell get requires one Box value");
      if (compact_box_element(element)) {
        auto *load = builder.CreateLoad(lower_type(element), payload(cell));
        load->setAlignment(llvm::Align(align));
        vec_memory(load, false);
        return copy_value(element, load);
      }
      // The fallback is the ordinary checked one-element Vec read. Its result
      // is copied exactly like `value.cell[0]` before the cell keeps its owner.
      auto *address = runtime("lang_vec_at_v1", builder.getPtrTy(),
                              {cell, builder.getInt64(0)});
      auto *load = builder.CreateLoad(lower_type(element), address);
      vec_memory(load, false);
      return copy_value(element, load);
    }

    // box_cell_set
    if (args.size() != 2) fail("Box cell set requires a Box and a value");
    if (compact_box_element(element)) {
      auto *stored = copy_value(element, args[1]);
      auto *store = builder.CreateStore(stored, payload(cell));
      store->setAlignment(llvm::Align(align));
      vec_memory(store, false);
    } else {
      // lang_vec_set_v1 transfers one pre-copied owner and drops the previous
      // element exactly once, matching the source Vec element assignment.
      auto *copied = copy_value(element, args[1]);
      auto *address = element_storage(element, copied);
      runtime("lang_vec_set_v1", builder.getVoidTy(),
              {cell, builder.getInt64(0), address});
    }
    return builder.getInt8(0);
  }

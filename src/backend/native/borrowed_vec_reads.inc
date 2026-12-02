  struct VecReadBorrowPlan {
    std::set<ValueId> reads;
    std::set<LocalSlotId> bindings;
    bool preserves_string_elements = true;
  };
  struct LocalVecReadProof {
    VecReadBorrowPlan plan;
    std::vector<SymbolId> callees;
  };

  bool vec_read_proofs_ready = false;
  std::map<SymbolId, VecReadBorrowPlan> read_only_plans;
  const VecReadBorrowPlan *borrowed_vec_reads = nullptr;

  std::set<ValueId> projected_vec_reads;
  std::set<LocalSlotId> projected_vec_temporaries;
  std::set<ValueId> projected_vec_copies;
  std::optional<std::set<SymbolId>> string_comparisons;

  struct StringReadArgument {
    ValueId value;
    LocalSlotId owner;
    LocalSlotId temporary;
    SymbolId callee;
  };
  std::map<SymbolId, std::vector<StringReadArgument>> string_read_arguments;

  bool string_vec(TypeId id) {
    const auto &t = type(id);
    return t.kind == hir::TypeKind::Vec &&
           type(t.type_args[0]).kind == hir::TypeKind::String;
  }

  // These instructions neither release a local owner nor mutate a Vec.
  bool passive_argument(const ir::Instruction &i) {
    using ir::Op;
    switch (i.op) {
    case Op::load: case Op::borrow: case Op::begin_borrow: case Op::constant:
      return true;
    case Op::unary: case Op::binary: case Op::convert: case Op::field_read:
      return !owning(i.type);
    default:
      return false;
    }
  }

  std::optional<LocalSlotId> string_read_owner(
      const ir::Function &f, const std::vector<ir::Instruction> &row, size_t read) {
    using ir::Op;
    auto receiver = row[read].inputs[0];
    while (read != 0) {
      const auto &i = row[--read];
      if (!passive_argument(i)) return std::nullopt;
      if (i.result != receiver) continue;
      if (i.op == Op::borrow) {
        receiver = i.inputs[0];
        continue;
      }
      if (i.op != Op::load || !string_vec(i.type)) return std::nullopt;
      const auto &slot = f.slots[i.slot.value];
      if (!slot.inout && !slot.owning_parameter &&
          (slot.parameter ||
           (slot.owner && slot.owner->kind == hir::OwnerKind::binding)))
        return i.slot;
      return std::nullopt;
    }
    return std::nullopt;
  }

  std::vector<StringReadArgument> find_string_read_arguments(const ir::Function &f) {
    using ir::Op;
    using hir::TypeKind;
    std::vector<StringReadArgument> found;
    if (f.async) return found;
    for (const auto &block : f.blocks) {
      const auto &row = block.instructions;
      for (size_t p = 0; p + 3 < row.size(); ++p) {
        const auto &read = row[p];
        if (read.op != Op::vec_read || type(read.type).kind != TypeKind::String) continue;
        const auto &store = row[p + 1];
        const auto &begin = row[p + 2];
        const auto value = *read.result;
        if (store.op != Op::store || begin.op != Op::begin_borrow ||
            store.inputs[0] != value || begin.inputs.size() != 1 ||
            begin.inputs[0] != value || begin.slot != store.slot)
          continue;
        const auto &slot = f.slots[store.slot.value];
        if (!slot.owner || slot.owner->kind != hir::OwnerKind::temporary) continue;
        const auto owner = string_read_owner(f, row, p);
        if (!owner) continue;
        auto next = p + 3;
        while (next < row.size() && passive_argument(row[next])) ++next;
        if (next == row.size()) continue;
        const auto &call = row[next];
        if (call.op != Op::call || !call.origin) continue;
        const auto &signature = type(call.signature);
        if (signature.throws_type || owning(signature.result) ||
            std::any_of(signature.parameters.begin(), signature.parameters.end(), [](const auto &p) {
              return p.mode != hir::ParamMode::ordinary;
            }) ||
            std::count(call.inputs.begin() + 1, call.inputs.end(), value) != 1)
          continue;
        const auto &origin = call_origin(call.origin, call.source);
        if (origin.kind == hir::CalleeKind::direct && origin.direct_symbol)
          found.push_back({value, *owner, store.slot, *origin.direct_symbol});
      }
    }
    return found;
  }

  void identify_string_read_arguments(const ir::Function &f) {
    using ir::Op;
    const auto entries = string_read_arguments.find(f.symbol);
    if (entries == string_read_arguments.end()) return;
    std::map<ValueId, size_t> uses;
    std::map<LocalSlotId, size_t> slot_accesses;
    for (const auto &block : f.blocks) {
      for (const auto &i : block.instructions) {
        for (auto input : i.inputs) ++uses[input];
        switch (i.op) {
        case Op::load: case Op::store: case Op::address: case Op::move:
        case Op::take: case Op::begin_borrow:
        case Op::iteration_begin: case Op::iteration_end:
        case Op::iteration_test: case Op::iteration_read: case Op::iteration_next:
          ++slot_accesses[i.slot];
          break;
        default:
          break;
        }
      }
      for (auto input : block.terminator.inputs) ++uses[input];
    }
    for (const auto &item : entries->second) {
      const auto callee = read_only_plans.find(item.callee);
      if (callee == read_only_plans.end() || !callee->second.preserves_string_elements ||
          (borrowed_vec_reads && borrowed_vec_reads->bindings.contains(item.owner)) ||
          borrowed_pattern_slots.contains(item.owner) ||
          uses[item.value] != 3 || slot_accesses[item.temporary] != 2)
        continue;
      projected_vec_reads.insert(item.value);
      projected_vec_temporaries.insert(item.temporary);
    }
  }

  bool string_comparison(SymbolId symbol) {
    if (!string_comparisons.has_value()) {
      string_comparisons.emplace();
      for (const auto &f : input.functions) {
        using ir::Op;
        const auto &sig = type(f.signature);
        if (f.async || f.blocks.size() != 1 || f.slots.size() != 2 ||
            sig.throws_type || sig.parameters.size() != 2 ||
            type(sig.result).kind != hir::TypeKind::Bool ||
            std::any_of(sig.parameters.begin(), sig.parameters.end(),
                        [&](const auto &p) {
                          return p.mode != hir::ParamMode::ordinary ||
                                 type(p.type).kind != hir::TypeKind::String;
                        }))
          continue;
        const auto &block = f.blocks.front();
        if (block.terminator.kind == ir::Exit::return_ &&
            std::all_of(block.instructions.begin(), block.instructions.end(),
                        [](const auto &i) {
                          return i.op == Op::load || i.op == Op::borrow ||
                                 (i.op == Op::binary &&
                                  i.binary >= hir::BinaryOp::equal &&
                                  i.binary <= hir::BinaryOp::greater_equal);
                        }))
          string_comparisons->insert(f.symbol);
      }
    }
    return string_comparisons->contains(symbol);
  }

  void identify_projected_vec_reads(const ir::Function &f) {
    projected_vec_reads.clear();
    projected_vec_temporaries.clear();
    projected_vec_copies.clear();
    if (!closed_gc_world || f.async || !f.handlers.empty()) return;

    using ir::Op;
    const auto &nodes = input.hir.module().nodes;
    struct Candidate {
      ValueId value;
      LocalSlotId slot;
      std::optional<ValueId> field;
      std::optional<std::pair<ValueId, LocalSlotId>> comparison;
    };
    std::vector<Candidate> candidates;
    for (const auto &block : f.blocks) {
      const auto &row = block.instructions;
      for (size_t p = 0; p + 2 < row.size(); ++p) {
        const auto &read = row[p];
        const auto &store = row[p + 1];
        const auto &field = row[p + 2];
        if (read.op != Op::vec_read || !read.origin ||
            store.op != Op::store || field.op != Op::field_read ||
            store.inputs[0] != *read.result || field.inputs[0] != *read.result ||
            type(read.type).kind != hir::TypeKind::NominalStruct ||
            !owning(read.type))
          continue;
        const auto &slot = f.slots[store.slot.value];
        if (!slot.owner || slot.owner->kind != hir::OwnerKind::temporary ||
            slot.owner->identity != read.origin->value)
          continue;
        const auto &node = nodes.at(read.origin->value);
        if (node.kind() != hir::NodeKind::index_read ||
            type(nodes.at(node.children[0].value).type).kind != hir::TypeKind::Vec)
          continue;
        const auto fields = aggregates.fields(read.type);
        // Only immutable strings may own storage here. Other owners can run
        // callbacks, affect the collector, or keep a weak target alive.
        if (std::any_of(fields.begin(), fields.end(), [&](const auto &member) {
              return type(member.type).kind != hir::TypeKind::String &&
                     owning(member.type);
            }))
          continue;
        const bool owns_field = owning(field.type);
        if (owns_field &&
            (p + 3 >= row.size() || row[p + 3].op != Op::copy ||
             row[p + 3].inputs[0] != *field.result))
          continue;
        Candidate candidate{*read.result, store.slot,
                            owns_field ? field.result : std::nullopt, {}};
        if (owns_field && p + 5 < row.size()) {
          auto copy = *row[p + 3].result;
          const auto &holding = row[p + 4];
          const auto &begin = row[p + 5];
          if (holding.op == Op::store && holding.inputs[0] == copy &&
              begin.op == Op::begin_borrow && begin.slot == holding.slot &&
              begin.inputs.size() == 1 &&
              begin.inputs[0] == copy) {
            const auto &temporary = f.slots[holding.slot.value];
            if (temporary.owner &&
                temporary.owner->kind == hir::OwnerKind::temporary) {
              // No operation may release or change the source Vec between its
              // read and a direct, read-only comparison of ordinary Strings.
              for (size_t next = p + 6; next < row.size(); ++next) {
                const auto &i = row[next];
                if (i.op == Op::begin_borrow ||
                    ((i.op == Op::load || i.op == Op::borrow) &&
                     type(i.type).kind == hir::TypeKind::String))
                  continue;
                if (i.op == Op::call && i.origin && i.inputs.size() == 3 &&
                    std::count(i.inputs.begin() + 1, i.inputs.end(), copy) == 1) {
                  const auto &callee = call_origin(i.origin, i.source);
                  if (callee.kind == hir::CalleeKind::direct && callee.direct_symbol &&
                      string_comparison(*callee.direct_symbol))
                    candidate.comparison = {copy, holding.slot};
                }
                break;
              }
            }
          }
        }
        candidates.push_back(candidate);
      }
    }
    if (candidates.empty()) return;

    std::map<ValueId, size_t> uses;
    for (const auto &candidate : candidates) {
      uses.emplace(candidate.value, 0);
      if (candidate.field) uses.emplace(*candidate.field, 0);
      if (candidate.comparison) uses.emplace(candidate.comparison->first, 0);
    }
    std::vector<size_t> slot_accesses(f.slots.size());
    for (const auto &block : f.blocks) {
      auto count_use = [&](ValueId id) {
        if (auto it = uses.find(id); it != uses.end()) ++it->second;
      };
      for (const auto &i : block.instructions) {
        for (auto id : i.inputs) count_use(id);
        switch (i.op) {
        case Op::load: case Op::address: case Op::store: case Op::move: case Op::begin_borrow:
        case Op::take: case Op::iteration_begin: case Op::iteration_end:
        case Op::iteration_test: case Op::iteration_read: case Op::iteration_next:
          ++slot_accesses[i.slot.value];
          break;
        default:
          break;
        }
      }
      for (auto id : block.terminator.inputs) count_use(id);
    }
    for (const auto &candidate : candidates) {
      if (uses.at(candidate.value) != 2 || slot_accesses[candidate.slot.value] != 1 ||
          (candidate.field && uses.at(*candidate.field) != 1))
        continue;
      projected_vec_reads.insert(candidate.value);
      projected_vec_temporaries.insert(candidate.slot);
      if (candidate.comparison) {
        auto [copy, slot] = *candidate.comparison;
        if (uses.at(copy) == 3 && slot_accesses[slot.value] == 2) {
          projected_vec_copies.insert(copy);
          projected_vec_temporaries.insert(slot);
        }
      }
    }
  }

  bool any_owned_vec_read(const ir::Function &f) {
    for (const auto &block : f.blocks)
      for (const auto &i : block.instructions)
        if (i.op == ir::Op::vec_read && type(i.type).kind == hir::TypeKind::Vec)
          return true;
    return false;
  }

  // Replacing a snapshot with borrowed bits requires the source's real owner
  // to stay alive and its path to remain unmodified. Check local operations
  // and record direct callees for a separate, nonrecursive graph check.
  std::optional<LocalVecReadProof> inspect_vec_read_proof(const ir::Function &f) {
    using ir::Op;
    std::map<ValueId, const ir::Instruction *> definitions;
    std::map<ValueId, size_t> uses;
    std::map<LocalSlotId, const ir::Instruction *> bindings;
    std::set<const ir::Instruction *> snapshot_stores;
    std::set<const ir::Instruction *> snapshot_takes;
    std::set<LocalSlotId> snapshot_slots;
    LocalVecReadProof result;
    auto &plan = result.plan;
    auto scalar = [&](TypeId id) {
      using K = hir::TypeKind;
      switch (type(id).kind) {
      case K::Bool: case K::SignedInt: case K::UnsignedInt:
      case K::Isize: case K::Usize: case K::Float:
        return true;
      default:
        return false;
      }
    };
    // Copying or dropping these values cannot change an owning Vec edge.
    auto leaf_value = [&](auto &&visit, TypeId id, unsigned depth) -> bool {
      const auto &t = type(id);
      if (!owning(id) || t.kind == hir::TypeKind::String) return true;
      if (depth >= 64) return false;
      auto all_fields = [&](const auto &fields) {
        return std::all_of(fields.begin(), fields.end(), [&](const auto &field) {
          return visit(visit, field.type, depth + 1);
        });
      };
      if (t.kind == hir::TypeKind::NominalStruct)
        return all_fields(aggregates.fields(id));
      if (t.kind != hir::TypeKind::NominalEnum) return false;
      for (const auto &variant : aggregates.declaration(id).variants)
        if (!all_fields(aggregates.fields(id, variant.symbol))) return false;
      return true;
    };
    auto local_value = [&](TypeId id) {
      const auto &t = type(id);
      if (t.kind == hir::TypeKind::Vec)
        return leaf_value(leaf_value, t.type_args[0], 0);
      return leaf_value(leaf_value, id, 0);
    };
    for (const auto &s : f.slots)
      if ((s.inout && !scalar(s.type)) || s.owning_parameter) return std::nullopt;
    if (f.async || !f.handlers.empty()) return std::nullopt;
    for (const auto &block : f.blocks) {
      for (size_t p = 0; p < block.instructions.size(); ++p) {
        const auto &i = block.instructions[p];
        if (i.result) definitions.emplace(*i.result, &i);
        for (auto input : i.inputs) ++uses[input];
        if (i.op != Op::vec_read || type(i.type).kind != hir::TypeKind::Vec)
          continue;
        if (p + 3 >= block.instructions.size()) return std::nullopt;
        const auto &initial = block.instructions[p + 1];
        const auto &take = block.instructions[p + 2];
        const auto &binding = block.instructions[p + 3];
        if (initial.op != Op::store || take.op != Op::take ||
            binding.op != Op::store || initial.slot != take.slot ||
            binding.slot == initial.slot ||
            initial.inputs[0] != *i.result || binding.inputs[0] != *i.result)
          return std::nullopt;
        const auto &temp = f.slots[initial.slot.value];
        const auto &bound = f.slots[binding.slot.value];
        if (temp.parameter || !temp.owner ||
            temp.owner->kind != hir::OwnerKind::temporary ||
            bound.parameter || !bound.owner ||
            bound.owner->kind != hir::OwnerKind::binding ||
            !bindings.emplace(binding.slot, &i).second)
          return std::nullopt;
        snapshot_stores.insert(&initial);
        snapshot_stores.insert(&binding);
        snapshot_takes.insert(&take);
        snapshot_slots.insert(initial.slot);
        snapshot_slots.insert(binding.slot);
        plan.reads.insert(*i.result);
        plan.bindings.insert(binding.slot);
      }
      for (auto input : block.terminator.inputs) ++uses[input];
    }

    auto define = [&](ValueId value) {
      auto found = definitions.find(value);
      return found == definitions.end() ? nullptr : found->second;
    };
    auto local = [&](LocalSlotId slot) {
      // These slots hold borrowed bits, not an owner that can be replaced or moved.
      if (snapshot_slots.contains(slot)) return false;
      const auto &s = f.slots[slot.value];
      return (s.inout && scalar(s.type)) || (!s.parameter && local_value(s.type));
    };
    auto local_address = [&](ValueId value) {
      const auto *address = define(value);
      return address && address->op == Op::address && local(address->slot);
    };
    auto vec_receiver = [&](const ir::Instruction &i) {
      const auto *receiver = define(i.inputs[0]);
      return receiver && type(receiver->type).kind == hir::TypeKind::Vec;
    };

    auto string_receiver = [&](const ir::Instruction &i) {
      const auto *receiver = define(i.inputs[0]);
      return receiver && type(receiver->type).kind == hir::TypeKind::String;
    };

    auto leaf_vec_receiver = [&](const ir::Instruction &i) {
      const auto *receiver = define(i.inputs[0]);
      if (!receiver) return false;
      const auto &vec = type(receiver->type);
      return vec.kind == hir::TypeKind::Vec &&
          leaf_value(leaf_value, vec.type_args[0], 0);
    };

    // Each supported projection has one parent. A provisional false rejects
    // cycles; memoize the final answer so shared prefixes are checked once.
    std::map<ValueId, bool> anchored_values;
    auto anchored = [&](ValueId value) {
      std::vector<ValueId> followed;
      bool ordinary_root = false;
      for (;;) {
        auto [known, first] = anchored_values.try_emplace(value, false);
        if (!first) {
          ordinary_root = known->second;
          break;
        }
        followed.push_back(value);
        const auto *definition = define(value);
        if (!definition) break;
        if (definition->op == Op::borrow || definition->op == Op::field_read) {
          value = definition->inputs[0];
          continue;
        }
        if (definition->op != Op::load) break;
        const auto &slot = f.slots[definition->slot.value];
        if (slot.parameter) {
          ordinary_root = true;
          break;
        }
        auto snapshot = bindings.find(definition->slot);
        if (snapshot == bindings.end()) break;
        value = snapshot->second->inputs[0];
      }
      if (ordinary_root)
        for (auto proven : followed) anchored_values.at(proven) = true;
      return ordinary_root;
    };
    for (const auto &[_, snapshot] : bindings) {
      if (uses[*snapshot->result] != 2 ||
          !anchored(snapshot->inputs[0]))
        return std::nullopt;
    }

    for (const auto &block : f.blocks) {
      for (const auto &i : block.instructions) {
        switch (i.op) {
        case Op::function:
          if (!i.inputs.empty()) return std::nullopt;
          break;
        case Op::constant: case Op::unary: case Op::binary: case Op::convert:
        case Op::copy: case Op::struct_init: case Op::enum_init:
        case Op::enum_test: case Op::enum_payload:
          if (!local_value(i.type)) return std::nullopt;
          break;
        case Op::load:
          if (!local_value(i.type) && !f.slots[i.slot.value].parameter &&
              !bindings.contains(i.slot))
            return std::nullopt;
          break;
        case Op::borrow:
          break;
        case Op::field_read:
          if (!local_value(i.type)) {
            if (type(i.type).kind != hir::TypeKind::Vec ||
                !anchored(i.inputs[0])) return std::nullopt;
          }
          break;
        case Op::vec_read:
          if ((!vec_receiver(i) && !string_receiver(i)) ||
              (!local_value(i.type) && !plan.reads.contains(*i.result)))
            return std::nullopt;
          break;
        case Op::vec_length: case Op::vec_check:
          if (!vec_receiver(i)) return std::nullopt;
          break;
        case Op::vec_set:
          if (!leaf_vec_receiver(i)) return std::nullopt;
          if (string_vec(define(i.inputs[0])->type)) plan.preserves_string_elements = false;
          break;
        case Op::store:
          if (!local(i.slot) && !snapshot_stores.contains(&i)) return std::nullopt;
          break;
        case Op::take:
          if (!local(i.slot) && !snapshot_takes.contains(&i)) return std::nullopt;
          break;
        case Op::destroy:
          if (!local(i.slot) && !bindings.contains(i.slot)) return std::nullopt;
          break;
        case Op::address:
          if (!local(i.slot)) return std::nullopt;
          break;
        case Op::load_indirect: case Op::store_indirect:
          if (!local_address(i.inputs[0])) return std::nullopt;
          break;
        case Op::system_call:
          if (i.system == hir::SystemOperation::text_len ||
              i.system == hir::SystemOperation::text_byte_len ||
              i.system == hir::SystemOperation::text_byte_at ||
              i.system == hir::SystemOperation::text_cursor_at ||
              i.system == hir::SystemOperation::text_cursor_read ||
              i.system == hir::SystemOperation::text_bytes ||
              i.system == hir::SystemOperation::text_classify_ascii)
            break;
          // These fixed signatures append bytes to a Vec[u8] and only read
          // the string. They cannot replace or run callbacks for a Vec[string].
          if (i.system == hir::SystemOperation::text_append_utf8_range ||
              i.system == hir::SystemOperation::text_append_doubled_ascii ||
              i.system == hir::SystemOperation::text_append_unmarked_ascii)
            break;
          if (i.system == hir::SystemOperation::vec_push) {
            if (!vec_receiver(i) ||
                owning(type(define(i.inputs[0])->type).type_args[0]))
              return std::nullopt;
            break;
          }
          if (i.system == hir::SystemOperation::vec_pop ||
              i.system == hir::SystemOperation::map_swap_take) {
            if (!leaf_vec_receiver(i)) return std::nullopt;
            if (string_vec(define(i.inputs[0])->type)) plan.preserves_string_elements = false;
            break;
          }
          if (i.system != hir::SystemOperation::map_probe_requires_copy &&
              (i.system != hir::SystemOperation::vec_len || !vec_receiver(i)))
            return std::nullopt;
          break;
        case Op::call: {
          if (!i.origin || !local_value(i.type)) return std::nullopt;
          const auto &callee = call_origin(i.origin, i.source);
          if (callee.kind != hir::CalleeKind::direct || !callee.direct_symbol)
            return std::nullopt;
          result.callees.push_back(*callee.direct_symbol);
          break;
        }
        case Op::save_output:
        case Op::exit_begin: case Op::ownership_begin: case Op::ownership_end:
        case Op::begin_borrow: case Op::end_borrow:
          break;
        default:
          return std::nullopt;
        }
      }
      switch (block.terminator.kind) {
      case ir::Exit::branch: case ir::Exit::conditional: case ir::Exit::unreachable:
        break;
      case ir::Exit::return_:
        for (auto value : block.terminator.inputs) {
          const auto *definition = define(value);
          if (!definition || !local_value(definition->type)) return std::nullopt;
          if (owning(definition->type) && definition->op != Op::copy &&
              definition->op != Op::call &&
              !(definition->op == Op::system_call &&
                (definition->system == hir::SystemOperation::text_bytes ||
                 definition->system == hir::SystemOperation::vec_pop ||
                 definition->system == hir::SystemOperation::map_swap_take)))
            return std::nullopt;
        }
        break;
      default:
        return std::nullopt;
      }
    }
    return result;
  }

  void prepare_vec_read_proofs() {
    vec_read_proofs_ready = true;
    if (!closed_gc_world) return;
    struct Node {
      bool discovered = false;
      std::optional<LocalVecReadProof> checked;
      size_t remaining = 0;
      std::vector<size_t> callers;
    };
    std::map<SymbolId, size_t> by_symbol;
    std::vector<Node> graph(input.functions.size());
    std::vector<size_t> search;
    auto discover = [&](size_t i) {
      if (graph[i].discovered) return;
      graph[i].discovered = true;
      search.push_back(i);
    };
    for (size_t i = 0; i < input.functions.size(); ++i) {
      const auto &f = input.functions[i];
      by_symbol.emplace(f.symbol, i);
      if (any_owned_vec_read(f)) discover(i);
      auto reads = find_string_read_arguments(f);
      if (!reads.empty()) string_read_arguments.emplace(f.symbol, std::move(reads));
    }
    for (const auto &[_, reads] : string_read_arguments) {
      for (const auto &item : reads) {
        const auto target = by_symbol.find(item.callee);
        if (target != by_symbol.end()) discover(target->second);
      }
    }

    // Only inspect functions reachable from an eligible projection shape.
    std::vector<size_t> ready;
    for (size_t cursor = 0; cursor < search.size(); ++cursor) {
      const auto i = search[cursor];
      auto &node = graph[i];
      node.checked = inspect_vec_read_proof(input.functions[i]);
      if (!node.checked) continue;
      node.remaining = node.checked->callees.size();
      for (auto symbol : node.checked->callees) {
        auto found = by_symbol.find(symbol);
        if (found == by_symbol.end()) continue;
        const auto callee = found->second;
        graph[callee].callers.push_back(i);
        discover(callee);
      }
      if (node.remaining == 0) ready.push_back(i);
    }

    // An unknown, rejected or recursive callee never reaches this queue.
    // Every recorded edge is decremented once, including repeated calls.
    for (size_t cursor = 0; cursor < ready.size(); ++cursor) {
      const auto i = ready[cursor];
      auto &node = graph[i];
      const auto preserves_strings = node.checked->plan.preserves_string_elements;
      read_only_plans.emplace(input.functions[i].symbol, std::move(node.checked->plan));
      for (auto caller : node.callers) {
        if (!preserves_strings)
          graph[caller].checked->plan.preserves_string_elements = false;
        if (--graph[caller].remaining == 0) ready.push_back(caller);
      }
    }
  }

  void identify_borrowed_vec_reads(const ir::Function &f) {
    if (!vec_read_proofs_ready) prepare_vec_read_proofs();
    auto plan = read_only_plans.find(f.symbol);
    borrowed_vec_reads = plan == read_only_plans.end() ? nullptr : &plan->second;
  }

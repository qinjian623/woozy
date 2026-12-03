#include "../../runtime/native/box_cell.hpp"
#include "../../runtime/native/weak.hpp"

#include <cassert>
#include <cstdint>

int main() {
  auto *cell = lang_box_cell_new_v1(sizeof(uint64_t), alignof(uint64_t));
  assert(cell->kind == LangHandleKind::box_cell);
  assert(lang_box_cell_payload_v1(cell) ==
         reinterpret_cast<unsigned char *>(cell) + kLangBoxCellPayloadOffsetV1);
  lang_box_cell_store_v1(cell, uint64_t{42});
  auto *weak = lang_weak_downgrade_v1(cell, &cell->weak_control);
  auto *alias = static_cast<LangHandle *>(lang_weak_upgrade_v1(weak));
  assert(alias == cell && lang_box_cell_load_v1<uint64_t>(alias) == 42);
  lang_handle_release_v1(cell);
  lang_box_cell_store_v1(alias, uint64_t{17});
  assert(lang_box_cell_load_v1<uint64_t>(alias) == 17);
  lang_handle_release_v1(alias);
  assert(lang_weak_upgrade_v1(weak) == nullptr);
  lang_weak_release_v1(weak);
}

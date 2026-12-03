#include "../../runtime/native/start.hpp"

#if defined(__x86_64__) && defined(__linux__)
#include "../../runtime/native/vdso.hpp"

struct alignas(4096) TestVdso {
  Elf64_Ehdr header{};
  Elf64_Phdr segments[2]{};
  Elf64_Dyn dynamics[9]{};
  Elf64_Word hash[4]{1, 1, 0, 0};
  Elf64_Sym symbol{};
  Elf64_Half version = 2;
  Elf64_Verdef definition{};
  Elf64_Verdaux version_name{};
  char strings[sizeof("LINUX_2.6\0__vdso_clock_gettime")] = "LINUX_2.6\0__vdso_clock_gettime";
  unsigned char code = 0;
};

static int vdso_test() {
  TestVdso image;
  const uintptr_t base = reinterpret_cast<uintptr_t>(&image);
  auto &h = image.header;
  h.e_ident[EI_MAG0] = ELFMAG0;
  h.e_ident[EI_MAG1] = ELFMAG1;
  h.e_ident[EI_MAG2] = ELFMAG2;
  h.e_ident[EI_MAG3] = ELFMAG3;
  h.e_ident[EI_CLASS] = ELFCLASS64;
  h.e_ident[EI_DATA] = ELFDATA2LSB;
  h.e_ident[EI_VERSION] = EV_CURRENT;
  h.e_version = EV_CURRENT;
  h.e_type = ET_DYN;
  h.e_machine = EM_X86_64;
  h.e_ehsize = sizeof(h);
  h.e_phoff = offsetof(TestVdso, segments);
  h.e_phentsize = sizeof(Elf64_Phdr);
  h.e_phnum = 2;
  auto &load = image.segments[0];
  load.p_type = PT_LOAD;
  load.p_flags = PF_R | PF_X;
  load.p_filesz = load.p_memsz = sizeof(image);
  auto &dynamic = image.segments[1];
  dynamic.p_type = PT_DYNAMIC;
  dynamic.p_offset = dynamic.p_vaddr = offsetof(TestVdso, dynamics);
  dynamic.p_filesz = dynamic.p_memsz = sizeof(image.dynamics);

  const Elf64_Dyn tables[] = {
      {DT_STRTAB, {offsetof(TestVdso, strings)}},
      {DT_STRSZ, {sizeof(image.strings)}},
      {DT_SYMTAB, {offsetof(TestVdso, symbol)}},
      {DT_SYMENT, {sizeof(image.symbol)}},
      {DT_HASH, {offsetof(TestVdso, hash)}},
      {DT_VERSYM, {offsetof(TestVdso, version)}},
      {DT_VERDEF, {offsetof(TestVdso, definition)}},
      {DT_VERDEFNUM, {1}},
      {DT_NULL, {0}},
  };
  for (unsigned i = 0; i < 9; ++i) image.dynamics[i] = tables[i];
  image.definition.vd_version = VER_DEF_CURRENT;
  image.definition.vd_ndx = 2;
  image.definition.vd_aux = offsetof(TestVdso, version_name) - offsetof(TestVdso, definition);
  image.symbol.st_name = sizeof("LINUX_2.6");
  image.symbol.st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
  image.symbol.st_shndx = 1;
  image.symbol.st_size = sizeof(image.code);
  image.symbol.st_value = offsetof(TestVdso, code);
  if (lang_runtime::vdso_clock_address(0) != 0 ||
      lang_runtime::vdso_clock_address(base) != base + offsetof(TestVdso, code))
    return 6;
  image.strings[sizeof("LINUX_2.6") - 2] = '7';
  if (lang_runtime::vdso_clock_address(base) != 0) return 7;
  image.strings[sizeof("LINUX_2.6") - 2] = '6';
  image.version = VER_NDX_GLOBAL;
  if (lang_runtime::vdso_clock_address(base) != 0) return 8;
  image.version = 2;
  image.dynamics[2].d_un.d_val = sizeof(image);
  if (lang_runtime::vdso_clock_address(base) != 0) return 9;
  image.dynamics[2] = tables[2];
  image.hash[1] = UINT32_MAX;
  if (lang_runtime::vdso_clock_address(base) != 0) return 10;
  image.hash[1] = 1;
  dynamic.p_offset = dynamic.p_vaddr = sizeof(image);
  if (lang_runtime::vdso_clock_address(base) != 0) return 11;
  dynamic.p_offset = dynamic.p_vaddr = offsetof(TestVdso, dynamics);
  h.e_phoff = sizeof(image);
  if (lang_runtime::vdso_clock_address(base) != 0) return 12;
  return 0;
}
#endif

int main() {
  unsigned char random[] = {0, 1, 2, 3, 4, 5, 6, 7, 8};
  auto address = reinterpret_cast<uintptr_t>(random + 1);
  uintptr_t empty[] = {0, 0, 0, 25, address, 0, 0};
  if (lang_runtime::startup_canary(empty) != UINT64_C(0x0807060504030201)) return 1;
  uintptr_t populated[] = {2, 1, 2, 0, 3, 4, 0, 6, 4096, 25, address, 0, 0};
  if (lang_runtime::startup_canary(populated) != UINT64_C(0x0807060504030201)) return 2;
  uintptr_t absent[] = {0, 0, 0, 0, 0};
  if (lang_runtime::startup_canary(absent) != 0) return 3;
  uintptr_t null_random[] = {0, 0, 0, 25, 0, 0, 0};
  if (lang_runtime::startup_canary(null_random) != 0) return 4;
  if (lang_runtime::startup_canary(nullptr) != 0) return 5;
#if defined(__x86_64__) && defined(__linux__)
  return vdso_test();
#else
  return 0;
#endif
}

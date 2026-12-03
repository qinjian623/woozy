#pragma once

#include <cstddef>
#include <cstdint>
#include <elf.h>

namespace lang_runtime {

// The only input is the kernel's AT_SYSINFO_EHDR mapping. Accept the
// conventional x86-64 layout with one readable and executable load segment
// based at offset zero. Unrecognized ELF layouts use the regular syscall.
struct VdsoImage {
  const unsigned char *base;
  uint64_t size;

  template <typename T>
  const T *at(uint64_t offset, uint64_t count = 1) const noexcept {
    if (offset > size || offset % alignof(T) || count > (size - offset) / sizeof(T))
      return nullptr;
    return reinterpret_cast<const T *>(base + offset);
  }
};

struct VdsoTables {
  uint64_t strings = 0, string_count = 0, symbols = 0, symbol_size = 0;
  uint64_t hash = 0, versions = 0, definitions = 0, definition_count = 0;
};

template <size_t N>
bool vdso_name(const char *strings, uint64_t size, uint64_t offset,
               const char (&expected)[N]) noexcept {
  if (offset > size || N > size - offset) return false;
  for (size_t i = 0; i < N; ++i)
    if (strings[offset + i] != expected[i]) return false;
  return true;
}

inline uint16_t vdso_clock_version(VdsoImage image, VdsoTables tables,
                                  const char *strings) noexcept {
  if (!tables.definitions) return 0;
  auto offset = tables.definitions;
  for (uint64_t i = 0; i < tables.definition_count; ++i) {
    const auto *definition = image.at<Elf64_Verdef>(offset);
    if (!definition || definition->vd_aux < sizeof(Elf64_Verdef) ||
        definition->vd_aux > image.size - offset)
      return 0;
    const auto *name = image.at<Elf64_Verdaux>(offset + definition->vd_aux);
    if (!name) return 0;
    if (definition->vd_version == VER_DEF_CURRENT && definition->vd_ndx > VER_NDX_GLOBAL &&
        vdso_name(strings, tables.string_count, name->vda_name, "LINUX_2.6"))
      return definition->vd_ndx;
    if (definition->vd_next < sizeof(Elf64_Verdef) ||
        definition->vd_next > image.size - offset)
      break;
    offset += definition->vd_next;
  }
  return 0;
}

inline uintptr_t vdso_clock_address(uintptr_t address) noexcept {
  constexpr uint64_t header_page_size = 4096;
  if (!address || address % header_page_size) return 0;
  const auto *base = reinterpret_cast<const unsigned char *>(address);
  const VdsoImage header_page{base, header_page_size};
  const auto *header = header_page.at<Elf64_Ehdr>(0);
  if (header->e_ident[EI_MAG0] != ELFMAG0 || header->e_ident[EI_MAG1] != ELFMAG1 ||
      header->e_ident[EI_MAG2] != ELFMAG2 || header->e_ident[EI_MAG3] != ELFMAG3 ||
      header->e_ident[EI_CLASS] != ELFCLASS64 ||
      header->e_ident[EI_DATA] != ELFDATA2LSB ||
      header->e_ident[EI_VERSION] != EV_CURRENT || header->e_version != EV_CURRENT ||
      header->e_ehsize != sizeof(Elf64_Ehdr) ||
      header->e_type != ET_DYN || header->e_machine != EM_X86_64 ||
      header->e_phentsize != sizeof(Elf64_Phdr))
    return 0;

  const auto *segments = header_page.at<Elf64_Phdr>(header->e_phoff, header->e_phnum);
  if (!segments || !header->e_phnum) return 0;
  const Elf64_Phdr *load = nullptr;
  const Elf64_Phdr *dynamic = nullptr;
  for (uint16_t i = 0; i < header->e_phnum; ++i) {
    const auto &segment = segments[i];
    if (segment.p_type == PT_LOAD && segment.p_vaddr == 0 && segment.p_offset == 0 &&
        (segment.p_flags & (PF_R | PF_X)) == (PF_R | PF_X))
      load = &segment;
    if (segment.p_type == PT_DYNAMIC) dynamic = &segment;
  }
  if (!load || !dynamic || load->p_filesz > load->p_memsz ||
      load->p_filesz > UINTPTR_MAX - address || load->p_filesz < sizeof(Elf64_Ehdr))
    return 0;

  const VdsoImage image{base, load->p_filesz};
  if (!image.at<Elf64_Phdr>(header->e_phoff, header->e_phnum) ||
      dynamic->p_vaddr != dynamic->p_offset ||
      dynamic->p_filesz > dynamic->p_memsz || dynamic->p_filesz % sizeof(Elf64_Dyn))
    return 0;
  const auto dynamic_count = dynamic->p_filesz / sizeof(Elf64_Dyn);
  const auto *entries = image.at<Elf64_Dyn>(dynamic->p_vaddr, dynamic_count);
  if (!entries) return 0;
  VdsoTables tables;
  uint64_t i = 0;
  for (; i < dynamic_count && entries[i].d_tag != DT_NULL; ++i) {
    const auto value = entries[i].d_un.d_val;
    switch (entries[i].d_tag) {
    case DT_STRTAB: tables.strings = value; break;
    case DT_STRSZ: tables.string_count = value; break;
    case DT_SYMTAB: tables.symbols = value; break;
    case DT_SYMENT: tables.symbol_size = value; break;
    case DT_HASH: tables.hash = value; break;
    case DT_VERSYM: tables.versions = value; break;
    case DT_VERDEF: tables.definitions = value; break;
    case DT_VERDEFNUM: tables.definition_count = value; break;
    }
  }
  if (i == dynamic_count || !tables.hash || !tables.strings || !tables.symbols ||
      !tables.versions || tables.symbol_size != sizeof(Elf64_Sym))
    return 0;

  const auto *hash = image.at<Elf64_Word>(tables.hash, 2);
  if (!hash || !image.at<Elf64_Word>(tables.hash, uint64_t{2} + hash[0] + hash[1])) return 0;
  const auto symbol_count = hash[1];
  const auto *symbols = image.at<Elf64_Sym>(tables.symbols, symbol_count);
  const auto *versions = image.at<Elf64_Half>(tables.versions, symbol_count);
  const auto *strings = image.at<char>(tables.strings, tables.string_count);
  if (!symbols || !versions || !strings) return 0;
  const auto wanted = vdso_clock_version(image, tables, strings);
  if (!wanted) return 0;
  for (uint32_t n = 0; n < symbol_count; ++n) {
    const auto &symbol = symbols[n];
    const auto binding = ELF64_ST_BIND(symbol.st_info);
    const auto visibility = ELF64_ST_VISIBILITY(symbol.st_other);
    if (symbol.st_shndx == SHN_UNDEF || symbol.st_shndx >= SHN_LORESERVE ||
        ELF64_ST_TYPE(symbol.st_info) != STT_FUNC ||
        (binding != STB_GLOBAL && binding != STB_WEAK) ||
        (visibility != STV_DEFAULT && visibility != STV_PROTECTED) ||
        (versions[n] & 0x7fff) != wanted ||
        !vdso_name(strings, tables.string_count, symbol.st_name, "__vdso_clock_gettime"))
      continue;
    if (symbol.st_value && symbol.st_size && image.at<unsigned char>(symbol.st_value, symbol.st_size))
      return address + symbol.st_value;
  }
  return 0;
}

} // namespace lang_runtime

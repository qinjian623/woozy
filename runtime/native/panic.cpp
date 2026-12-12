#include <bit>
#include <cstddef>
#include <cstdint>
#include "alloc.hpp"
#include "gc_program.hpp"
#include "text.hpp"
#include "vec.hpp"
#include "weak.hpp"

#if defined(__APPLE__) && defined(__aarch64__)
#include <cerrno>
#include <unistd.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>

static inline long sys_write(int fd, const void *buf, size_t count) noexcept {
  const auto result = write(fd, buf, count);
  return result < 0 ? -errno : result;
}

[[noreturn]] static inline void sys_exit(int code) noexcept { _exit(code); }

#elif defined(__x86_64__) && defined(__linux__)

static inline long sys_write(int fd, const void *buf, size_t count) noexcept {
  long ret;
  __asm__ volatile (
    "syscall"
    : "=a"(ret)
    : "a"(1), "D"(fd), "S"(buf), "d"(count)
    : "rcx", "r11", "memory"
  );
  return ret;
}

[[noreturn]] static inline void sys_exit(int code) noexcept {
  __asm__ volatile (
    "movl $231, %%eax\n\t"
    "syscall\n\t"
    "movl $60, %%eax\n\t"
    "syscall\n\t"
    "hlt"
    :
    : "D"(code)
    : "memory"
  );
  __builtin_unreachable();
}

#endif

#if defined(__APPLE__) && defined(__aarch64__)
// Darwin always starts through libSystem, without the Linux start object.
extern char **environ;
#elif defined(__x86_64__) && defined(__linux__)
// Set by runtime/native/start.cpp from the initial Linux stack. The weak
// declaration keeps this translation unit linkable on its own; in that case
// the address is null and the /proc fallback below is used.
extern "C" const char *const *lang_native_startup_envp __attribute__((weak));
#endif

namespace {

constexpr size_t kMaxBacktraceFrames = 32;
constexpr uintptr_t kMaxFrameStep = 1024 * 1024;        // 1 MiB per frame
constexpr uintptr_t kMaxFrameSpan = 8 * 1024 * 1024;    // 8 MiB in total
constexpr uintptr_t kPageSize = 4096;
constexpr size_t kBacktraceBufferSize = 512;
constexpr size_t kEnvironBufferSize = 512;
constexpr size_t kScanChunkSize = 512;
constexpr size_t kMaxEnvironScanBytes = 1024 * 1024;
constexpr char kBacktraceVariable[] = "WOOZY_BACKTRACE";
constexpr size_t kBacktraceVariableLength = sizeof(kBacktraceVariable) - 1;
constexpr size_t kBacktracePrefixLength = kBacktraceVariableLength + 1; // plus '='
constexpr char kHexDigits[] = "0123456789abcdef";

// Raw Linux x86_64 syscalls used by the freestanding environment lookup and by
// the frame-pointer memory check. Numbers are architecture constants rather
// than a kernel header dependency so this file still builds on macOS.
#if defined(__x86_64__) && defined(__linux__)
constexpr long kSysRead = 0;
constexpr long kSysWrite = 1;
constexpr long kSysClose = 3;
constexpr long kSysMincore = 27;
constexpr long kSysOpenAt = 257;
constexpr long kSysPipe2 = 293;
constexpr long kAtFdCwd = -100;
constexpr long kOpenReadOnly = 0;
constexpr long kOpenCloexec = 02000000;
constexpr long kOpenNonblock = 04000;

[[gnu::no_stack_protector]]
static inline long raw_syscall6(long number, long arg1, long arg2, long arg3,
                                long arg4, long arg5, long arg6) noexcept {
  register long r10 __asm__("r10") = arg4;
  register long r8 __asm__("r8") = arg5;
  register long r9 __asm__("r9") = arg6;
  long result;
  __asm__ volatile("syscall"
                   : "=a"(result)
                   : "a"(number), "D"(arg1), "S"(arg2), "d"(arg3),
                     "r"(r10), "r"(r8), "r"(r9)
                   : "rcx", "r11", "memory", "cc");
  return result;
}
#endif

// Copies bytes from an untrusted address without ever faulting the process.
// Linux uses a private non-blocking pipe: the kernel's copy_from_user returns
// -EFAULT for unmapped and PROT_NONE pages instead of raising SIGSEGV. macOS
// uses vm_read_overwrite, which is likewise non-faulting. Callers must treat a
// failed read as an immediate stop.
struct SafeReader {
#if defined(__x86_64__) && defined(__linux__)
  int read_fd = -1;
  int write_fd = -1;
#else
  bool available = false;
#endif
};

#if defined(__x86_64__) && defined(__linux__)
[[gnu::no_stack_protector]]
static bool open_safe_reader(SafeReader &reader) noexcept {
  int descriptors[2] = {-1, -1};
  const long result = raw_syscall6(kSysPipe2,
                                   reinterpret_cast<long>(descriptors),
                                   kOpenCloexec | kOpenNonblock, 0, 0, 0, 0);
  if (result != 0) return false;
  reader.read_fd = descriptors[0];
  reader.write_fd = descriptors[1];
  return true;
}

[[gnu::no_stack_protector]]
static void close_safe_reader(SafeReader &reader) noexcept {
  if (reader.read_fd >= 0)
    raw_syscall6(kSysClose, reader.read_fd, 0, 0, 0, 0, 0);
  if (reader.write_fd >= 0)
    raw_syscall6(kSysClose, reader.write_fd, 0, 0, 0, 0, 0);
  reader.read_fd = -1;
  reader.write_fd = -1;
}

// At most kScanChunkSize bytes are requested per call, so a pipe write is
// atomic and never blocks on the non-blocking descriptor.
[[gnu::no_stack_protector]]
static bool safe_read(SafeReader &reader, uintptr_t source, void *destination,
                      size_t length) noexcept {
  if (reader.read_fd < 0 || reader.write_fd < 0) return false;
  size_t written = 0;
  while (written < length) {
    const long count = raw_syscall6(
        kSysWrite, reader.write_fd,
        static_cast<long>(source + written),
        static_cast<long>(length - written), 0, 0, 0);
    if (count == -4) continue; // raw -EINTR
    if (count <= 0) return false;
    written += static_cast<size_t>(count);
  }
  size_t received = 0;
  while (received < length) {
    const long count = raw_syscall6(
        kSysRead, reader.read_fd,
        reinterpret_cast<long>(static_cast<char *>(destination) + received),
        static_cast<long>(length - received), 0, 0, 0);
    if (count == -4) continue; // raw -EINTR
    if (count <= 0) return false;
    received += static_cast<size_t>(count);
  }
  return true;
}
#elif defined(__APPLE__) && defined(__aarch64__)
[[gnu::no_stack_protector]]
static bool open_safe_reader(SafeReader &reader) noexcept {
  reader.available = true;
  return true;
}

[[gnu::no_stack_protector]]
static void close_safe_reader(SafeReader &reader) noexcept {
  reader.available = false;
}

[[gnu::no_stack_protector]]
static bool safe_read(SafeReader &reader, uintptr_t source, void *destination,
                      size_t length) noexcept {
  if (!reader.available) return false;
  vm_size_t copied = static_cast<vm_size_t>(length);
  const kern_return_t status = vm_read_overwrite(
      mach_task_self(), static_cast<vm_address_t>(source),
      static_cast<vm_size_t>(length), static_cast<vm_address_t>(
          reinterpret_cast<uintptr_t>(destination)), &copied);
  return status == KERN_SUCCESS && copied == length;
}
#else
[[gnu::no_stack_protector]]
static bool open_safe_reader(SafeReader &) noexcept { return false; }
[[gnu::no_stack_protector]]
static void close_safe_reader(SafeReader &) noexcept {}
[[gnu::no_stack_protector]]
static bool safe_read(SafeReader &, uintptr_t, void *, size_t) noexcept {
  return false;
}
#endif

// A non-empty value other than "0" opts in. Everything else keeps the exact
// historical panic record, byte for byte.
[[gnu::no_stack_protector]]
static inline bool value_enables_backtrace(const char *value) noexcept {
  if (value == nullptr || value[0] == '\0') return false;
  return value[0] != '0' || value[1] != '\0';
}

[[gnu::no_stack_protector]]
static bool lookup_in_envp(const char *const *envp) noexcept {
  if (envp == nullptr) return false;
  for (const char *const *entry = envp; *entry != nullptr; ++entry) {
    const char *text = *entry;
    size_t index = 0;
    while (index < kBacktraceVariableLength &&
           text[index] == kBacktraceVariable[index])
      ++index;
    if (index != kBacktraceVariableLength) continue;
    if (text[index] != '=') continue;
    return value_enables_backtrace(text + index + 1);
  }
  return false;
}

// Trace bytes are buffered on the stack; flushing uses only the raw write
// syscall. No heap allocation and no libc formatting is involved.
struct TraceWriter {
  char buffer[kBacktraceBufferSize];
  size_t used = 0;

  [[gnu::no_stack_protector]]
  void text(const char *bytes, size_t count) noexcept {
    while (count != 0) {
      if (used == sizeof(buffer)) flush();
      size_t room = sizeof(buffer) - used;
      size_t take = count < room ? count : room;
      for (size_t i = 0; i < take; ++i) buffer[used + i] = bytes[i];
      used += take;
      bytes += take;
      count -= take;
    }
  }

  [[gnu::no_stack_protector]]
  void decimal(uint64_t value) noexcept {
    char digits[20];
    size_t length = 0;
    do {
      digits[length++] = static_cast<char>('0' + value % 10);
      value /= 10;
    } while (value != 0);
    while (length != 0) {
      const char digit = digits[--length];
      text(&digit, 1);
    }
  }

  [[gnu::no_stack_protector]]
  void hex(uintptr_t value) noexcept {
    char digits[16];
    for (size_t i = 0; i < sizeof(digits); ++i) {
      digits[sizeof(digits) - 1 - i] =
          kHexDigits[static_cast<size_t>(value & 0xf)];
      value >>= 4;
    }
    text(digits, sizeof(digits));
  }

  [[gnu::no_stack_protector]]
  void flush() noexcept {
    size_t offset = 0;
    while (offset < used) {
      const long written = sys_write(2, buffer + offset, used - offset);
      if (written == -4) continue; // raw -EINTR
      if (written <= 0) break;
      offset += static_cast<size_t>(written);
    }
    used = 0;
  }
};

[[gnu::no_stack_protector]]
static void emit_frame(TraceWriter &out, size_t index, uintptr_t pc) noexcept {
  out.text("  #", 3);
  out.decimal(index);
  out.text(" 0x", 3);
  out.hex(pc);
  out.text("\n", 1);
}

// mincore returns 0 only for pages mapped into the process address space and
// -ENOMEM for holes, so it never dereferences the candidate frame pointer.
#if defined(__x86_64__) && defined(__linux__)
[[gnu::no_stack_protector]]
static bool page_mapped(uintptr_t address) noexcept {
  const uintptr_t page = address & ~(kPageSize - 1);
  unsigned char residency = 0;
  const long result = raw_syscall6(
      kSysMincore, static_cast<long>(page), static_cast<long>(kPageSize),
      reinterpret_cast<long>(&residency), 0, 0, 0);
  return result == 0;
}
#endif

[[gnu::no_stack_protector]]
static bool frame_step_valid(uintptr_t current, uintptr_t origin,
                             uintptr_t next) noexcept {
  if (next == 0) return false;
  if ((next & (sizeof(uintptr_t) - 1)) != 0) return false;
  if (next <= current) return false;
  if (next - current > kMaxFrameStep) return false;
  if (next - origin > kMaxFrameSpan) return false;
  return true;
}

#if defined(__x86_64__) && defined(__linux__)
// Incremental scanner for NUL-delimited KEY=VALUE environment entries. The
// /proc reader and the test hook share exactly this state machine.
struct EnvironScanner {
  bool at_entry_start = true;
  bool candidate = false;
  bool decided = false;
  bool enabled = false;
  size_t position = 0;
  size_t value_length = 0;
  char first_value = 0;

  [[gnu::no_stack_protector]]
  void feed(char byte) noexcept {
    if (decided) return;
    if (at_entry_start) {
      at_entry_start = false;
      candidate = true;
      position = 0;
      value_length = 0;
      first_value = 0;
    }
    if (byte == '\0') {
      // A match requires the complete "WOOZY_BACKTRACE=" prefix. A partial
      // prefix such as "W" or "WOOZY_BACKTRACE" (without '=') must not stop
      // the scan, because a real entry can still follow it.
      if (candidate && position >= kBacktracePrefixLength) {
        enabled = position > kBacktracePrefixLength &&
                  value_length != 0 &&
                  !(value_length == 1 && first_value == '0');
        decided = true;
        return;
      }
      at_entry_start = true;
      candidate = false;
      position = 0;
      value_length = 0;
      first_value = 0;
      return;
    }
    if (candidate) {
      if (position < kBacktraceVariableLength) {
        if (byte != kBacktraceVariable[position]) candidate = false;
      } else if (position == kBacktraceVariableLength) {
        if (byte != '=') candidate = false;
      } else {
        if (value_length == 0) first_value = byte;
        if (value_length < 2) ++value_length;
      }
    }
    ++position;
  }
};

// Reads /proc/self/environ without libc. The scanner is incremental so an
// entry that crosses a read boundary is still matched.
[[gnu::no_stack_protector]]
static bool lookup_in_proc_environ() noexcept {
  constexpr char kPath[] = "/proc/self/environ";
  const long fd = raw_syscall6(kSysOpenAt, kAtFdCwd,
                               reinterpret_cast<long>(kPath),
                               kOpenReadOnly | kOpenCloexec, 0, 0, 0);
  if (fd < 0) return false;

  char chunk[kEnvironBufferSize];
  EnvironScanner scanner;
  size_t scanned = 0;
  while (!scanner.decided && scanned < kMaxEnvironScanBytes) {
    const long count = raw_syscall6(kSysRead, fd,
                                    reinterpret_cast<long>(chunk),
                                    kEnvironBufferSize, 0, 0, 0);
    if (count == -4) continue; // raw -EINTR
    if (count <= 0) break;
    scanned += static_cast<size_t>(count);
    for (long i = 0; i < count && !scanner.decided; ++i)
      scanner.feed(chunk[i]);
  }

  raw_syscall6(kSysClose, fd, 0, 0, 0, 0, 0);
  return scanner.enabled;
}
#endif

// Mapping table from /proc/self/maps. Permission bits let the panic path
// reject PROT_NONE guard pages (mincore reports them as mapped) in addition to
// unmapped holes. The stack scan below is only needed because the stage-0
// native emitter omits frame pointers at both --opt 0 and --opt 2.
struct MappingRange {
  uintptr_t begin;
  uintptr_t end;
  bool readable;
  bool executable;
};

struct MappingTable {
  const MappingRange *ranges;
  size_t count;
};

constexpr size_t kMaxMappingRanges = 64;
constexpr size_t kMapsLineSize = 256;
constexpr size_t kMapsChunkSize = 512;

#if defined(__x86_64__) && defined(__linux__)
// Parses one "start-end perms ..." line prefix into a mapping range.
[[gnu::no_stack_protector]]
static bool parse_maps_line(const char *line, size_t length,
                            MappingRange &range) noexcept {
  size_t pos = 0;
  auto parse_hex = [&](uintptr_t &value) {
    size_t digits = 0;
    value = 0;
    while (pos < length) {
      const char byte = line[pos];
      uintptr_t digit;
      if (byte >= '0' && byte <= '9')
        digit = static_cast<uintptr_t>(byte - '0');
      else if (byte >= 'a' && byte <= 'f')
        digit = static_cast<uintptr_t>(byte - 'a' + 10);
      else if (byte >= 'A' && byte <= 'F')
        digit = static_cast<uintptr_t>(byte - 'A' + 10);
      else
        break;
      if (value > (UINTPTR_MAX - digit) / 16) return false;
      value = value * 16 + digit;
      ++pos;
      ++digits;
    }
    return digits != 0;
  };

  uintptr_t begin = 0;
  uintptr_t end = 0;
  if (!parse_hex(begin)) return false;
  if (pos >= length || line[pos] != '-') return false;
  ++pos;
  if (!parse_hex(end)) return false;
  while (pos < length && line[pos] == ' ') ++pos;
  if (pos + 4 > length) return false;
  const bool readable = line[pos] == 'r';
  const bool executable = line[pos + 2] == 'x';
  if (!readable && !executable) return false;
  if (begin == 0 || end <= begin) return false;
  range.begin = begin;
  range.end = end;
  range.readable = readable;
  range.executable = executable;
  return true;
}

[[gnu::no_stack_protector]]
static bool load_mapping_ranges(MappingRange *ranges, size_t capacity,
                                size_t &count) noexcept {
  constexpr char kPath[] = "/proc/self/maps";
  const long fd = raw_syscall6(kSysOpenAt, kAtFdCwd,
                               reinterpret_cast<long>(kPath),
                               kOpenReadOnly | kOpenCloexec, 0, 0, 0);
  if (fd < 0) return false;

  char chunk[kMapsChunkSize];
  char line[kMapsLineSize];
  size_t line_length = 0;
  bool line_overflow = false;
  count = 0;
  for (;;) {
    const long bytes = raw_syscall6(kSysRead, fd,
                                    reinterpret_cast<long>(chunk),
                                    kMapsChunkSize, 0, 0, 0);
    if (bytes == -4) continue; // raw -EINTR
    if (bytes <= 0) break;
    for (long i = 0; i < bytes; ++i) {
      const char byte = chunk[i];
      if (byte != '\n') {
        if (line_length < sizeof(line))
          line[line_length++] = byte;
        else
          line_overflow = true;
        continue;
      }
      if (!line_overflow && line_length != 0 && count < capacity) {
        MappingRange range;
        if (parse_maps_line(line, line_length, range)) ranges[count++] = range;
      }
      line_length = 0;
      line_overflow = false;
    }
  }

  raw_syscall6(kSysClose, fd, 0, 0, 0, 0, 0);
  return count != 0;
}

[[gnu::no_stack_protector]]
static bool mapping_readable(uintptr_t address, MappingTable table) noexcept {
  for (size_t i = 0; i < table.count; ++i)
    if (address >= table.ranges[i].begin && address < table.ranges[i].end)
      return table.ranges[i].readable;
  return false;
}

[[gnu::no_stack_protector]]
static bool mapping_executable(uintptr_t address, MappingTable table) noexcept {
  for (size_t i = 0; i < table.count; ++i)
    if (address >= table.ranges[i].begin && address < table.ranges[i].end)
      return table.ranges[i].readable && table.ranges[i].executable;
  return false;
}

[[gnu::no_stack_protector]]
static bool page_readable(uintptr_t page, MappingTable table) noexcept {
  // Fail closed: mincore reports PROT_NONE pages as mapped, so it can never
  // authorize a dereference on its own. Without the maps snapshot no
  // untrusted pointer is read and only frame #0 is emitted.
  if (table.count == 0) return false;
  if (!page_mapped(page)) return false;
  return mapping_readable(page, table);
}
#endif

[[gnu::no_stack_protector]]
static bool frame_readable(uintptr_t frame, MappingTable table) noexcept {
  if (frame == 0) return false;
  if (frame > UINTPTR_MAX - 2 * sizeof(uintptr_t)) return false;
#if defined(__x86_64__) && defined(__linux__)
  if (!page_readable(frame & ~(kPageSize - 1), table)) return false;
  const uintptr_t last = frame + 2 * sizeof(uintptr_t) - 1;
  const uintptr_t last_page = last & ~(kPageSize - 1);
  if (last_page != (frame & ~(kPageSize - 1)))
    return page_readable(last_page, table);
  return true;
#elif defined(__APPLE__) && defined(__aarch64__)
  (void)table;
  // vm_read_overwrite is non-faulting even for unmapped or PROT_NONE pages.
  SafeReader reader;
  if (!open_safe_reader(reader)) return false;
  uintptr_t words[2];
  const bool readable = safe_read(reader, frame, words, sizeof(words));
  close_safe_reader(reader);
  return readable;
#else
  (void)table;
  return false;
#endif
}

// Loads the two words of a candidate frame through the non-faulting reader.
// Nothing in the panic handler directly dereferences an untrusted pointer.
[[gnu::no_stack_protector]]
static bool read_frame_words(uintptr_t frame, uintptr_t &next,
                             uintptr_t &saved, SafeReader &reader) noexcept {
  uintptr_t words[2];
  if (!safe_read(reader, frame, words, sizeof(words))) return false;
  next = words[0];
  saved = words[1];
  return true;
}

#if defined(__x86_64__) && defined(__linux__)
[[gnu::no_stack_protector]]
static bool plausible_return_address(uintptr_t value, MappingTable table,
                                     SafeReader &reader) noexcept {
  if (value < 5 || !mapping_executable(value, table)) return false;
  const uintptr_t call_site = value - 5;
  // The call and the return address belong to the same executable mapping;
  // this rejects data words such as AT_SYSINFO_EHDR (the vDSO base) whose
  // preceding bytes live in a read-only mapping.
  if (!mapping_executable(call_site, table)) return false;
  if (!page_mapped(call_site)) return false;
  // A direct x86 call (E8 rel32) is the only shape emitted for the nested
  // Woozy calls this fallback is meant to recover. Even this opcode byte is
  // copied through the non-faulting reader.
  unsigned char opcode = 0;
  if (!safe_read(reader, call_site, &opcode, sizeof(opcode))) return false;
  return opcode == 0xe8;
}

[[gnu::no_stack_protector]]
static void emit_stack_scan(TraceWriter &out, uintptr_t origin,
                            size_t &emitted, MappingTable table,
                            SafeReader &reader) noexcept {
  if (table.count == 0) return;

  // origin points at panic's saved RBP; the caller's return address is at
  // origin + 8 and is already frame #0. Start above it.
  uintptr_t address = origin + 2 * sizeof(uintptr_t);
  if (address < origin) return;
  const uintptr_t limit = address + kMaxFrameSpan;
  if (limit < address) return;

  // Stack words are copied out through the non-faulting reader in 512-byte
  // chunks, so even a PROT_NONE page inside the scanned span cannot fault.
  alignas(uintptr_t) char chunk[kScanChunkSize];
  while (address < limit && emitted < kMaxBacktraceFrames) {
    const uintptr_t page = address & ~(kPageSize - 1);
    if (!page_readable(page, table)) break; // stack guard / end of stack
    const uintptr_t page_end = page + kPageSize;
    const uintptr_t stop = page_end < limit ? page_end : limit;
    while (address + sizeof(uintptr_t) <= stop &&
           emitted < kMaxBacktraceFrames) {
      size_t take = static_cast<size_t>(stop - address);
      if (take > sizeof(chunk)) take = sizeof(chunk);
      if (!safe_read(reader, address, chunk, take)) return;
      for (size_t offset = 0; offset + sizeof(uintptr_t) <= take;
           offset += sizeof(uintptr_t)) {
        const uintptr_t value =
            *reinterpret_cast<const uintptr_t *>(chunk + offset);
        if (!plausible_return_address(value, table, reader)) continue;
        emit_frame(out, emitted++, value);
        if (emitted >= kMaxBacktraceFrames) break;
      }
      address += take;
    }
    address = stop;
  }
}
#endif

[[gnu::no_stack_protector]]
static bool backtrace_requested() noexcept {
#if defined(__x86_64__) && defined(__linux__)
  if (&lang_native_startup_envp != nullptr) {
    const char *const *envp = lang_native_startup_envp;
    if (envp != nullptr) return lookup_in_envp(envp);
  }
  return lookup_in_proc_environ();
#elif defined(__APPLE__) && defined(__aarch64__)
  return lookup_in_envp(reinterpret_cast<const char *const *>(environ));
#else
  return false;
#endif
}

[[gnu::no_stack_protector]]
static void emit_backtrace() noexcept {
  TraceWriter out;
  constexpr char kHeader[] = "LANG_NATIVE_BACKTRACE:v1:\n";
  out.text(kHeader, sizeof(kHeader) - 1);

  size_t emitted = 0;
  const uintptr_t first =
      reinterpret_cast<uintptr_t>(__builtin_return_address(0));
  if (first != 0 && emitted < kMaxBacktraceFrames)
    emit_frame(out, emitted++, first);

  // One maps snapshot drives both the frame-chain protection check and the
  // stack-scan fallback. A missing /proc/self/maps fails closed: only frame
  // #0 is printed and no untrusted pointer is dereferenced.
  MappingTable table{nullptr, 0};
#if defined(__x86_64__) && defined(__linux__)
  MappingRange ranges[kMaxMappingRanges];
  size_t range_count = 0;
  load_mapping_ranges(ranges, kMaxMappingRanges, range_count);
  table.ranges = ranges;
  table.count = range_count;
#endif

  SafeReader reader;
  open_safe_reader(reader);

  // Our own frame's saved PC is `first`, so walking starts at its saved frame
  // pointer. Every word is copied through the non-faulting reader.
  const uintptr_t origin =
      reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
  uintptr_t walker = 0;
  if (origin != 0 && frame_readable(origin, table)) {
    uintptr_t next = 0;
    uintptr_t saved = 0;
    if (read_frame_words(origin, next, saved, reader) &&
        frame_step_valid(origin, origin, next))
      walker = next;
  }
  while (walker != 0 && emitted < kMaxBacktraceFrames) {
    if (!frame_readable(walker, table)) break;
    uintptr_t next = 0;
    uintptr_t saved = 0;
    if (!read_frame_words(walker, next, saved, reader)) break;
    if (saved == 0) break;
    emit_frame(out, emitted++, saved);
    if (next == 0) break;
    if (!frame_step_valid(walker, origin, next)) break;
    walker = next;
  }
#if defined(__x86_64__) && defined(__linux__)
  // Only when the frame chain could not describe the caller's callers.
  if (emitted < 2 && origin != 0 && frame_readable(origin, table))
    emit_stack_scan(out, origin, emitted, table, reader);
#endif
  close_safe_reader(reader);
  out.flush();
}

} // namespace

// Test-only probes: never compiled into the runtime archives.
#if defined(LANG_NATIVE_PANIC_TESTING)
extern "C" int lang_native_backtrace_frame_readable_for_test(
    uintptr_t address) noexcept {
  MappingTable table{nullptr, 0};
#if defined(__x86_64__) && defined(__linux__)
  MappingRange ranges[kMaxMappingRanges];
  size_t range_count = 0;
  load_mapping_ranges(ranges, kMaxMappingRanges, range_count);
  table.ranges = ranges;
  table.count = range_count;
#endif
  return frame_readable(address, table) ? 1 : 0;
}

#if defined(__x86_64__) && defined(__linux__)
extern "C" int lang_native_backtrace_page_readable_for_test(
    uintptr_t address) noexcept {
  MappingTable table{nullptr, 0};
  MappingRange ranges[kMaxMappingRanges];
  size_t range_count = 0;
  load_mapping_ranges(ranges, kMaxMappingRanges, range_count);
  table.ranges = ranges;
  table.count = range_count;
  return page_readable(address & ~(kPageSize - 1), table) ? 1 : 0;
}

extern "C" int lang_native_backtrace_safe_read_for_test(
    uintptr_t address, void *destination, size_t length) noexcept {
  SafeReader reader;
  if (!open_safe_reader(reader)) return 0;
  const bool readable = safe_read(reader, address, destination, length);
  close_safe_reader(reader);
  return readable ? 1 : 0;
}

extern "C" int lang_native_backtrace_scan_environ_for_test(
    const char *data, size_t size, size_t chunk) noexcept {
  EnvironScanner scanner;
  if (chunk == 0) chunk = size == 0 ? 1 : size;
  for (size_t offset = 0; offset < size && !scanner.decided;) {
    size_t take = size - offset;
    if (take > chunk) take = chunk;
    for (size_t i = 0; i < take && !scanner.decided; ++i)
      scanner.feed(data[offset + i]);
    offset += take;
  }
  return scanner.enabled ? 1 : 0;
}
#endif
#endif

// lang-native-scalars/1. This is a terminal Panic, not a typed language error.
// The record is also the runner's evidence; exit 101 alone is never sufficient.
extern "C" [[noreturn]] void lang_native_panic_v1(uint32_t cause,
                                                  uint64_t snapshot,
                                                  uint64_t begin,
                                                  uint64_t end) noexcept {
  char record[192];
  const char *name = cause == 1   ? "division-by-zero"
                     : cause == 2 ? "invalid-shift"
                     : cause == 3 ? "integer-conversion"
                     : cause == 4 ? "vec-index"
                     : cause == 5 ? "allocation-failed"
                     : cause == 6 ? "allocation-size-overflow"
                     : cause == 7 ? "reference-count-overflow"
                     : cause == 8 ? "active-iteration"
                     : cause == 9 ? "vec-slice"
                     : cause == 10 ? "runtime-handle-misuse"
                     : cause == 11 ? "async-descriptor-registration"
                     : cause == 12 ? "async-event-queue"
                                  : "invalid-cause";

  size_t len = 0;
  auto append = [&](const char *s) {
    while (*s && len < sizeof(record) - 1)
      record[len++] = *s++;
  };
  auto append_u64 = [&](uint64_t val) {
    char temp[24];
    size_t tlen = 0;
    if (val == 0) {
      temp[tlen++] = '0';
    } else {
      while (val > 0) {
        temp[tlen++] = static_cast<char>('0' + (val % 10));
        val /= 10;
      }
    }
    while (tlen > 0 && len < sizeof(record) - 1)
      record[len++] = temp[--tlen];
  };

  append("LANG_NATIVE_PANIC:v1:");
  append(name);
  append(":");
  append_u64(snapshot);
  append(":");
  append_u64(begin);
  append(":");
  append_u64(end);
  append("\n");

  size_t offset = 0;
  while (offset < len) {
    long n = sys_write(2, record + offset, len - offset);
    if (n == -4) // raw -EINTR
      continue;
    if (n <= 0)
      break;
    offset += static_cast<size_t>(n);
  }
  if (backtrace_requested()) emit_backtrace();
  sys_exit(101);
}

// Separate ordinary typed-error entry diagnostic; no panic or unwinding.
extern "C" void lang_native_typed_error_v1(const char *key,
                                           uint64_t size) noexcept {
  auto write_all = [](const char *bytes, size_t count) {
    while (count) {
      long n = sys_write(2, bytes, count);
      if (n == -4) // raw -EINTR
        continue;
      if (n <= 0)
        break;
      bytes += static_cast<size_t>(n);
      count -= static_cast<size_t>(n);
    }
  };
  constexpr char prefix[] = "LANG_TYPED_ERROR: ";
  write_all(prefix, sizeof(prefix) - 1);
  write_all(key, static_cast<size_t>(size));
  write_all("\n", 1);
}


// Focused runtime modules kept in one freestanding TU so standalone test
// harnesses compiling runtime/native/panic.cpp directly keep working.
#include "vec_core.inc"
#include "trait_box.inc"
#include "vec_text_ops.inc"

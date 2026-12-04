#include "dns.hpp"
#include "os.hpp"

namespace {
constexpr int32_t hosts_fd = 2100;
constexpr int32_t config_fd = 2101;
enum class Mode { search, local, missing, open_error, read_error, close_error, empty, limit, memory, empty_memory, query_memory };

Mode mode;
const char *bytes;
uint64_t offset;
bool retry_read;
bool cut;
uint64_t opens;
uint64_t closes;
uint64_t plan_allocations;
const void *raw_plan;

bool equal(const uint8_t *data, uint64_t length, const char *word) noexcept {
  if (!data) return false;
  uint64_t i = 0;
  for (; i < length && word[i]; ++i)
    if (data[i] != static_cast<uint8_t>(word[i])) return false;
  return i == length && word[i] == '\0';
}

uint64_t size(const char *word) noexcept {
  uint64_t n = 0;
  while (word[n] != '\0') ++n;
  return n;
}

void emit(const char *text, uint64_t length) noexcept {
  int64_t written;
  asm volatile("syscall" : "=a"(written)
               : "0"(1L), "D"(2L), "S"(text), "d"(length) : "rcx", "r11", "memory");
}

Mode scenario(const LangText &name) noexcept {
  if (equal(name.data,name.bytes,"local.test")) return Mode::local;
  if (equal(name.data,name.bytes,"missing.test")) return Mode::missing;
  if (equal(name.data,name.bytes,"open-error.test")) return Mode::open_error;
  if (equal(name.data,name.bytes,"read-error.test")) return Mode::read_error;
  if (equal(name.data,name.bytes,"close-error.test")) return Mode::close_error;
  if (equal(name.data,name.bytes,"empty.test")) return Mode::empty;
  if (equal(name.data,name.bytes,"limit.test")) return Mode::limit;
  if (equal(name.data,name.bytes,"memory.test")) return Mode::memory;
  if (equal(name.data,name.bytes,"query-memory.test")) return Mode::query_memory;
  if (equal(name.data,name.bytes,"empty-memory.test")) return Mode::empty_memory;
  return Mode::search;
}
}

#ifdef STRONG_OBSERVER
extern "C" void lang_vec_observe_v1(uint32_t,const void*,uint64_t) {}
#endif

extern "C" int64_t __real_lang_net_prepare_resolver_v2(
    const LangText *, uint16_t, int32_t, LangDnsResolverPlan *) noexcept;
extern "C" int64_t __wrap_lang_net_prepare_resolver_v2(
    const LangText *host, uint16_t port, int32_t family, LangDnsResolverPlan *out) noexcept {
  mode = scenario(*host);
  opens = closes = plan_allocations = 0;
  raw_plan = nullptr;
  const int64_t status = __real_lang_net_prepare_resolver_v2(host,port,family,out);
  if (opens > 9 || closes > 9) return -5;
  if (status == 0 && out->raw_config) raw_plan = out->data;
  const char plan[] = {'p', status < 0 ? 'e' : out->raw_config ? 'r' : 'l',
                      char('0'+opens), char('0'+closes), '\n'};
  emit(plan,sizeof(plan));
  return status;
}

extern "C" int64_t __real_lang_os_open_v1(const char*,uint64_t,int32_t,uint32_t) noexcept;
extern "C" int64_t __wrap_lang_os_open_v1(const char*path,uint64_t length,
                                        int32_t flags,uint32_t permission) noexcept {
  if (equal(reinterpret_cast<const uint8_t*>(path),length,"/etc/hosts")) {
    if (mode != Mode::local) return -2;
    ++opens;
    bytes = "192.0.2.42 LoCaL.TeSt alias\n";
    offset = 0;
    return hosts_fd;
  }
  if (!equal(reinterpret_cast<const uint8_t*>(path),length,"/etc/resolv.conf"))
    return __real_lang_os_open_v1(path,length,flags,permission);
  ++opens;
  if (mode == Mode::local) return -13;
  if (mode == Mode::missing) return -2;
  if (mode == Mode::open_error) return -13;
  bytes = (mode == Mode::empty || mode == Mode::empty_memory) ? "" : "nameserver 192.0.2.20\n"
    "nameserver ::1\nsearch Absent. FOUND absent\noptions ndots:15 attempts:2 timeout:3\n";
  offset = 0;
  retry_read = true;
  cut = false;
  return config_fd;
}

extern "C" int64_t __real_lang_os_read_v1(int32_t,void*,uint64_t) noexcept;
extern "C" int64_t __wrap_lang_os_read_v1(int32_t fd,void*data,uint64_t count) noexcept {
  if (fd != hosts_fd && fd != config_fd) return __real_lang_os_read_v1(fd,data,count);
  if (fd == config_fd && retry_read) { retry_read = false; return -4; }
  if (fd == config_fd && mode == Mode::read_error && cut) return -5;
  if (fd == config_fd) cut = true;
  auto *dest = static_cast<char*>(data);
  if (fd == config_fd && mode == Mode::limit) {
    constexpr char final[] = "\nnameserver 192.0.2.10";
    constexpr uint64_t boundary = 8191;
    constexpr uint64_t plain = boundary - (sizeof(final)-1);
    if (offset == boundary) return 0;
    if (count > boundary-offset) count = boundary-offset;
    for (uint64_t i = 0; i < count; ++i) {
      const uint64_t index = offset+i;
      dest[i] = index == 0 ? '#' : index < plain ? 'x' : final[index-plain];
    }
    offset += count;
    return static_cast<int64_t>(count);
  }
  const uint64_t available = size(bytes)-offset;
  if (count > available) count = available;
  if (count > 7) count = 7;
  for (uint64_t i = 0; i < count; ++i) dest[i] = bytes[offset+i];
  offset += count;
  return static_cast<int64_t>(count);
}

extern "C" int64_t __real_lang_os_close_v1(int32_t) noexcept;
extern "C" int64_t __wrap_lang_os_close_v1(int32_t fd) noexcept {
  if (fd != config_fd && fd != hosts_fd) return __real_lang_os_close_v1(fd);
  ++closes;
  return fd == config_fd && mode == Mode::close_error ? -5 : 0;
}

extern "C" LangVec *__real_lang_vec_try_empty_bytes_v1(uint64_t) noexcept;
extern "C" LangVec *__wrap_lang_vec_try_empty_bytes_v1(uint64_t count) noexcept {
  if (mode == Mode::memory || mode == Mode::empty_memory) return nullptr;
  if (count < 8192 && mode == Mode::query_memory && ++plan_allocations == 2) return nullptr;
  return __real_lang_vec_try_empty_bytes_v1(count);
}

extern "C" void __real_lang_free_v1(void*) noexcept;
extern "C" void __wrap_lang_free_v1(void *value) noexcept {
  if (value == raw_plan) raw_plan = nullptr;
  __real_lang_free_v1(value);
}

extern "C" int64_t __wrap_lang_net_dns_transfer_v1(const LangNetAddress *server,
    const LangVec *query, LangVec *, int64_t deadline, int32_t transport) noexcept {
  if (raw_plan || transport || !query || query->length < 18 || query->length > 512 ||
      !server || server->port != 53 || deadline <= 0) return -22;
  const auto *wire = static_cast<const uint8_t *>(query->data);
  uint64_t offset = 12;
  char line[256];
  uint64_t index = 0;
  while (offset < query->length && wire[offset] != 0) {
    const auto count = wire[offset++];
    if (count > 63 || count > query->length-offset ||
        index + count + (index != 0) >= sizeof(line)-1) return -22;
    if (index) line[index++] = '.';
    for (uint64_t i = 0; i < count; ++i) line[index++] = char(wire[offset++]);
  }
  if (offset + 5 != query->length || !index) return -22;
  line[index++] = '\n';
  emit(line,index);
  return -2;
}

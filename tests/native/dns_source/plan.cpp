#include "dns.hpp"

namespace {
bool eq(const LangText *name, const char *label) {
  uint64_t i = 0;
  for (; i < name->bytes && label[i]; ++i)
    if (name->data[i] != static_cast<uint8_t>(label[i])) return false;
  return i == name->bytes && label[i] == 0;
}

void address_copy(void *value) {
  lang_vec_retain_v1(static_cast<LangNetAddress *>(value)->data);
}
void address_drop(void *value) {
  lang_vec_release_v1(static_cast<LangNetAddress *>(value)->data);
}
}

extern "C" int64_t __real_lang_net_prepare_lookup_v1(
    const LangText *, uint16_t, int32_t, LangDnsLookupPlan *) noexcept;

extern "C" int64_t __wrap_lang_net_prepare_lookup_v1(
    const LangText *name, uint16_t port, int32_t family,
    LangDnsLookupPlan *out) noexcept {
  if (eq(name, "localhost") || family == 999)
    return __real_lang_net_prepare_lookup_v1(name, port, family, out);
  const bool search = eq(name, "search.test");
  const bool failover = eq(name, "failover.test");
  const char candidates[] = "absent.search.test\0found.search.test";
  const auto count = search ? sizeof candidates : name->bytes + 1;
  auto *names = lang_vec_new_v1(count, 1, nullptr, nullptr);
  for (uint64_t i = 0; i < count; ++i) {
    const uint8_t byte = search ? static_cast<uint8_t>(candidates[i])
        : (i == name->bytes ? 0 : name->data[i]);
    lang_vec_init_v1(names, &byte);
  }
  auto *data = lang_vec_new_v1(4, 1, nullptr, nullptr);
  const uint8_t loopback[] = {127,0,0,1};
  for (uint8_t byte : loopback) lang_vec_init_v1(data, &byte);
  LangNetAddress server{2, port, 0, 0, 0, data};
  auto *servers = lang_vec_new_v1(search || failover ? 2 : 1,
      sizeof(LangNetAddress), address_copy, address_drop);
  lang_vec_init_v1(servers, &server);
  if (search || failover) {
    address_copy(&server);
    lang_vec_init_v1(servers, &server);
  }
  *out = {lang_vec_new_v1(0, sizeof(LangNetAddress), address_copy, address_drop),
          names, servers, search ? 2u : 1u, 250};
  return 0;
}

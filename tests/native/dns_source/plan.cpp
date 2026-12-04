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

extern "C" int64_t __real_lang_net_prepare_resolver_v1(const LangText *, uint16_t, int32_t, LangDnsResolverPlan *) noexcept;
extern "C" int64_t __wrap_lang_net_prepare_resolver_v1(const LangText *name, uint16_t port, int32_t family, LangDnsResolverPlan *out) noexcept {
  if (eq(name,"localhost") || family==999) return __real_lang_net_prepare_resolver_v1(name,port,family,out);
  const bool search=eq(name,"search.test");
  const bool failover=eq(name,"failover.test");
  auto *data=lang_vec_new_v1(4,1,nullptr,nullptr);
  const uint8_t loopback[]={127,0,0,1};for(uint8_t byte:loopback)lang_vec_init_v1(data,&byte);
  LangNetAddress server{2,port,0,0,0,data};
  auto *servers=lang_vec_new_v1(search||failover?2:1,sizeof(LangNetAddress),address_copy,address_drop);
  lang_vec_init_v1(servers,&server);
  if(search||failover){address_copy(&server);lang_vec_init_v1(servers,&server);}
  const uint64_t raw=name->bytes+1+(search?11:0), size=raw+253;
  auto *contents=lang_vec_new_v1(size,1,nullptr,nullptr);
  auto *bytes=static_cast<uint8_t *>(contents->data);
  for(uint64_t i=0;i<name->bytes;i++) bytes[i]=name->data[i];
  bytes[name->bytes]='.';
  const char domains[]="absentfound";
  if(search) for(uint64_t i=0;i<11;i++)bytes[name->bytes+1+i]=static_cast<uint8_t>(domains[i]);
  for(uint64_t i=raw;i<size;i++)bytes[i]=0;
  contents->initialized=size;
  LangDnsResolverPlan plan{};
  plan.addresses=lang_vec_new_v1(0,sizeof(LangNetAddress),address_copy,address_drop);
  plan.data=contents;plan.servers=servers;plan.attempts=search?2:1;plan.timeout_ms=250;
  plan.ndots=search?15:0;plan.host_len=name->bytes;plan.search_count=search?2:0;
  plan.d0_start=name->bytes+1;plan.d0_len=6;plan.d1_start=name->bytes+7;plan.d1_len=5;plan.scratch=name->bytes+1;
  *out=plan;return 0;
}

#include "../../../runtime/native/async.hpp"
#include "../../../runtime/native/process.hpp"

extern "C" int main() {
  // Use the runtime's TLS block and run without initializing the GC. The
  // child needs to bind to its kernel TID before the thread hook clears TLS.
  lang_async_run_v1();
  const auto pid = lang_process_fork_v1();
  if (pid < 0) return 2;
  if (pid == 0) {
    lang_async_run_v1();
    lang_async_shutdown_v1();
    return 0;
  }
  int32_t status = 0;
  if (lang_process_waitpid_v1(static_cast<int32_t>(pid), 0, &status) != pid || status != 0)
    return 3;
  lang_async_shutdown_v1();
  return 0;
}

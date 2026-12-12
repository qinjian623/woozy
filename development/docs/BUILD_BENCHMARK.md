# 在 Linux 上测量 Woozy 编译时间和内存

[build_benchmark.py](../../tools/build_benchmark.py) 对指定项目执行真实的 `woozyc build`。它只检查生成的 `program` 是否存在且可执行，从不启动它。编译器、LLVM 工具和 Ninja 仍会运行，请使用可信的工具和项目。脚本不提供沙箱。

## 测一个项目

需要 Linux、Python 3.11 或更新版本，以及包含标准库、运行库和 LLVM 的编译器。测 `package-objects` 还需要 Ninja。以下命令从仓库根目录运行。

```bash
compiler=/path/to/woozyc
project=tests/incremental/fixtures/03-public-const-signature/base/lang.toml
mkdir -p build
python3 -B tools/build_benchmark.py --compiler "$compiler" --project "$project" \
  --mode normal --mode package-objects --mode source-make \
  --jobs 2 --opt 0 --samples 3 --report build/compile-o0.json
```

只指定 `--compiler` 和 `--project` 时，脚本测一次普通 O0 编译，把 JSON 写到标准输出，进度写到标准错误。可重复使用 `--mode` 选择不同模式。测 O2 时传 `--opt 2` 并换一个报告名。报告文件必须位于项目清单所在目录之外，父目录须存在。已有文件不会被覆盖。

| 模式 | 每个样本的编译次数 | 编译器参数和缓存 |
| --- | --- | --- |
| `normal` | 1 | 普通编译不接受 `--cache-dir`，记录为 `disabled` |
| `package-objects` | 2 | `--package-objects` 先用空缓存编译，再重用该缓存。Ninja 决定并行度 |
| `source-make` | 2 | `--source-make` 同样测两次。`--jobs` 只传给此模式，默认 1 |

上例共执行 15 次编译。每次使用新的输出目录，每对冷、热编译只共享同一个临时 `--cache-dir`。样本和模式之间不共享缓存。脚本不修改项目文件，不清理系统页缓存，测量前会读取编译器并查询版本。这里的 `cold` 和 `warm` 仅指 Woozy 编译缓存是否已有上一轮写入的内容。请看实际命中计数，有的项目即使重用缓存也会重新编译。

## 读报告

- `compiler` 包含可执行文件的绝对路径、SHA-256 和版本，`manifest` 只记录清单路径及摘要。源码、依赖和工具可能另有变动，比较两次结果时应分别记录提交、运行库、工具版本、CPU 限制和机器负载。
- `runs` 保留每次编译的命令、模式、缓存状态、样本序号和退出码。工作目录与缓存用后删除。全部成功才生成 `medians`，按模式和缓存状态分别统计。
- `wall_ns` 从启动命令前到子进程结束，用单调时钟计时。每次调用单独用 Linux `wait4` 读取 `user_cpu_seconds`、`system_cpu_seconds` 和 `peak_rss_kib`。CPU 时间含已等待的子进程，并行编译时可以超过墙钟时间。RSS 记录进程及其已等待后代中最高的单进程峰值，不能用它估计并行进程同时占用的内存总量。
- `cache_statistics` 原样保留两种分包编译生成的 `cache-statistics.json`，包括编译器自己的 `build_fingerprint`、`parse_hits`、`object_hits`、`opt_jobs` 和 `llc_jobs`。目前 `package-objects` 还报告 `llvm_emit_nanoseconds`，表示发射 LLVM IR 的时间。缺失的阶段耗时不会补零，也不从总时间倒推。详见[增量编译说明](INCREMENTAL_COMPILATION.md)。
- 编译失败、没有生成程序或分包统计无效时，脚本停止采样，退出码为 1，报告中保留已测数据及失败项。编译失败时 `error` 最多保留命令输出末尾 4096 字节。参数错误或无法启动工具时退出码为 2。

## 可选的 LLVM 阶段计时

需要能跟踪自己子进程的 `strace`，并支持 `--seccomp-bpf`。用相同参数另跑一份报告，加上 `--trace-tools`。跟踪本身会增加耗时，整次命令的 CPU 和 RSS 也包含跟踪器。比较普通编译时间时用未开启跟踪的报告。

`runs[].tool_processes` 列出观测到的成功进程数 `count` 及其耗时之和 `sum_wall_us`。脚本按进程读取 `strace -ff -ttt`，从首次匹配的成功 `execve` 到正常退出计时，包括同一进程执行启动脚本的时间。版本查询不计入，未观测到的阶段不列出。

| 字段 | 对应命令 |
| --- | --- |
| `opt` | LLVM `opt -passes=…`，含 IR 验证 |
| `llc` | LLVM `llc -filetype=obj` |
| `ld_lld_combine` | `ld.lld -r` 合并包对象 |
| `clang_compile` | `clang -c` 编译 C 代码 |
| `clang_link` | `clang --ld-path=…` 最终链接，包括子进程中的链接器 |

并行阶段可能重叠，不能把各阶段耗时相加当成总编译时间。若没有观测到最终链接，或观测到的进程数与编译器提供的 `opt_jobs`、`llc_jobs`、`link_jobs` 不符，脚本会报告失败。跟踪文件只在临时目录中保留。

## 检查脚本

```bash
python3 -B tests/tools/test_build_benchmark.py -v
python3 -B tests/tools/test_build_benchmark.py -v --compiler "$compiler" --trace-tools
```

第一条命令跳过真实编译。第二条还会编译上述两包项目，核对冷、热缓存和阶段调用次数。没有 `strace` 时可以去掉 `--trace-tools`。

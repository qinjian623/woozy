# 原生编译器验证

记录结果时写明 Git 提交、测试使用的编译器、主机平台和优化级别。只运行仓库检查，无法证明生成的程序能运行。发布包还要在解压后的独立目录里编译和运行程序。

## 在 Linux 上运行

从仓库根目录执行。把 `cli` 改成待测的自举编译器。编译器同级的 `stdlib/`、`runtime/` 和 `toolchain/` 必须来自要测试的版本。安装或从源码编译的方法见[编译说明](BUILD.md)和[自举检查](SELFHOST_BOOTSTRAP.md)。

```sh
cli=/absolute/path/to/woozyc
tests=build/native-tests
ulimit -S -s 32768
python3.12 -B tools/validate_package.py
cmake -S . -B "$tests" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=ON -DLANG_BUILD_CPP_COMPILER=OFF -DLANG_WOOZY_COMPILER="$cli"
cmake --build "$tests" --parallel 4
python3.12 -B tools/verify_release_tests.py --test-dir "$tests" --compiler "$cli"
ctest --test-dir "$tests" --output-on-failure --no-tests=error -j 2 \
  --output-junit "$PWD/$tests/all.xml"
```

`verify_release_tests.py` 先读取 CTest 清单，检查必跑项是否存在、是否启用、是否指向指定的编译器。执行完再核对 JUnit 文件，漏跑、重复、跳过或失败都会返回非零状态。加 `--stdlib` 会再选中所有 `stdlib.*`。全套 CTest 还包括独立编译器模块、运行库、编辑器和项目工具的测试，耗时明显更长。

| 想检查的行为 | 测试或报告 |
| --- | --- |
| 语法、名称、类型、所有权和泛型 | `native.cases.check` 生成 `native-check.json`，[用例选择](../../selfhost/README.md) |
| 两个优化级别的实际返回值 | `native.cases.runtime` 生成 `native-runtime.json` |
| 整数回绕、缓存更新、失败保留旧程序 | `native.differential` |
| 跨包私有 trait、异步调用、C 包装函数 | `native.source_make_private_trait` 和 `native.source_make_extended` |
| JSON、CSV、tar 和 gzip 与 Python 标准库互读 | [native.stdlib_interop](../../tests/stdlib_interop/README.md) |
| 标准库公开声明变化 | `tooling.stdlib_api`，[检查方法及限制](STDLIB_API.md) |
| 依赖变更、离线打包、空筛选 | `tooling.lock_cli`、`tooling.vendor`、`selfhost.project_pack.cli`、`selfhost.project_test_runner.cli` |
| 断线写入、多个任务等同一描述符 | `stdlib.websocket.*`、`native.async_*` |
| 写满设备、耗尽文件描述符后恢复、分配失败退出 | [native.resource_limits](../../tests/resource_limits/README.md)，Linux x86_64，O0 和 O2 |
| 未保存的编辑、外部文件变化、跨项目跳转 | `tooling.editor_cli`、`tooling.editor_semantics` |

历史记录 `selfhost/corpus.json` 包含早期开发阶段的源码摘要和 Python 后端用例。其冻结检查与当前原生测试分开。新增原生用例可以直接加到 CTest。不要用当前文件的摘要覆盖旧记录，或将历史上的跳过项计入通过数。

## 复查编译器差异

```sh
python3.12 -B tests/incremental/differential_test.py --cli "$cli" --seed 42 --count 64
```

该脚本生成有符号 32 位表达式，并在每次运算后用独立的整数运算计算回绕值。[固定用例](../../tests/incremental/mixed.wz)同时检查浮点舍入、递归数据、泛型、闭包、移动参数、原地修改和抛错时的清理。普通编译、`--package-objects` 和 `--source-make` 分别执行 O0、O2 程序。两种分包模式再次编译时必须命中三个包的对象缓存。随后分别修改算术表达式、泛型函数体、闭包和含有 `Vec` 的结构体布局与内容。测试脚本按预先计算的退出码判断运行的是哪一版程序，避免旧程序用旧断言自行通过。编译有错的版本必须返回源码错误，且保留上次的程序。遇到失败时保留随机种子、表达式和失败的编译参数，将精简后的源码加入固定用例。脚本输出的耗时是单次墙钟时间，不能用来推断其他工程的加速比。

[编译计时工具](BUILD_BENCHMARK.md)可分别记录冷、热缓存下的耗时、CPU 时间、最高单进程 RSS 和 LLVM 子进程耗时。不要把并行子进程耗时相加作为总耗时。

## 调试测试

`woozyc test -g --project lang.toml --out-dir build/debug` 会保留可调试的测试程序。[项目工具说明](TOOLING.md)给出了按名称筛选、导出 JSON 与 JUnit、只重跑失败项的命令。需要检查实际执行到的源代码行时，使用[测试覆盖率工具](TEST_COVERAGE.md)。它按 DWARF 中存在的行地址计数，无法据此推断分支覆盖率。

## 运行库检查

在 Linux x86_64 上，`native.resource_limits` 向 `/dev/full` 写入少量数据来检查 ENOSPC。文件描述符和虚拟地址空间限制只对独立测试进程生效。测试检查错误码、退出状态和标准错误输出。它不需要占满磁盘或主机内存。

使用自举编译器时，CTest 对容器、WebSocket、异步任务、HTTP 服务和项目工具采用分包编译。项目工具包括测试、基准、依赖、格式化和文档生成。两组多项目异步测试各自使用临时目录，只有同组用例可以共享包缓存。直接运行测试脚本时，传入 `--source-make` 可以用同样的方式重测。

HTTP 测试默认给编译器 600 秒。自举编译器在 O2 下验证和优化整个 HTTP 服务包可能超过 10 分钟，CTest 给这两项编译各留 1200 秒。编译超时会终止本次编译启动的进程组。测试程序的请求和退出时限保持不变。

以下命令分别编译开启地址、泄漏、未定义行为检测的版本和开启数据竞争检测的版本。使用安装了相应 sanitizer 运行库的 Clang。并发测试包括 ARC、线程对象和循环回收。检测对象是测试实际链接的运行库和对应的 C++ 用例。

```sh
for tsan in OFF ON
do
  dir="build/sanitizers-$tsan"
  cmake -S tests/native/hosted/sanitizers -B "$dir" -G Ninja \
    -DCMAKE_CXX_COMPILER=clang++ -DWOOZY_TEST_TSAN="$tsan"
  cmake --build "$dir" --parallel 2
  ctest --test-dir "$dir" --output-on-failure --no-tests=error
done
```

## 编辑器响应时间

```sh
python3.12 -B tests/tooling/lsp_benchmark.py --compiler "$cli" --files 128 \
  --functions-per-file 8 --warmup 1 --samples 5
```

在同一台机器上用同样的参数比较打开、补全、跳转和重命名。记录 CPU 负载，避免与大规模并行编译抢占同一组 CPU。

## 实际项目

| 项目 | 如何检查 |
| --- | --- |
| [编译器自身](SELFHOST_BOOTSTRAP.md) | 固定源码、运行库及工具链，比较第二代和第三代程序 |
| [文件同步和流式统计](../../examples/filesync/README.md) | `examples.filesync` 在受限内存下处理大文件，检查重复写入和失败恢复 |
| [静态文件和 HTTP](../../examples/http_server/README.md) | `examples.http_server` 检查跨包编译与文件内容，`native.http_server` 检查超时、过载和优雅退出 |
| [SQLite 和 PostgreSQL](../../examples/database/README.md) | `examples.database` 使用私有临时数据库，检查 C 绑定和事务 |
| [REST 服务](../../examples/database/rest/README.md)和[反向代理](../../examples/reverse_proxy/README.md) | `examples.rest_proxy` 检查回环请求、数据库更新和上游故障 |

带外部依赖的测试需额外启用。安装支持 Python 的 GDB、C 编译器、`ar`、`pkg-config`、SQLite 和 libpq 开发文件。PostgreSQL 的 `initdb`、`postgres` 必须属于相同版本，使用普通用户运行。可将下面的目录替换为本机的安装位置。

```sh
cmake -S . -B "$tests" -DLANG_TEST_EXAMPLES=ON \
  -DLANG_TEST_POSTGRES_BIN="$(pg_config --bindir)"
ctest --test-dir "$tests" -L integration --output-on-failure --no-tests=error -j 2
```

单独运行 [HTTP 持续测试](../../examples/http_server/README.md#long-running-check-on-linux)。用同一进程检查 24 小时和 72 小时的记录。中断后另建日志，不能把多次启动的运行时间相加。该测试只记录进程 RSS、线程数和打开的描述符，无法直接测量存活的 Woozy 对象或任务数。

## CI 和版本验证

推送 `native-only` 或 `main` 会运行 CI。手动执行 Release 工作流可验证分支上的候选安装包。分支运行不会创建 GitHub Release。只有推送版本标签才会执行发布步骤。发布前还要检查两个平台的实际安装、升级、失败后旧版本可用、回退和重新编译，不能用 Linux 生成的 macOS 对象文件代替在 macOS 上实际运行。

[Stage-0 清单](../../contracts/stage0.lock.json)还没有可用的正式自举版本。CI 对未固定的清单使用冻结的 C++ 编译器过渡。已固定的下载地址或摘要出错时必须停止。不要把本地文件地址、未发布版本或未经验证的摘要写入共享清单。

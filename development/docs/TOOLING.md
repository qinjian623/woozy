# 工程工具和诊断接口

版本：`compiler-dev/1`。本文件定义工具和诊断接口；当前实现范围见 [BUILD.md](BUILD.md)。

## 1 工具链策略

正式编译器采用 C++20，LLVM/Clang/LLD 22.1.8，CMake 和 Ninja 构建。LLVM 22.1.8 的存在已通过 [官方发行页](https://github.com/llvm/llvm-project/releases/tag/llvmorg-22.1.8) 核实；该选择是固定开发基线，不是追踪最新版。

[toolchain.policy.json](../../contracts/toolchain.policy.json) 是选择策略，不是已安装环境的证明。T00 生成真实 lock，记录工具版本、来源、物料摘要、构建选项和目标 SDK；不提交开发机专用的绝对路径。消费已有 LLVM 二进制库时，核对编译器、C++ runtime、RTTI/exception 配置和链接模式。前端可采用不依赖 LLVM 的独立构建目标。


LLVM API 示例优先查 22.1.x 发布文档和 22.1.8 头文件，禁止从主分支复制接口后自行放宽版本检查。版本迁移需要同时更新 IR 发射、构建、测试与缓存 key。

## 2 项目清单

采用 `lang.toml` 作为暂定文件名，示例见 [project.example.toml](../../examples/project.example.toml)。这是工具链数据格式，不增加源语言语法。

解析规则：

1. 清单中的相对文件路径相对于清单目录；import 字符串始终是逻辑模块名。
2. `std` 由选定工具链的标准库清单唯一解析，不允许项目依赖遮蔽。
3. `app` 对应 `package.source_root`；`app/foo` 对应其下明确声明或可定位的 foo 模块。
4. 其他首段必须出现在 dependencies。source 依赖指定来源。原生 C 依赖指定 ABI 声明及目标库。
5. 安装在系统位置的库也先登记为逻辑依赖。第一版不实现通过任意 PATH 搜索隐式选择“第一个同名库”。
6. 锁文件记录模块身份、内容摘要、绑定版本、来源和目标支持。两个位置提供同一逻辑模块时必须报冲突，不能靠扫描顺序决定。
7. 包循环在构建图阶段拒绝；函数递归正常允许。当前不运行顶层动态初始化。

标准库位置可以由工具链安装目录、显式 `--sysroot` 或配置指定。后两者进入有效配置与缓存 key；源码不随机器路径变化。导入补全使用同一个模块索引，支持标准库、项目库和已声明依赖。

T03 采用以下目录约定：每个模块读取对应目录直接包含的 `.wz` 文件，按文件名排序；`app/foo` 读取 `package.source_root/foo/`，不把 `foo.wz` 同时当成候选。source 依赖的 path 指项目目录，存在 `lang.toml` 时读取其 source_root 和 dependencies，否则显式 path 本身作为源码根。库的 entry 不影响导入模块的选择。源码目录先取 canonical 身份，同一目录经不同别名导入只加载一次；不同来源提供同一逻辑模块时报告冲突。

## 3 CLI 目标接口

`woozyc` 已支持单文件词法/语法检查、项目类型/效果/所有权检查、Linux x86_64 和 macOS arm64 原生构建。泛型、方法和值操作的具体支持范围见 [GENERICS.md](GENERICS.md) 与 [SEMANTICS.md](../../docs/SEMANTICS.md)；尚未实现的合法语法报告 `E_CAPABILITY_UNAVAILABLE`。C++ 版和 Woozy 自举版都提供 `lsp` 和 `fmt`。以下按已支持的目标和类型执行，`capabilities` 为目标接口：

```bash
woozyc check --syntax-only examples/core.wz
woozyc check --project lang.toml --backend native --format json
woozyc build --project lang.toml --out-dir build/native
woozyc capabilities --format json
woozyc lsp
woozyc fmt [--check] FILE
```

`check --syntax-only` 不要求依赖安装或链接器；全量 check 读取项目、绑定、目标能力并检查语义，但不执行用户代码。build 生成并链接目标文件。

### 项目测试与依赖锁

以下命令由 Woozy 自举版提供。

```sh
woozyc test --project lang.toml
woozyc test --project lang.toml --format json
woozyc test --project lang.toml --filter test_greet --fail-if-no-tests
woozyc test --project lang.toml --filter test_greet -g --out-dir build/debug
woozyc bench --project lang.toml --filter bench_parse --fail-if-no-tests
woozyc lock --project lang.toml
woozyc lock --project lang.toml --check
```

项目测试会查找两类入口。清单目录下的 `tests/<suite>/lang.toml` 是带 `main` 的独立项目，运行时的工作目录是套件目录。源码树里的顶层 `pub func test_*()` 由同一个测试程序逐个启动进程执行。函数须返回 `Unit`，可以省略返回类型，可以声明 `throws os.Error`，其中 `os` 可以是 `std/os` 的导入别名。含参数、泛型或 `async` 的函数不参与发现。基准函数使用相同的签名限制和 `bench_*` 前缀。

`--list` 只列出名称。`--filter` 按套件名或函数全名的子串筛选，默认允许筛选结果为空。自动化测试可加 `--fail-if-no-tests`，让 `test` 和 `bench` 在没有匹配项时返回 2，列举模式也适用。JSON 中 `matched` 是匹配数，`executed` 是实际执行数，包括运行失败的项。每个套件算一项，列举和编译失败不计入执行数。测试全部通过返回 0，编译或运行失败返回 1，发现错误返回 2。

`test -g` 为测试程序生成调试信息，保留程序和生成的源码，默认放在项目的 `build/test-debug/`，也可用 `--out-dir` 指定其他目录。每次创建独立子目录，终端会打印程序路径，JSON 在 `debug_programs` 中列出路径。调试函数测试时，把测试全名作为程序的第一个参数，例如 `gdb --args /path/to/program demo::test_greet`。套件程序无需额外参数。调试结束后可删除对应子目录。普通测试仍自动清理临时目录。

`lock` 在项目清单旁原子写入 `lang.lock`，保存声明的本地依赖位置和编译器实际加载的传递依赖文件及清单的 SHA-256。路径以清单目录为基准。项目自身源文件不记入锁中，导入新的依赖模块会改变已加载的文件集合。工具链自带的标准库也不记入此锁。

项目已有 `lang.lock` 时，`check`、`build`、`test` 和 `bench` 都会检查该锁。`test` 和 `bench` 在列举、生成临时项目和运行套件之前检查原项目的依赖。旧项目没有锁时仍可正常工作，`lock --check` 则要求锁存在。应检查锁文件差异后再提交。当前仅锁定本地 Woozy 源码依赖，遇到原生 C 库依赖时会明确报错。

### 项目测试报告与失败重跑

仓库中的 [tools/woozy_test.py](../../tools/woozy_test.py) 直接运行 `woozyc test`。它适用于用户项目的函数测试和独立测试套件。编译器仓库的 CTest 仍使用自己的报告。

```sh
python3 tools/woozy_test.py --project lang.toml --out-dir build/tests-1
python3 tools/woozy_test.py --project lang.toml --out-dir build/tests-2 \
  --rerun-failed build/tests-1/results.json
```

首次运行可用 `--filter` 按子串筛选。脚本先调用 `test --list --format json`，再核对实际结果中的名称、退出码、匹配数和执行数。旧版 JSON 缺少两个计数时，按逐项结果计算。每次使用新目录，写入 `results.json` 和 `junit.xml`。运行失败记为 JUnit 的 `failure`，编译或 I/O 失败记为 `error`。退出码 0 表示所选项全部通过，1 表示有失败，2 表示无法完成检查。空结果也返回 2。

重跑要求清单绝对路径与前一次相同，默认沿用前一次的 `--opt`。脚本按失败项全名筛选。由于编译器按子串匹配，脚本会预先检查每个筛选词，合并可以一起运行的失败项。如果找不到之前的失败项、会额外执行其他测试、会重复执行某项，或上一次没有失败项，脚本会在运行测试前报错。此时可以去掉 `--rerun-failed` 重新运行整个项目。重跑报告只包含本次选择的项。

### 生成可离线移交的依赖副本

源码仓库附带独立工具 `tools/vendor.py`，需要 Python 3.11 及以上版本和自举版 `woozyc`。日常编译不调用该脚本。

```sh
python3 tools/vendor.py --project /work/app/lang.toml --out-dir /tmp/app-offline \
  --compiler /path/to/woozyc --verify-pack --test
python3 tools/vendor.py --workspace /work --out-dir /tmp/all-offline \
  --compiler /path/to/woozyc
```

输出目录必须不存在，父目录须已存在，位置须在所有输入项目之外。工作区模式选取工作区下一层含 `lang.toml` 的非隐藏目录，每个项目生成独立副本。脚本递归查找本地源码依赖，把清单和非隐藏的 `.wz` 源文件复制到新目录，统一使用 `src/` 存放源码，依赖放在 `vendor/<包名>/`，保留主项目的 `tests/<套件>/`。清单按新的相对路径重写，同一目录的多个别名共用一份源码。不同目录声明同一个依赖包名、循环引用、版本不符或源码树中存在符号链接都会报错。当前不复制原生库、数据文件和其他运行资源。需要这些资源的工程须另外准备。

脚本不改原项目，会按当前源码为新副本及测试套件生成 `lang.lock`，再执行 `lock --check` 和 `check`。若要确认原项目依赖没有变化，复制前先在原项目执行 `woozyc lock --project lang.toml --check`。`--test` 会运行所选项目的测试，只用于可信项目。`--verify-pack` 会打包新副本并执行 `verify`，再解压到空目录重复检查和可选的测试。临时压缩包会自动删除。

除普通 `kind = "source"` 外，脚本也可从 Git 提交或 Woozy 发布包读取源码。额外的 `kind`、`url` 和依赖 `version` 字段只由该脚本解析。可以在单独的输入项目里使用，编译器读取副本里的普通源码依赖。以下两项使用本地输入。

```toml
[dependencies.geometry]
kind = "git"
path = "../geometry-checkout"
commit = "填写完整的本地 Git 提交 ID"
version = "1.2.0"

[dependencies.strings]
kind = "archive"
path = "../strings.tar.gz"
sha256 = "填写 woozyc pack 输出的 64 位十六进制 SHA-256"
```

Git 输入采用完整的 40 或 64 位十六进制提交 ID，忽略工作树未提交的修改。压缩包须由 `woozyc pack` 生成，脚本比对 SHA-256 后再调用 `woozyc verify`。两种输入都要求包根目录有 `lang.toml`，内部依赖只能通过相对路径指向同一包内的源码。压缩包、Git 下载产生的单个文件和 Git 导出的 tar 各限 64 MiB。解包最多 8192 个条目，文件内容合计最多 64 MiB。副本的 `vendor/sources.json` 记录提交或摘要，以及使用过的下载地址。

默认离线。只有指定 `--fetch` 时，脚本才会访问清单中写明的公开 HTTPS 地址。下例中的保留域名和占位值须换成自己选定的地址和完整摘要。每项依赖的 `url` 和 `path` 只能填写一个。

```toml
[dependencies.geometry]
kind = "git"
url = "https://code.example.invalid/org/geometry.git"
commit = "填写完整的 Git 提交 ID"
version = "^1.2.3"

[dependencies.strings]
kind = "archive"
url = "https://packages.example.invalid/strings-2.1.0.tar.gz"
sha256 = "填写发布包的 SHA-256"
version = ">=2.0.0, <3.0.0"
```

```sh
python3 tools/vendor.py --fetch --project /work/app/lang.toml \
  --out-dir /tmp/app-offline --verify-pack
```

网络输入要求公开 DNS 主机名、可直连的公网 IPv4 地址、443 端口和简单 ASCII 路径。脚本不使用 SSH、用户登录凭证、代理或 HTTP 重定向，拒绝带用户信息、查询串和片段的地址。远程 Git 要求本机 Git 支持 `http.curloptResolve`，服务端允许按提交 ID 浅取。若发布页需要登录或跳转，先取得对应的本地文件再使用 `path`。脚本没有注册表和选版功能，不解析分支、标签或子模块，也不自动运行下载内容中的测试。

依赖的 `version` 可省略。普通字符串按完整版本精确匹配，范围要求使用三段稳定版本。支持 `=`、`>`、`>=`、`<`、`<=` 及逗号连接的多个条件。`~1.2.3` 接受从 1.2.3 到 1.3.0 之前的版本。`^1.2.3` 的上限为 2.0.0，`^0.2.3` 为 0.3.0，`^0.0.3` 为 0.0.4，均不含上限。范围比较忽略实际版本的构建元数据，预发布版只支持精确匹配。每处直接或传递引用都会检查固定源码中声明的 `package.version`，任一不满足就失败。脚本不会换用另一个来源。

`woozyc pack --project lang.toml --output sample.tar.gz` 只收录项目目录下的文件。若源码依赖位于项目外，先把依赖及其所需的传递依赖放进项目的 `vendor/`，在各自的清单里用相对路径指向它们。例如主项目可以使用下面的声明。

```toml
[dependencies.demo]
kind = "source"
path = "vendor/demo"
```

若 `vendor/demo/lang.toml` 还引用 `vendor/util/`，在该清单中写 `path = "../util"`。更新依赖后重新运行 `lock` 和 `check`。打包按实际收录的文件检查源码根、依赖目录和原生绑定路径，拒绝绝对路径、越出项目根目录的路径，以及被排除或只靠符号链接才能找到的目录。原生系统库仍须在目标环境安装。`woozyc verify --archive sample.tar.gz` 检查压缩包和文件摘要。要确认程序能在其他机器上使用，还需解压到独立目录并执行项目检查及测试。

### 3.1 退出码

| 命令状态 | woozyc 退出码 |
| --- | --- |
| 检查或构建成功 | 0 |
| 用户源码、绑定或目标能力不合法 | 1 |
| 参数、输入文件、配置或工具链环境错误 | 2 |
| 编译器内部验证失败 | 3 |
| 被取消 | 130 |

链接器缺失、SDK 未配置属于环境错误；已有工具链上的明确未定义符号等构建失败附链接诊断和原始工具状态，不将其报告为 parser 错误。被编译程序自身的返回值与上述编译器退出码不同。

## 4 诊断协议

机器输出使用 [diagnostic.schema.json](../../contracts/diagnostic.schema.json)，样例见 [diagnostic.example.json](../../contracts/diagnostic.example.json)。稳定字段包括 code、phase、severity、主源区间、关联位置和可选修改建议；自然语言 message 可改进，消费者不能解析 message 来判断错误类型。

SourceSpan 的字节区间对应原始文件 UTF-8，使用左闭右开 `[start_byte,end_byte)`。内部标准化后的偏移不能直接对外暴露；CRLF/BOM 映射由 SourceManager 提供。字节区间、行表、LSP UTF-16 坐标是不同表示。

JSON 顶层包含 schema_version、compiler_version、source_revision、status 和 diagnostics。文件路径在项目内优先用逻辑相对路径，便于 agent 复现；外部文件可给规范路径。字段不使用裸 TypeId 作为跨进程类型身份，期望/实际类型采用规范化可读表示。

诊断建议能关联“调用位置”和“函数声明位置”，例如未处理 throws 的消息应指明调用的错误类型以及当前函数可传播的类型。fix-it 必须带源码 revision，应用时检测版本冲突；编译器不主动修改文件。

稳定错误码以 `E_` 开头，提示以 `W_` 开头。未实现能力统一使用 `E_CAPABILITY_UNAVAILABLE`；错误节点只用于恢复，不得进入已验证 HIR。初版只需实现验收范围内的代码，新增代码更新注册表与样例。

## 5 LSP 与快速检查

两版 LSP 都从标准输入输出收发消息，按版本接收整份缓冲区文本，以 UTF-16 位置发布诊断，并提供整文件格式化。Woozy 自举版另支持补全、类型悬停、定义跳转和后台项目检查。项目检查按上级目录中最近的 `lang.toml` 加载项目，优先使用已打开文档的未保存文本。编辑器用法见 [编辑器配置](EDITOR.md)。

自举版 LSP 支持跨文件语义重命名。项目语义检查由自举版 LSP 的后台线程和 `woozyc check --project` 提供。

### 多文件项目 LSP 计时

```sh
python3 -B tests/tooling/lsp_benchmark.py --compiler "$(command -v woozyc)" \
  --files 128 --functions-per-file 8 --warmup 1 --samples 5 > lsp.json
```

脚本在临时目录写入真实项目。上述参数生成 128 个源文件，含主文件、公共函数定义文件和 126 个各含 8 个函数的文件。每轮启动新的语言服务器，初始化后只打开主文件。打开耗时从发送 `didOpen` 到收到该版本的第一批诊断为止，不含进程启动和初始化。接着依次测量补全、定义跳转和重命名请求的往返时间。脚本检查主文件无诊断、补全列表包含公开函数且不含同前缀的私有函数、跳转位置正确，并核对每个文件的重命名范围和新名称。它不把重命名写入磁盘。

此脚本需要 Python 3.11 及以上版本。JSON 记录编译器的 SHA-256、项目规模、每轮的毫秒值、中位数和按排序后第 ⌈0.95 × 样本数⌉ 项计算的 p95。预热轮不参与统计，不清理操作系统文件缓存。比较两版时固定项目规模、运行参数和机器负载。

## 6 缓存和确定性

缓存 key 至少包括：编译器/契约版本、源码摘要、导出接口摘要、依赖锁、绑定内容、有效目标和 profile、影响结果的编译选项。后端缓存还包含 LLVM 版本及运行库 ABI 版本。

AST/HIR 调试打印采用稳定排序和逻辑符号名，避免随机内存地址。缓存中的序号 ID 必须在反序列化时重新绑定，不把本进程指针持久化。

初期可只实现进程内模块缓存；跨进程缓存没有实现时明确报告，不伪造命中率。优化目标通过项目大小、冷/热检查时间和峰值内存测量，不预设未经测量的延迟承诺。

## 7 agent 对接

`contracts/tasks.json` 提供依赖、角色、备份和交付物；`prompts/IMPLEMENT_TASK.md` 是可替换任务 ID 的启动模板。仓库采用哪个 bridge、任务调度或 PR 系统由使用者环境决定，本包不假定不存在的服务。

agent 应将诊断 JSON、实际测试命令和版本记录作为交接输入。无需把全部 LLVM IR 放入每次对话；只附能复现问题的源码、相关 IR 和失败日志。

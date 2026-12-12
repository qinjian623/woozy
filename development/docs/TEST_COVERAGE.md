# 用 GDB 测量 Woozy 源码行覆盖率

[woozy_coverage.py](../../tools/woozy_coverage.py) 启动带调试信息的本地程序，在指定 Woozy 源码对应的机器指令地址上设置断点。某行的任一地址实际命中一次，这一行就记为已覆盖。

本机验证环境为 Linux x86_64、Python 3.13 和 GDB 18.1。脚本需要 Python 3.11 以上版本和支持 Python `gdb.execute_mi` 的 GDB。系统必须允许 GDB 调试自己启动的子进程。只验证了普通原生 `--opt 0 -g`。O2 的内联和代码删除会改变行号与指令地址的对应关系。

## 测量普通程序

从仓库根目录执行以下命令。程序在 `lang.toml` 所在目录运行，标准输入关闭。程序输出和调试信息写到标准错误，覆盖率报告写到标准输出。

```sh
woozyc build --project tests/fixtures/core/lang.toml --opt 0 -g \
  --out-dir build/coverage-core
python3 -B tools/woozy_coverage.py \
  --project tests/fixtures/core/lang.toml \
  --program build/coverage-core/program --source src/main.wz
```

`--source` 是项目清单所在目录下的文件或目录，必须在 `package.source_root` 以内。指定目录会递归选择其中的 `.wz` 文件。可以重复给出这个选项，重合的文件只计算一次。独立测试套件用同样的命令，`--project` 指向套件自己的清单。

## 测量函数测试

下面的例子创建一个临时项目，分别调用正数和负数分支。先执行 `test -g` 保存测试程序，再用 GDB 重新执行选中的测试。测试如果会写文件或修改数据库，请使用隔离的测试数据。

```sh
demo=$(mktemp -d)
mkdir "$demo/src"
cp tests/fixtures/core/lang.toml "$demo/"
cat > "$demo/src/main.wz" <<'WZ'
package app;

func choose(value i32) i32 {
    if value < 0 {
        return -value;
    }
    return value;
}

pub func test_positive() {
    let result = choose(7);
}

pub func test_negative() {
    let result = choose(-3);
}

func main() i32 {
    return choose(0);
}
WZ
woozyc test --project "$demo/lang.toml" --opt 0 -g \
  --out-dir "$demo/debug" --format json > "$demo/results.json"
runner=$(python3 -c 'import json,sys; print(json.load(sys.stdin)["debug_programs"][0])' \
  < "$demo/results.json")
python3 -B tools/woozy_coverage.py --project "$demo/lang.toml" \
  --program "$runner" --source src --test core::test_positive \
  --test core::test_negative --format json
```

这里仅有一个函数测试程序。项目如果还包含独立套件，请从 `debug_programs` 中选择对应的函数测试程序。保留生成目录中的 `project/lang.toml`，脚本用它核对原项目位置和依赖名。`--test` 接受完整的测试名，每项单独运行，报告合并命中过的行。只运行 `core::test_positive` 时，第 5 行应出现在 `missed` 中。加上负数测试后，第 5 行移到 `hit`。原项目的 `main` 没有执行。

## 读报告

| JSON 字段 | 含义 |
| --- | --- |
| `files[path].hit` | 运行时确实到达的行号 |
| `files[path].missed` | 有可用指令地址、但本次没有命中的行号 |
| `files[path].unmapped` | 无可用地址的行号，包括空行、注释和没有生成调试位置的源码 |
| `covered` | 所有文件的命中行数之和 |
| `measured` | 命中行数与未命中行数之和 |

比例为 `covered / measured`。`unmapped` 不参与计算。即使比例达到 100%，也只能说明所有可测的行都曾到达。同一行上的不同条件和分支可能没有全部执行。工具不统计执行次数或分支覆盖率。

GDB 读取 DWARF 行号表，按完整文件名和当前指令地址核对行号。一个 `defer` 可能在不同返回位置生成多份代码，工具会跟踪这些地址，首次命中后撤掉该行的所有断点。函数测试中的 `src/main.wz` 是生成的入口，原项目的代码通过 `dependencies/模块编号/逻辑模块/文件名` 识别。如果项目还有其他源码依赖，单凭 `app/…` 无法确定子模块归属，此类位置保留为 `unmapped`。

## 限制与失败

- 使用与程序匹配的源码。工具会拒绝修改时间晚于程序的文件，时间戳无法证明文件内容完全一致。改动后请重新编译。
- 工具只启动指定程序，关闭 GDB 初始化文件、自动加载和 debuginfod 下载。它不附加到已有进程，不改系统设置。被调试程序仍会执行自己的操作。只使用可信程序。
- 目前只统计所启动进程的行号。普通程序不传参数，函数测试传入一个完整测试名。没有验证派生进程、动态加载代码、macOS 或跨平台调试。
- 每次运行默认限时 120 秒，可用 `--timeout` 指定秒数，`--gdb` 可指定 GDB 路径。测试退出非零、意外停止、超时、没有可测行或调试失败时，脚本退出 2，不输出覆盖率报告。多项测试中任意一项失败，都不会发布部分比例。

运行工具自身的测试可用以下命令。测试只编译临时项目并调试这些程序。

```sh
python3 -B tests/tools/test_woozy_coverage.py --compiler "$(command -v woozyc)"
```

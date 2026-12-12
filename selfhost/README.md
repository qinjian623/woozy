# 自举编译器

[分代自举说明](../development/docs/SELFHOST_BOOTSTRAP.md)介绍如何从已有编译器生成新编译器，比较第二、三代的可执行文件。

## 用原生编译器检查历史用例

指定待测的 Wz 编译器。它旁边须有 `stdlib/`，运行程序时还需要 `runtime/` 和 `toolchain/`。从仓库根目录运行以下命令。也可以在其他目录用绝对路径调用脚本。

```sh
python3.12 -B selfhost/native_cases.py --cli /path/to/woozyc --group check \
  --jobs 2 --report build/native-check.json
python3.12 -B selfhost/native_cases.py --cli /path/to/woozyc --group runtime \
  --jobs 2 --report build/native-runtime.json
```

`check` 检查 176 项。它读取 [corpus.json](corpus.json) 里已启用的 95 个原生 `check` 用例，按原记录生成临时项目，核对退出码、JSON 诊断、指定的错误码和源码位置。另外 81 项来自 `tests/sema`、`tests/generics` 和 `tests/ownership` 的 `cases.json`，按各自的接受或拒绝预期检查。错误码为空的记录只要求拒绝并给出错误诊断。

T04 当时未实现的 `generic-unavailable`、`vec-unavailable` 和 `throws-unavailable` 现在按原记录中的 `eventual=accept` 检查。当前编译器已支持泛型调用、Vec 初始化和抛错。脚本不会改写历史记录。

`runtime` 选择上述三个目录里有 `runtime_expected.main_return` 的 34 项正例，分别按 O0 和 O2 编译并运行，共 68 次。脚本核对每次运行的退出码。它不检查引用计数和内部销毁次序，也不替代 `corpus.py` 对完整语料和参考编译器的比较。

`--jobs` 可取 1 至 3，默认 2。报告记录编译器的 SHA-256、每项预期、实际退出码、诊断和失败原因。清单缺项、编译器中途变化、超时和结果不符都会使脚本返回非零。

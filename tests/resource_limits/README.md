# Linux 原生运行库资源不足测试

在仓库根目录执行以下命令。需要 Linux x86_64、Python 3、可用的原生 Woozy 编译器，以及标准的 `/dev/full` 和 `/dev/null` 字符设备。

```sh
python3 -B tests/resource_limits/run_tests.py --compiler build/industrial/final/program
```

脚本默认依次用 `--opt 0` 和 `--opt 2` 编译同一个[测试程序](src/main.wz)。只测一档时，给脚本加 `--opt 0` 或 `--opt 2`。程序和对象文件写入独立临时目录，测试结束后自动删除。

每档启动四个独立子进程，逐项核对退出码、标准输出和标准错误。

| 用例 | 操作 | 预期 |
| --- | --- | --- |
| 写入失败 | 用 `std/os.write_all_text` 向 `/dev/full` 写一个字节 | 收到 `os.Error.System(28, 0)`，即 ENOSPC，已写 0 字节 |
| 描述符不足 | 设置 `RLIMIT_NOFILE=4`，保留标准输入、输出和错误，打开两次 `/dev/null` | 第一次得到描述符 3，第二次收到 `os.Error.System(24, 0)`，即 EMFILE。关闭 3 后再次打开得到 3，写入和关闭均成功 |
| 分配成功 | 设置 `RLIMIT_AS=128 MiB`，在空的 `Vec[u8]` 上依次预留 4 KiB 和 64 MiB | 两次容量检查均成功，向量长度仍为 0，退出码为 0 |
| 分配失败 | 使用同一程序和分配请求，将 `RLIMIT_AS` 降至 32 MiB | 4 KiB 预留成功后打印标记，64 MiB 预留触发 Panic，退出码为 101 |

分配失败时，标准错误必须只有下面一行。其他 Panic、启动失败、收到信号或超时都算测试失败。

```text
LANG_NATIVE_PANIC:v1:allocation-failed:0:0:0
```

Python 驱动只在启动测试子进程时设置该进程的资源上限。编译器、驱动和系统配置保持不变。`/dev/full` 直接返回写入错误，不占用磁盘空间。`vec.reserve` 只预留容量，不填充 64 MiB 数据。这里测的是进程虚拟地址空间不足时的行为，不需要耗尽物理内存。

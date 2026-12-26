# perfAnalyzer

开发板（SS / E3）性能分析工具集：在板子上采集 perf 数据，在主机上解析符号、生成热点报告和火焰图，
也可以部署成网页服务，上传数据包后自动生成结果。

## 目录结构

| 目录 / 文件 | 内容 |
| --- | --- |
| `*.cpp` `*.h` `Makefile` | perf_analyzer：分析 perf script 输出，生成热点报告和折叠栈（`make` 编译，`make report` 一键生成） |
| `script/` | `gen_flame.sh`（主机上生成报告和火焰图）、`perf_capture.sh`（板子上采集）、`perf_bottleneck.sh`（板子上手动采集一个周期并打包，调用 PerfMonitor --collect）、`latprobe.c` |
| `web/` | 火焰图分析网页：lighttpd + C++ CGI + 后台 worker，见 [web/README.md](web/README.md) |
| `package/` | 生成部署到其他 Ubuntu 的安装包，见 [package/README.md](package/README.md) |
| `doc/` | 使用说明（PDF） |
| `build/` `report/` `dist/` | 编译结果、`make report` 的输出、生成的安装包（都可删除） |

## 流程

```
开发板                                   主机（本工程）
perf_capture.sh -z  ──┐
PerfMonitor（G4 工程）─┴─ .tar.gz ──▶  script/gen_flame.sh ──▶ perf script（符号目录）──▶ perf_analyzer ──▶ FlameGraph
                                         ▲                                                         │
                                         └── web/：网页上传，worker 调用 gen_flame.sh ◀───────────┘ report.md、flame.svg
```

## 常用命令

```sh
make                                              # 编译 perf_analyzer
./script/gen_flame.sh <数据目录或 .tar.gz>          # 生成 report/、火焰图
cd web && sudo ./install.sh                       # 在本机部署网页服务（http://<本机>/perf/）
cd web && ./dev-server.sh 8081                    # 不安装，临时启动网页服务测试
cd package && ./build_package.sh                  # 生成安装包到 dist/，部署到其他 Ubuntu
```

off-CPU 数据（PerfMonitor 结果的 offcpu/ 目录）：gen_flame.sh 给 perf_analyzer 加 `--offcpu`，并从 offcpu/info.txt
读出采集时的 `-C N` 传 `--switch-period N`（等待原因表增加按 N 倍还原的“全部切换估算”列，与瓶颈报告第 2 节一致）；
同一结果目录有 raw/offcpu.txt 时传 `--offcpu-totals <raw/offcpu.txt>`（线程表增加全部切换的精确睡眠、被抢占秒数，
tid 按 raw/snap_*/threads 换成线程名）。两个选项都可以单独给 perf_analyzer 使用。

网页服务的 worker 配置 `/etc/perf-web/perf-web.conf` 中 `ANALYZER_DIR` 指向本工程根目录。

## PerfMonitor 报告生成器的主机版本（make pm_report）

```sh
make pm_report [PM_SRC=<G4_small/source/PerfMonitorProcess>]
build/pm_report <PerfMonitor 结果目录>     # 写入 bottleneck_report.md/.txt 和 raw/flags.txt
```

直接编译 G4 工程中 PerfMonitor 的 `BnReport.cpp`、`BnUtil.cpp`（不依赖 dbus/glib/LibG4），与固件中 `PerfMonitor --report` 的结果一致。
设备上报告生成很慢（nice 10、CPU 被占用时比主机慢上百倍），被超时中断时包内没有报告，但原始数据完整，用它在主机上补生成；
perf-web 的 worker 自动使用。

## 异常报告（--except-log）

PerfMonitor 打包时把控制器的异常日志复制为结果目录中的 `raw/ExceptLog.txt`
（`/data/System/SysLogs/ExceptLog.txt`，加上还没合并进去的 `ex_*.txt` 崩溃记录）。本模式把它整理成 Markdown 异常报告：

```sh
perf_analyzer --except-log raw/ExceptLog.txt --symfs <符号目录> \
    [--except-since "2026-12-10 07:58:00" --except-until "2026-12-10 08:07:00"] > except_report.md
```

- 每条记录解析出进程、线程、信号、寄存器、内存映射（Map Data）、gdb 调用栈（Backtrace）和栈扫描的返回地址。
- 调用栈里 gdb 显示为 `??` 的地址按记录中的 Map Data 换算成“库 + 文件偏移”，再用 `--symfs` 解析成函数名
  （板子上 `/lib/arm-linux-gnueabihf/` 下的库在符号表包中按文件名到 `/usr/lib`、`/lib` 下找）。
- **版本核对**：gdb 在板子上解析出名字的帧，与符号表的结果比较；不一致说明符号表不是这个固件编译的，该库只用 gdb 的结果，报告中标“符号表版本不符”。
- 原因判断：`__chk_fail`/`__fortify_fail`（缓冲区溢出，指出是 sprintf/memcpy 等哪个函数）、`__stack_chk_fail`（栈溢出保护）、
  `malloc_printerr`（堆损坏）、`__assert_fail`、未捕获的 C++ 异常、纯虚函数调用；没有这些时按信号判断
  （SIGSEGV 的 fault_address 小于 0x1000 为空指针访问，等于 pc 为跳转到无效地址……）。
- 出错位置是崩溃栈中第一个不属于 glibc、libstdc++、看门狗的函数；静态函数解析不了时写成“调用者 调用的函数”。
- 按 SSWatchdog::action_ProcessTerminate() 的写法处理：
  - gdb 输出按 128 字节分块写入，长的 C++ 帧被拆成多行，正好 127 个字符的行与下一行拼接；
  - `thread apply all backtrace` 输出所有线程：按 LWP 等于记录中的 Thread ID 找崩溃线程，其他线程列成表（停在哪里），所有线程的帧都参与符号表版本核对；
  - Signal Data 的文字由 getSignalCodeString() 给出，它不区分信号（SIGSEGV/SIGBUS/SIGFPE 的说明常常不对），改按 si_signo + si_code 数值解释（SEGV_MAPERR/ACCERR、SI_TKILL……；si_code 日志中是无符号数）；
  - 记录名是 ex_<PID> 时（CGI 等不受监控的进程）进程名取 Map Data 中的可执行文件；SSWatchdog 自己的记录会注明系统随后重启；
  - SIGSEGV/SIGBUS 的 fault_address 按 Map Data 判断落在哪里：空指针、主线程 [stack] 下方或线程栈保护页（栈溢出）、只读映射（写只读内存）、不可执行映射、没有映射；ARM 的 trap_no 0xe + error_code bit 11 区分读/写，pc 等于 fault_address 为执行；
  - pc、lr 解析成函数；没有 gdb 调用栈时（gdb 没能运行），出错位置依次取 pc、lr 所在的业务代码、看门狗栈扫描（只有 SIGABRT 才有）标出的 throw/abort site，或从 Stack Data 中找出的代码地址（过滤 .rodata 数据），glibc 检查函数（__sprintf_chk 等）外面的第一个业务函数优先；
  - 旧版看门狗只转储主线程的 [stack]，其他线程崩溃时没有栈数据，报告中注明；
  - 新版看门狗（SSWatchdog.cpp 已修改）记录 kill/tgkill/sigqueue 信号的发送者（si_pid、si_uid、Sender），报告中显示并据此给出建议；“ERROR: unable to run gdb”时注明看门狗无法启动 gdb。
- 报告分三部分：结论表（新的在前，`--except-since/--except-until` 之间的标 ★）、相同异常汇总（进程、原因、位置相同的合并计数）、
  每条异常的详情（最多 `--except-max` 条，默认 20，采集期间的总是列出）。

## 解析瓶颈报告（--resolve-report）

PerfMonitor（G4 工程）生成的瓶颈报告 `bottleneck_report.txt` 里，板子上 strip 过的用户态
调用点只能以地址出现。本模式在主机上用未 strip 的符号目录就地把它们换算成名字，输出注释后的报告：

```sh
perf_analyzer --resolve-report bottleneck_report.txt \
    --symfs <rootfs_partition_unstripped> \
    --maps raw/maps.txt > resolved.txt       # --maps 可选，只用于锁名
```

解析三类地址：

| | 位置 | 形式 | 结果 |
| --- | --- | --- | --- |
| ① | 第 2 节“线程为何离开 CPU”等 | `<库>+0x<偏移>` | 换成函数名（解析不了的保留地址） |
| ③ | 第 1 节 CPU 热点、第 6 节缺页位置 | 列式 `<库>  .  0x<地址>`，或表格 `\| <库> \| . \| 0x<地址> \|` | 换成函数名（解析不了的保留地址）；表格中同一函数的多行合并、占比相加 |
| ② | 第 5 节 Most contended locks | 裸锁地址 `0x…` | 追加 `=> 全局/静态变量名` |

- `--wait-report`（perf-web 在生成了等待报告时使用）：第 2 节每个原因的线程表、位置表和 pthread mutex 说明与等待报告重复，换成一行指向等待报告；原因汇总、切换最多的线程、每个线程的睡眠时间保留。
- 第 2 节每个原因（`[futex wait …]` 等）改成 `####` 小标题，下面是该原因的线程表和位置表；换成函数名后相同的位置合并成一行、次数相加。
- `--symfs` 必填（基名与未 strip 文件按 `.so` 版本号灵活匹配；也支持只有 `<文件>.sym` 的符号表包目录）；统计写到标准错误。
- ② 锁名需要**数据符号**（`.data`/`.bss` 全局变量）：完整的 `rootfs_partition_unstripped`，
  或 `export_syms.sh` 导出的 `.sym` 符号表包（其 `data` 行即数据符号）都可用。
- 堆上或匿名映射里的锁（运行时分配）没有符号，标注为 `=> (heap/anon …)`。
- 输入是 run `.tar.gz` 时，先用 `gen_flame.sh` 解包，报告在根目录、maps 在 `raw/maps.txt`。

## 符号表包（代替符号目录）

解析函数名需要和板子固件同一次编译的符号。除了未 strip 的 rootfs（`rootfs_partition_unstripped`，100 MB 以上），
也可以用 G4 编译时生成的符号表包 `G4_Builder/symbols/<rootfs>.syms.tar.gz`（1～4 MB）：

- 由 `G4_Builder/scripts/export_syms.sh` 在 `image_builder.sh` 中自动生成：每个 ELF 文件对应一个 `<文件>.sym`，
  记录 PT_LOAD 段、函数符号（readelf -sW 的 FUNC 符号 + PLT 项）、数据符号（带大小的 OBJECT 符号，`data` 行，
  供 `--resolve-report` 解析锁名）和板子上文件的 md5
- 用法：`./script/gen_flame.sh -s rootfs_newarm.syms.tar.gz <数据>`，或在网页“符号表”中上传
- 旧固件没有符号表包时，可对其 `rootfs_partition_unstripped` 手动导出：
  `export_syms.sh -r <rootfs_partition_unstripped> [-b <strip 后的 rootfs_partition>] -o xxx.syms.tar.gz`
- E3 short 固件（rootfs_arm64-short）不含系统库，libc、libpthread、libstdc++、glib、dbus 等在板子的 base 系统里，
  只用它的 rootfs_partition_unstripped 时这些帧只显示库名。image_builder.sh 导出时自动加
  `-x rootfs_arm64-full/base` 补上其中的共享库（4 MB 左右；首次约 2 分钟，之后用缓存约 30 秒）
- 符号目录中没有 ELF 文件、但有 `<文件>.sym` 时，perf_analyzer 读 `.sym` 解析（与读 ELF 结果相同，
  同一地址多个名字时按 perf 的规则选择）；gen_flame.sh 用其中的 md5 核对版本

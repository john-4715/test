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

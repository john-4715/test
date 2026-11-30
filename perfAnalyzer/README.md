# perfAnalyzer

开发板（SS / E3）性能分析工具集：在板子上采集 perf 数据，在主机上解析符号、生成热点报告和火焰图，
也可以部署成网页服务，上传数据包后自动生成结果。

## 目录结构

| 目录 / 文件 | 内容 |
| --- | --- |
| `*.cpp` `*.h` `Makefile` | perf_analyzer：分析 perf script 输出，生成热点报告和折叠栈（`make` 编译，`make report` 一键生成） |
| `script/` | `gen_flame.sh`（主机上生成报告和火焰图）、`perf_capture.sh`（板子上采集）、`perf_bottleneck.sh`（板子上的瓶颈统计脚本）、`latprobe.c` |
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

网页服务的 worker 配置 `/etc/perf-web/perf-web.conf` 中 `ANALYZER_DIR` 指向本工程根目录。

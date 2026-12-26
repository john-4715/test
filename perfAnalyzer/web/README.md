# perf 火焰图分析网页（perfAnalyzer/web）

基于 lighttpd + C++ CGI 的网页工具：上传开发板采集的 perf 数据包（.tar.gz），后台自动解压，
调用本工程的 `script/gen_flame.sh`（perf_analyzer + FlameGraph）生成火焰图和热点报告，并在网页上展示火焰图、热点报告、
瓶颈报告、采集信息和处理日志。

访问地址：`http://<服务器>/perf/`

## 支持的数据包

| 来源 | 包内内容 | 生成的结果 |
| --- | --- | --- |
| `perf_capture.sh -z` | `<进程名>_<时间>/`：perf.data、kallsyms、info.txt | 火焰图、热点报告、采集信息 |
| PerfMonitor / `perf_bottleneck.sh` 结果目录打包 | `<进程名>_bn_<时间>/`：raw/params、cpu/perf.data、mem/perf.data、offcpu/perf.data、bottleneck_report.md | 瓶颈报告；有 cpu/perf.data 时生成 CPU 火焰图和热点报告；有 mem/perf.data 时生成内存火焰图（缺页调用栈，显示新占用的内存在哪个线程、哪个函数里；进程用 system/popen 启动的子进程合并为“启动它的线程 → child process: sh -> cp → exec 程序”，热点报告中统计各命令的启动次数）；有 offcpu/perf.data 时生成 off-CPU 火焰图（线程离开 CPU 时的调用栈，宽度是等待时间）和等待报告（futex 等待分为互斥锁、读写锁、条件变量、信号量，互斥锁/读写锁按调用点列出；需要上传符号表，libpthread 的函数才能解析。等待原因表有按 -C N 还原的“全部切换估算”列，与瓶颈报告第 2 节一致。有等待报告时，瓶颈报告第 2 节每个原因的线程和位置明细与之重复，只保留一行指向等待报告；线程表按“有活在等”的时间排序，并附 raw/offcpu.txt 中全部切换的精确睡眠、被抢占秒数） |
| 只有 `ExceptLog.txt` 的 .tar.gz | 控制器的 /data/System/SysLogs/ExceptLog.txt | 异常报告 |

PerfMonitor 的数据包内还有 `raw/ExceptLog.txt`（控制器的异常日志），生成“异常报告”标签页（`perf_analyzer --except-log`）：
每次崩溃的原因（缓冲区溢出、空指针、堆损坏、未捕获的 C++ 异常……）、出错位置和调用栈，gdb 显示为 ?? 的函数用上传的符号表解析，
并与 gdb 解析出的函数名核对版本；按 info.txt 的开始时间和时长标出采集期间发生的崩溃（任务警告中提示）。

包内没有 `bottleneck_report.md` 时（设备上生成报告被超时中断，或采集被打断后补打包），worker 在主机上补生成：
用 perfAnalyzer 的 `make pm_report` 编译 G4 工程 `PerfMonitorProcess/BnReport.cpp` 的主机版本（`PM_SRC` 指定源码目录，
默认 `/home/hejr/workspace/facsplat_sw/G4_small/source/PerfMonitorProcess`，源码更新后自动重新编译），对解压出的结果目录运行，
报告与设备上 PerfMonitor 生成的一致（主机上不到 1 秒）；不可用时改用 `perf_bottleneck.sh -R`。任务说明中会注明“已在主机上补生成”。

平台默认根据包内 info.txt 的内核架构自动识别（armv7l → SS，aarch64 → E3），也可以在上传时指定。
用户态函数名由网页上传的符号表解析（见下节）；没有上传时火焰图中只有内核函数名，任务中会给出警告。

## 符号表

页面左侧“符号表”卡片，只接受 G4 编译生成的符号表包 `G4_Builder/symbols/<rootfs>.syms.tar.gz`
（`export_syms.sh` 导出，几 MB，见工程 README“符号表包”），不再接受 `rootfs_partition_unstripped` 目录：

- **添加 / 替换**：上传后后台解压到 `/var/lib/perf-web/symfs/rootfs_syms`（根目录有 `.perf-syms` 才接受），
  之后的任务生成火焰图时用它解析函数名（`gen_flame.sh -s`），并用其中记录的 md5 核对板子上程序的版本。
  需与板子固件同一次编译，固件更新后重新上传。
- **删除**：删除该目录，之后的任务只有内核函数名。
- 旧版本上传的 `symfs/rootfs_partition_unstripped`：worker 下次运行时，如果它是符号表包就改名沿用，
  否则删除，并在页面提示重新上传符号表包。

添加和删除与任务一样排队，由 worker 在下一个任务开始前处理，正在生成的火焰图不受影响；
新目录解压完整后才替换旧目录，解压失败时旧目录继续使用。任务详情中“符号：”显示该任务用的是哪个目录。

## 工作方式

```
浏览器 ──上传 .tar.gz──▶ upload.cgi / symfs.cgi（www-data）
                         写入 /var/lib/perf-web/tmp/<id>/，收完后整个目录改名到 incoming/<id>
                                    │ systemd perf-web-worker.path 监视 incoming/
                                    ▼
                         perf-web-worker.sh（以安装用户身份运行，附加 www-data 组）
                         校验 → 解压 → 识别类型 → gen_flame.sh → 结果写入 jobs/<id>/out/
浏览器 ◀──任务列表、结果文件── jobs.cgi（www-data，只读取白名单内的结果文件）
```

lighttpd 以 www-data 运行，访问不了 `/home/hejr`（权限 750）下的 perfAnalyzer、FlameGraph，
所以生成火焰图交给以 hejr 身份运行的 systemd 服务完成，CGI 只负责接收上传和读取结果。

## 安装

```sh
cd /home/hejr/test/perfAnalyzer/web
sudo ./install.sh              # 安装/更新
sudo ./install.sh uninstall    # 卸载，保留 /var/lib/perf-web 中的任务
sudo ./install.sh purge        # 卸载并删除任务数据
```

安装内容：

| 位置 | 说明 |
| --- | --- |
| `/var/www/html/perf/` | 网页和 CGI（upload.cgi、jobs.cgi、symfs.cgi） |
| `/var/lib/perf-web/{tmp,incoming,jobs,symfs}` | 上传文件、任务结果、上传的符号表，属主 www-data，权限 2775 |
| `/usr/local/lib/perf-web/perf-web-worker.sh` | 后台处理脚本 |
| `/etc/perf-web/perf-web.conf` | worker 配置，已存在时不覆盖 |
| `/etc/systemd/system/perf-web-worker.{path,service}` | worker 的 systemd 单元，以执行 sudo 的用户身份运行 |
| `/etc/lighttpd/conf-available/20-perf-web.conf` | lighttpd 配置（启用 mod_cgi） |

依赖：lighttpd（mod_cgi）、g++、python3、perf、perfAnalyzer、FlameGraph。

## 版本信息

网页右上角显示“版本 x · 安装于 日期 · 作者 x”，来自 `www/version.json`（`version`、`author`）。
发布新版本时修改其中的 `version`；`install.sh` 安装时自动加上安装日期，安装包的 `MANIFEST.txt` 也记录版本和作者。

## 配置

worker 配置 `/etc/perf-web/perf-web.conf`（修改后下次处理任务时生效）：

| 配置 | 默认值 | 说明 |
| --- | --- | --- |
| `ANALYZER_DIR` | `/home/hejr/test/perfAnalyzer` | perfAnalyzer 工程根目录（本目录的上一级：Makefile、script/gen_flame.sh） |
| `FLAMEGRAPH` | `/home/hejr/FlameGraph` | FlameGraph 脚本目录 |
| `MAX_JOBS` | 50 | 最多保留的任务数，超过时删除最旧的 |
| `MAX_EXTRACT_MB` | 4096 | 解压后的总大小上限 |
| `JOB_TIMEOUT` | 1800 | 生成火焰图的最长时间（秒） |
| `KEEP_INTERMEDIATE` | 0 | 1 = 保留解压出的数据和 perf script 中间文件 |
| `SYMFS_DIR` | `<DATA_DIR>/symfs/rootfs_syms` | 上传的符号表解压位置（网页“删除”会删除整个目录） |
| `MAX_SYMFS_EXTRACT_MB` | 1024 | 符号表包解压后的总大小上限 |

编译时配置（`cgi-src/Makefile`，修改后重新运行 install.sh）：`DATA_DIR`（数据目录）、`MAX_UPLOAD_MB`（数据包上传上限，默认 1024 MB）、`MAX_SYMFS_MB`（符号表包上传上限，默认 256 MB）。

## 部署到另一台 Ubuntu（安装包）

工程的 `package/build_package.sh` 把整个 perfAnalyzer 工程（含本目录）、FlameGraph、主机版 perf、交叉编译工具链
打成一个安装包（符号表部署后在网页上传），目标机上解压后执行 `sudo ./setup.sh` 即可，不依赖本机的 `/home/hejr` 路径：

```sh
cd ../package && ./build_package.sh  # 输出 ../dist/perf-web-bundle-<日期>.tar.gz（约 300 MB）
```

安装位置、选项和排查见 [package/README.md](../package/README.md)（也随安装包一起发布）。

## 本地测试（不需要 root）

```sh
./dev-server.sh 8081     # 访问 http://localhost:8081/perf/，Ctrl+C 退出
```

lighttpd、CGI 和 worker 都以当前用户运行，数据放在临时目录，退出后删除。

## 安全措施

- 上传只接受 gzip 文件，大小有上限；文件名只用于显示。
- 解压前检查压缩包：拒绝绝对路径和 `../`，限制解压后的总大小。数据包只允许普通文件和目录；
  符号表包允许符号链接（GNU tar 不会经由链接把文件写到解压目录之外），且根目录必须有 `.perf-syms`。
- jobs.cgi 只读取白名单中的结果文件，任务 ID 严格校验，防止路径穿越。
- 处理中的任务不能删除。

## 排查

| 现象 | 处理 |
| --- | --- |
| 任务一直“排队中” | `systemctl status perf-web-worker.path`，`journalctl -u perf-web-worker.service` |
| 失败：没有生成任何结果 | 看详情页“处理日志”中的 gen_flame.log |
| 警告：版本不一致 | 板子上的程序和符号表不是同一次编译，函数名可能错位 |
| perfAnalyzer 重新编译失败 | `build/` 是 root 所有时，执行 `sudo chown -R hejr:hejr /home/hejr/test/perfAnalyzer` |

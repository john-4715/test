# perf 火焰图分析网页（perfAnalyzer/web）

基于 lighttpd + C++ CGI 的网页工具：上传开发板采集的 perf 数据包（.tar.gz），后台自动解压，
调用本工程的 `script/gen_flame.sh`（perf_analyzer + FlameGraph）生成火焰图和热点报告，并在网页上展示火焰图、热点报告、
瓶颈报告、采集信息和处理日志。

访问地址：`http://<服务器>/perf/`

## 支持的数据包

| 来源 | 包内内容 | 生成的结果 |
| --- | --- | --- |
| `perf_capture.sh -z` | `<进程名>_<时间>/`：perf.data、kallsyms、info.txt | 火焰图、热点报告、采集信息 |
| PerfMonitor / `perf_bottleneck.sh` 结果目录打包 | `<进程名>_bn_<时间>/`：raw/params、cpu/perf.data、mem/perf.data、bottleneck_report.md | 瓶颈报告；有 cpu/perf.data 时生成 CPU 火焰图和热点报告；有 mem/perf.data 时生成内存火焰图（缺页调用栈，显示新占用的内存在哪个线程、哪个函数里） |

平台默认根据包内 info.txt 的内核架构自动识别（armv7l → SS，aarch64 → E3），也可以在上传时指定。
符号目录按平台从 `G4_DIR` 下选择，规则与 `gen_flame.sh` 相同；网页上添加了符号目录时改用上传的目录（见下节）。

## 符号目录（rootfs_partition_unstripped）

页面左侧“符号目录”卡片：

- **添加 / 替换**：选择 `rootfs_partition_unstripped` 目录打包的 .tar.gz（如
  `tar -C G4_small/rootfs_newarm -czf rootfs.tar.gz rootfs_partition_unstripped`），上传后后台解压到
  `/var/lib/perf-web/symfs/rootfs_partition_unstripped`。之后的任务生成火焰图时用它解析函数名（`gen_flame.sh -s`）。
  包内目录名不必是 rootfs_partition_unstripped，含 `usr/` 或 `lib/` 的顶层目录也可以。
- **删除**：删除该目录，之后的任务恢复使用 `G4_DIR` 下按平台选择的符号目录。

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

lighttpd 以 www-data 运行，访问不了 `/home/hejr`（权限 750）下的 perfAnalyzer、FlameGraph 和符号目录，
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
| `/var/lib/perf-web/{tmp,incoming,jobs,symfs}` | 上传文件、任务结果、上传的符号目录，属主 www-data，权限 2775 |
| `/usr/local/lib/perf-web/perf-web-worker.sh` | 后台处理脚本 |
| `/etc/perf-web/perf-web.conf` | worker 配置，已存在时不覆盖 |
| `/etc/systemd/system/perf-web-worker.{path,service}` | worker 的 systemd 单元，以执行 sudo 的用户身份运行 |
| `/etc/lighttpd/conf-available/20-perf-web.conf` | lighttpd 配置（启用 mod_cgi） |

依赖：lighttpd（mod_cgi）、g++、python3、perf、perfAnalyzer、FlameGraph。

## 配置

worker 配置 `/etc/perf-web/perf-web.conf`（修改后下次处理任务时生效）：

| 配置 | 默认值 | 说明 |
| --- | --- | --- |
| `ANALYZER_DIR` | `/home/hejr/test/perfAnalyzer` | perfAnalyzer 工程根目录（本目录的上一级：Makefile、script/gen_flame.sh） |
| `FLAMEGRAPH` | `/home/hejr/FlameGraph` | FlameGraph 脚本目录 |
| `G4_DIR` | `/home/hejr/workspace/facsplat_sw/G4_small` | 工程根目录，符号目录在其下 |
| `MAX_JOBS` | 50 | 最多保留的任务数，超过时删除最旧的 |
| `MAX_EXTRACT_MB` | 4096 | 解压后的总大小上限 |
| `JOB_TIMEOUT` | 1800 | 生成火焰图的最长时间（秒） |
| `KEEP_INTERMEDIATE` | 0 | 1 = 保留解压出的数据和 perf script 中间文件 |
| `SYMFS_DIR` | `<DATA_DIR>/symfs/rootfs_partition_unstripped` | 上传的符号目录解压位置（网页“删除”会删除整个目录） |
| `MAX_SYMFS_EXTRACT_MB` | 16384 | 符号目录解压后的总大小上限 |

编译时配置（`cgi-src/Makefile`，修改后重新运行 install.sh）：`DATA_DIR`（数据目录）、`MAX_UPLOAD_MB`（数据包上传上限，默认 1024 MB）、`MAX_SYMFS_MB`（符号目录压缩包上限，默认 4096 MB）。

## 部署到另一台 Ubuntu（安装包）

工程的 `package/build_package.sh` 把整个 perfAnalyzer 工程（含本目录）、FlameGraph、主机版 perf、交叉编译工具链和符号目录
打成一个安装包，目标机上解压后执行 `sudo ./setup.sh` 即可，不依赖本机的 `/home/hejr` 路径：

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
  符号目录允许符号链接和硬链接（GNU tar 不会经由链接把文件写到解压目录之外），设备文件跳过。
- jobs.cgi 只读取白名单中的结果文件，任务 ID 严格校验，防止路径穿越。
- 处理中的任务不能删除。

## 排查

| 现象 | 处理 |
| --- | --- |
| 任务一直“排队中” | `systemctl status perf-web-worker.path`，`journalctl -u perf-web-worker.service` |
| 失败：没有生成任何结果 | 看详情页“处理日志”中的 gen_flame.log |
| 警告：版本不一致 | 板子上的程序和符号目录不是同一次编译，函数名可能错位 |
| perfAnalyzer 重新编译失败 | `build/` 是 root 所有时，执行 `sudo chown -R hejr:hejr /home/hejr/test/perfAnalyzer` |

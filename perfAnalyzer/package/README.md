# perf 火焰图分析服务安装包

在一台 Ubuntu 虚拟机上部署 perf 火焰图分析网页（perfAnalyzer/web）：上传开发板采集的 perf 数据包，
自动生成火焰图、热点报告和瓶颈报告。安装包包含运行所需的全部工具：

| 内容 | 安装位置 | 说明 |
| --- | --- | --- |
| perfAnalyzer 工程 | `/opt/perf-web/perfAnalyzer` | perf_analyzer（安装时编译）、script/gen_flame.sh、perf_bottleneck.sh |
| 网页服务 | 源码在 `/opt/perf-web/perfAnalyzer/web`，网页在 `/var/www/html/perf` | lighttpd + C++ CGI 网页、后台 worker |
| FlameGraph | `/opt/perf-web/FlameGraph` | flamegraph.pl |
| perf | `/usr/local/bin/perf` → `/opt/perf-web/perf` | 只在系统没有可用的 perf 时安装；依赖库只补系统缺少的 |
| 交叉编译工具链 | `/opt/arm-buildroot-linux-gnueabihf_sdk-buildroot` | 与开发机路径相同；gen_flame.sh 用其中的 strip 核对板子上程序的版本，也可用于交叉编译 |
| 符号表 | 不在安装包中，部署后在网页上传，存放在 `/var/lib/perf-web/symfs` | G4 编译生成的符号表包（`*.syms.tar.gz`），火焰图据此解析用户态函数名 |

包内的 `MANIFEST.txt` 记录了 perf、工具链的版本。

## 要求

- Ubuntu 22.04 或更新版本，x86_64
- 一个能 sudo 的普通用户（后台 worker 以该用户身份运行）
- 80 端口空闲（lighttpd）
- 磁盘约 2 GB（工具链约 800 MB）
- 能访问 apt 软件源；离线时用 `--no-apt`，需预先装好 lighttpd、g++、make、python3、perl、file

## 安装

```sh
sha256sum -c perf-web-bundle-*.tar.gz.sha256     # 可选：校验
tar -xzf perf-web-bundle-*.tar.gz
cd perf-web-bundle-*
sudo ./setup.sh
```

完成后访问 `http://<虚拟机IP>/perf/`，先在网页左侧“符号表”上传 G4 编译生成的符号表包（见下方“使用”）。
重复执行 `setup.sh` 即为更新：程序被替换，已上传的符号表、已有的任务和 `/etc/perf-web/perf-web.conf` 中的配置保留；工具链目录已存在时跳过（`--force-toolchain` 覆盖）。
旧版安装包装在 `/opt/perf-web/perf_web` 的网页服务源码会在更新后删除（现在位于 `/opt/perf-web/perfAnalyzer/web`）。

| 选项 | 说明 |
| --- | --- |
| `--no-apt` | 不调用 apt（离线环境），缺少的软件包只提示 |
| `--user NAME` | worker 以 NAME 身份运行（默认是执行 sudo 的用户） |
| `--force-toolchain` | 工具链目录已存在时也覆盖 |
| `uninstall` | 卸载网页服务和 `/opt/perf-web`，保留任务数据和工具链（也可用 `uninstall.sh`，见下） |
| `purge` | 同上，并删除任务数据 `/var/lib/perf-web` |

## 卸载

安装包里带有卸载脚本 `uninstall.sh`，在解压出的安装包目录中执行（安装后删掉了安装包时，从任意一个版本的安装包里取出 `uninstall.sh` 即可）：

```sh
cd perf-web-bundle-*
sudo ./uninstall.sh              # 卸载，保留任务数据和交叉编译工具链
sudo ./uninstall.sh --purge      # 同时删除任务数据和上传的符号表（/var/lib/perf-web）
sudo ./uninstall.sh --all        # 同时删除任务数据和交叉编译工具链
```

执行前会列出要删除和保留的内容并询问确认（`-y` 跳过）。删除：网页 `/var/www/html/perf`、lighttpd 配置
`20-perf-web.conf`、worker 服务、`/usr/local/lib/perf-web`、`/etc/perf-web`、`/opt/perf-web`、指向 `/opt/perf-web` 的
`/usr/local/bin/perf`。apt 安装的软件包（lighttpd、g++ 等）不卸载，lighttpd 的 mod_cgi 保持启用。

## 使用

1. 在开发板上采集：PerfMonitor 的结果（`/data/perfwork/PerfMonitor/*.tar.gz`）或 `perf_capture.sh -z` 的打包文件
2. 在网页左侧“符号表”上传与板子固件同一次编译的符号表包 `G4_Builder/symbols/<rootfs>.syms.tar.gz`
   （几 MB，固件更新后重新上传；不再接受 rootfs_partition_unstripped 目录）。没有上传时火焰图中只有内核函数名
3. 网页上传 .tar.gz，任务列表中等待处理完成，查看火焰图、热点报告、瓶颈报告

任务详情中出现“版本不一致”警告，说明板子上的程序和符号表不是同一次编译，函数名可能错位。

## 排查

| 现象 | 处理 |
| --- | --- |
| 网页打不开 | `systemctl status lighttpd`；其他机器访问不了时检查防火墙：`sudo ufw allow 80/tcp` |
| 任务一直“排队中” | `systemctl status perf-web-worker.path`，`journalctl -u perf-web-worker.service` |
| 找不到 perf / perf 无法运行 | `sudo apt-get install linux-tools-generic linux-tools-$(uname -r)` 后重新执行 `setup.sh` |
| 函数名没有解析 | 确认已在网页上传符号表包，且与固件一致；查看任务的 gen_flame.log |

更多说明见 `/opt/perf-web/perfAnalyzer/README.md` 和 `/opt/perf-web/perfAnalyzer/web/README.md`。

## 生成安装包（在开发机上）

```sh
cd perfAnalyzer/package
./build_package.sh                                   # 默认：程序 + perf + ARM 工具链
./build_package.sh -t none                           # 不含工具链（约 20 MB）
```

输出在 `perfAnalyzer/dist/perf-web-bundle-<日期>.tar.gz`。

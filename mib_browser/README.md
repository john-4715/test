# 网页版 MIB 浏览器（lighttpd + net-snmp）

基于 lighttpd CGI 的网页版 MIB 浏览器。后端全部用 C++17 编写，通过调用 net-snmp 命令行工具实现 SNMP 操作，只依赖标准库和 POSIX 接口，不需要其他第三方库。

## 功能

- MIB 树：加载 net-snmp MIB 目录里所有 MIB 的节点，可按名字或 OID 搜索
- 节点详情：显示 `snmptranslate -Td` 的定义，包括类型、访问权限、描述
- SNMP 操作：Get、GetNext（可连续点击逐条前进）、Walk（v2c/v3 用 GETBULK）、表格视图（snmptable）、Set
- 支持 SNMP v1、v2c、v3（认证与加密）
- 结果名称自动翻译（如 `.1.3.6.1.2.1.1.5.0` 显示为 `sysName.0`），支持筛选和导出 CSV
- 支持深色模式和手机浏览器
- 系统信息面板：每秒显示服务器的系统时间，点击按钮可采样 CPU 使用率，并通过 snmptrap 上报
- Trap 查看页面（`/mib/#traps`）：实时显示 snmptrapd 收到的 trap，支持筛选、展开查看全部变量、发送测试 trap

操作技巧：
- 单击树节点选中；标量节点会自动补 `.0`，可直接点 Get
- 双击树节点会 Walk 整个子树
- 点击结果行，会把 OID 填回输入框，并在树中定位到该节点
- 在 OID 输入框里按 Enter 执行 Get

## 目录结构

```
mib_browser/
├── www/                     网页文件（安装时复制到 /var/www/html/mib）
│   ├── index.html
│   ├── style.css
│   ├── app.js               前端逻辑
│   └── cgi-bin/             编译生成的 CGI 程序（make 输出到这里）
│       ├── snmp.cgi
│       ├── sysinfo.cgi
│       └── traps.cgi
├── cgi-src/                 C++ 后端源码
│   ├── cgi_common.h/.cpp    公共库：JSON 读写、CGI 响应、URL 解码、带超时的子进程执行
│   ├── snmp.cpp             SNMP 查询后端：MIB 树、节点详情、Get/GetNext/Walk/表格/Set
│   ├── sysinfo.cpp          系统时间、CPU 使用率、snmptrap 上报
│   ├── traps.cpp            Trap 查看页面的后端：读取 trap 记录
│   ├── trap_recorder.cpp    由 snmptrapd 调用，把收到的 trap 记录成 JSON
│   ├── Makefile             编译和全部配置项
│   └── MIB-BROWSER-DEMO-MIB.txt   trap 的 MIB 定义
├── lighttpd/20-mib-browser.conf   lighttpd 配置片段
├── systemd/mib-browser-cpu-trap.service   定时上报 CPU 使用率的服务
├── install.sh               安装 / 卸载脚本
└── dev-server.sh            不安装、不需要 root 的本地测试服务器
```

## 安装

```sh
cd /home/hejr/test/mib_browser
sudo ./install.sh
```

脚本会做这些事：
1. 以普通用户身份执行 `make -C cgi-src`，编译 C++ 后端。
2. 把 `www/` 复制到 `/var/www/html/mib`。lighttpd 以 www-data 用户运行，读不到 `/home/hejr` 下的文件，所以要复制过去。
3. 把 `MIB-BROWSER-DEMO-MIB.txt` 安装到 net-snmp 的 MIB 目录，这样 MIB 树和结果中能显示 trap 节点的名字。
4. 把 `trap-recorder` 安装到 `/usr/local/lib/mib-browser/`，并创建 trap 记录目录 `/var/lib/mib-browser/`。
5. 修改 `snmptrapd.conf`：把 `forward default` 改为 `install.sh` 开头 `TRAP_FORWARD` 指定的地址（默认 `10.166.64.7`），并添加 `traphandle default /usr/local/lib/mib-browser/trap-recorder`。第一次修改前会把原配置备份为 `snmptrapd.conf.mib-browser.orig`，重复安装不会产生重复的配置行。
6. 重启 snmptrapd。
7. 把 `lighttpd/20-mib-browser.conf` 复制到 `/etc/lighttpd/conf-available/`，执行 `lighty-enable-mod cgi mib-browser`。
8. 检查配置（`lighttpd -tt`），然后重启 lighttpd。

完成后访问：`http://<服务器IP>/mib/`

修改代码后，再执行一次 `sudo ./install.sh` 就会更新。卸载：`sudo ./install.sh uninstall`（会去掉 snmptrapd.conf 中的 `traphandle`，转发地址保持不变）。

## 本地测试（不需要 root）

```sh
make -C cgi-src
./dev-server.sh 8080
```

然后访问 `http://localhost:8080/mib/`。这个服务直接使用当前目录的代码，只监听 127.0.0.1，按 Ctrl+C 退出。

## 配置

所有配置都在 `cgi-src/Makefile` 中，编译时写进程序：

| 配置 | 默认值 | 说明 |
| --- | --- | --- |
| `SNMP_BIN` | `/usr/bin/net-snmp/bin` | net-snmp 工具所在目录 |
| `ALLOWED_HOSTS` | `127.0.0.1 localhost ::1` | 允许查询的 SNMP 代理地址，空格分隔；设为空表示不限制 |
| `ALLOW_SET` | `1` | 是否允许 SET 操作（`0` 禁止） |
| `MAX_ROWS` | `5000` | Walk 最多返回的条数 |
| `CMD_TIMEOUT` | `30` | 单个 net-snmp 命令的最长执行时间（秒） |
| `TRAP_HOST` / `TRAP_PORT` / `TRAP_COMMUNITY` | `localhost` / `162` / `public` | CPU 使用率 trap 的接收方 |
| `REPORT_INTERVAL` | `60` | 定时上报 CPU 使用率的间隔（秒） |
| `TRAP_LOG` | `/var/lib/mib-browser/traps.jsonl` | trap 记录文件 |
| `RECORDER_PATH` | `/usr/local/lib/mib-browser/trap-recorder` | trap-recorder 的安装位置 |
| `SNMPTRAPD_CONF` | `/usr/bin/net-snmp/etc/snmptrapd.conf` | snmptrapd 配置文件（Trap 查看页面读取它来显示转发地址） |

trap 的转发地址不在 Makefile 里，而是在 `install.sh` 开头的 `TRAP_FORWARD` 中设置。

修改方法：直接编辑 Makefile 中的默认值，然后执行 `sudo ./install.sh`。安装脚本会重新编译，配置变化时 make 会自动重新编译所有程序。

例如要查询其他设备，把 Makefile 中的 `ALLOWED_HOSTS` 改成：

```make
ALLOWED_HOSTS   ?= 127.0.0.1 localhost ::1 192.168.0.10
```

页面上的团体名默认是 `public`（读）和 `private`（写），与当前 snmpd.conf 一致。

## 后端接口

### snmp.cgi：SNMP 查询

源码在 `cgi-src/snmp.cpp`。查询类请求都用 POST，请求体是 JSON；只读、不访问 SNMP 代理的 `tree`、`info` 也可以用 GET。

| op | 说明 | 调用的 net-snmp 工具 |
| --- | --- | --- |
| `tree` | MIB 树的全部节点（名字 + 数字 OID） | `snmptranslate -Tz` |
| `info` | 节点定义 | `snmptranslate -Td` |
| `get` / `getnext` | 读取一个变量 / 下一个变量 | `snmpget` / `snmpgetnext` |
| `walk` | 遍历子树，最多 `MAX_ROWS` 条 | `snmpbulkwalk`（v1 用 `snmpwalk`） |
| `table` | 按表格读取 | `snmptable` |
| `set` | 写入一个变量 | `snmpset` |

请求示例：

```sh
curl 'http://localhost/mib/cgi-bin/snmp.cgi?op=info&oid=sysDescr'
curl -H 'Content-Type: application/json' \
     -d '{"op":"get","host":"localhost","community":"public","oid":"sysDescr.0"}' \
     http://localhost/mib/cgi-bin/snmp.cgi
```

返回示例：

```json
{"rows": [{"oid": ".1.3.6.1.2.1.1.1.0", "type": "STRING", "value": "Linux ..."}], "warning": "", "elapsed": 0.034}
```

出错时返回 HTTP 400 和 `{"error": "错误信息"}`。

### sysinfo.cgi：系统时间与 CPU 使用率 trap

源码在 `cgi-src/sysinfo.cpp`。

| 请求 | 说明 |
| --- | --- |
| `GET  /mib/cgi-bin/sysinfo.cgi?op=time` | 系统时间、时区、毫秒时间戳、开机时长、主机名 |
| `GET  /mib/cgi-bin/sysinfo.cgi?op=cpu`  | CPU 使用率（采样 500 毫秒） |
| `POST /mib/cgi-bin/sysinfo.cgi?op=trap` | 采样 CPU 使用率，并发送 SNMPv2c trap。请求头必须是 `Content-Type: application/json`，防止其他网站伪造请求 |

示例：

```sh
curl 'http://localhost/mib/cgi-bin/sysinfo.cgi?op=time'
curl -H 'Content-Type: application/json' -d '{}' 'http://localhost/mib/cgi-bin/sysinfo.cgi?op=trap'
```

#### CPU 使用率的计算

读取两次 `/proc/stat` 第一行的 `cpu` 汇总数据，两次间隔 500 毫秒：

```
使用率 = 1 - (idle + iowait 的增量) / (所有字段的增量)
```

结果是所有 CPU 核的平均值，与 `top`、`vmstat` 的口径一致。

#### Trap 内容

trap 默认发送到 `udp:localhost:162`，使用 SNMPv2c、团体名 `public`，由本机的 snmptrapd 接收。OID 定义在 `MIB-BROWSER-DEMO-MIB.txt`，放在 net-snmp 预留给本地实验的 `netSnmpPlaypen`（.1.3.6.1.4.1.8072.9999.9999）节点下：

| 名称 | OID | 类型 | 内容 |
| --- | --- | --- | --- |
| demoCpuUsageNotification | ...9999.100.0.1 | NOTIFICATION-TYPE | trap 本身 |
| demoCpuUsage | ...9999.100.1.1 | Gauge32 | 使用率，单位 0.01%（1234 表示 12.34%） |
| demoCpuUsageText | ...9999.100.1.2 | DisplayString | 文本，如 `12.34%` |
| demoReportTime | ...9999.100.1.3 | DisplayString | 采样时的系统时间 |

正式产品应换成公司自己的企业号（1.3.6.1.4.1.<企业号>）。同时修改 `sysinfo.cpp` 中的 `OID_*` 常量和 MIB 文件。

修改 trap 的接收方：

```sh
make -C cgi-src TRAP_HOST=192.168.0.10 TRAP_PORT=162 TRAP_COMMUNITY=public
sudo ./install.sh
```

查看本机 snmptrapd 收到的 trap：

```sh
journalctl -u snmptrapd -f
```

snmptrapd 默认不加载示例 MIB，日志里会显示数字 OID。要显示名字，可以在 snmptrapd 的启动参数里加上 `-m +MIB-BROWSER-DEMO-MIB`，然后重启 snmptrapd。

#### 定时上报

`sysinfo.cgi` 不在 CGI 环境中运行时，会按命令行模式工作：

```sh
/var/www/html/mib/cgi-bin/sysinfo.cgi --time              # 输出系统时间
/var/www/html/mib/cgi-bin/sysinfo.cgi --trap              # 采样并上报一次，成功返回 0
/var/www/html/mib/cgi-bin/sysinfo.cgi --daemon [秒]       # 常驻运行，定时上报
```

`--daemon` 模式每隔一段时间上报一次，默认间隔是 Makefile 中的 `REPORT_INTERVAL`（60 秒），允许 5 ~ 86400 秒。上报的是**两次上报之间的平均 CPU 使用率**。它按固定节拍上报，不会因为每次上报的耗时而逐渐推迟；收到 SIGTERM/SIGINT 后退出。

`install.sh` 会安装并启动 systemd 服务 `mib-browser-cpu-trap`（`systemd/mib-browser-cpu-trap.service`），开机自动运行。服务以临时的非特权用户运行，不需要 root。

```sh
systemctl status mib-browser-cpu-trap        # 查看状态
journalctl -u mib-browser-cpu-trap -f        # 查看每次上报的结果
sudo systemctl stop mib-browser-cpu-trap     # 临时停止上报
sudo systemctl disable --now mib-browser-cpu-trap   # 停止并取消开机启动
```

修改上报间隔：把 `cgi-src/Makefile` 中的 `REPORT_INTERVAL` 改成需要的秒数，然后执行 `sudo ./install.sh`。

每次上报的 trap 都会被 snmptrapd 记录（Trap 查看页面可以看到），同时转发到 `TRAP_FORWARD` 指定的地址。

### traps.cgi：Trap 查看

源码在 `cgi-src/traps.cpp` 和 `cgi-src/trap_recorder.cpp`。工作流程：

```
发送方 --trap--> snmptrapd (udp:162) ──┬── 写入系统日志（journalctl -u snmptrapd）
                                       ├── forward：转发到 10.166.64.7
                                       └── traphandle：调用 trap-recorder
                                                 │ 追加一行 JSON
                                                 ▼
                                   /var/lib/mib-browser/traps.jsonl
                                                 │ 读取
                                                 ▼
                         traps.cgi  <── 网页每 3 秒请求一次新 trap
```

- `trap-recorder` 由 snmptrapd 以 root 身份调用，每个 trap 记录为一行 JSON，id 递增。写入时加文件锁，多个 trap 同时到达也不会交错。文件超过 2MB 时只保留后一半。
- 记录文件权限为 644，lighttpd（www-data）可以读取，但不能修改。网页上的“清空列表”只清空页面显示，不会删除服务器上的记录。
- `GET /mib/cgi-bin/traps.cgi?op=list&after=<id>&limit=<n>` 返回 id 大于 `after` 的 trap，最多 `limit` 条（默认 500）。同时返回 snmptrapd 的转发设置和记录器是否已配置。
- trap 中的 OID 由前端用 MIB 树翻译成名字。例如 snmptrapd 输出的 `NET-SNMP-MIB::netSnmpPlaypen.100.1.1` 会显示为 `demoCpuUsage`。

查看记录文件：

```sh
tail -f /var/lib/mib-browser/traps.jsonl
```

## 安全说明

- **访问控制**：页面本身没有登录功能，能打开页面的人就能对 `ALLOWED_HOSTS` 中的设备执行 SNMP 操作，包括 SET。如果服务器在不可信的网络上，建议用 lighttpd 的 `mod_auth` 加密码，或者把 Makefile 中的 `ALLOW_SET` 设为 `0`。
- **主机白名单**：默认只允许查询本机，避免网页被当作任意主机的 SNMP 代理。
- **命令注入**：后端用 `posix_spawn` 以参数列表方式调用 net-snmp，不经过 shell。OID、主机名、SET 类型都做了白名单校验，OID 前加 `--`，防止被当成命令行选项。
- **跨站请求**：SNMP 查询和 SET 只接受 `Content-Type: application/json` 的 POST 请求。其他网站上的普通表单无法发出这种请求，因此不能诱导浏览器执行 SET。
- **凭据可见**：团体名和 v3 密码会作为 net-snmp 的命令行参数传入，执行期间本机其他用户可以通过 `ps` 看到。浏览器只会记住地址、端口、版本等设置，不保存团体名和密码。

## 已知情况

- `GHOST-MIB.my` 有语法问题（`Undefined identifier: Time`），net-snmp 每次加载 MIB 时都会报警告。后端会过滤这类警告，不影响使用，但该 MIB 中有问题的节点不会出现在树里。

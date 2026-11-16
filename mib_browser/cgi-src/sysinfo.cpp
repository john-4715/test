// sysinfo.cpp - C++ 编写的 CGI 示例：获取系统时间、计算 CPU 使用率并通过 snmptrap 上报
//
// CGI 接口（URL：/mib/cgi-bin/sysinfo.cgi）：
//   GET  ?op=time   返回系统时间、时区、开机时长
//   GET  ?op=cpu    返回 CPU 使用率（采样 CPU_SAMPLE_MS 毫秒）
//   POST ?op=trap   计算 CPU 使用率并发送 SNMPv2c trap（请求头需为 Content-Type: application/json）
//
// 命令行模式：
//   sysinfo.cgi --time             输出系统时间
//   sysinfo.cgi --trap             采样 CPU 使用率并上报一次
//   sysinfo.cgi --daemon [秒]      常驻运行，每隔一段时间上报一次（默认 REPORT_INTERVAL 秒），
//                                  上报的是两次上报之间的平均 CPU 使用率。由 systemd 服务
//                                  mib-browser-cpu-trap.service 启动，收到 SIGTERM/SIGINT 后退出

#include "cgi_common.h"

#include <sys/sysinfo.h>
#include <unistd.h>

#include <csignal>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>

// ---------------- 配置（由 Makefile 通过 -D 传入） ----------------

#ifndef SNMP_BIN
#define SNMP_BIN "/usr/bin/net-snmp/bin"
#endif
#ifndef TRAP_HOST
#define TRAP_HOST "localhost"
#endif
#ifndef TRAP_PORT
#define TRAP_PORT 162
#endif
#ifndef TRAP_COMMUNITY
#define TRAP_COMMUNITY "public"
#endif
// --daemon 模式默认的上报间隔（秒）
#ifndef REPORT_INTERVAL
#define REPORT_INTERVAL 60
#endif

// CPU 使用率采样间隔（毫秒）
static const int CPU_SAMPLE_MS = 500;

// snmptrap 命令的最长执行时间（秒）
static const double TRAP_TIMEOUT = 10;

// Trap 使用的 OID，定义见 MIB-BROWSER-DEMO-MIB.txt
// netSnmpPlaypen(1.3.6.1.4.1.8072.9999.9999) 是 net-snmp 预留给本地实验的节点
static const char* OID_CPU_TRAP = ".1.3.6.1.4.1.8072.9999.9999.100.0.1";        // demoCpuUsageNotification
static const char* OID_CPU_USAGE = ".1.3.6.1.4.1.8072.9999.9999.100.1.1";       // demoCpuUsage，单位 0.01%
static const char* OID_CPU_USAGE_TEXT = ".1.3.6.1.4.1.8072.9999.9999.100.1.2";  // demoCpuUsageText
static const char* OID_REPORT_TIME = ".1.3.6.1.4.1.8072.9999.9999.100.1.3";     // demoReportTime

// ---------------- 系统时间 ----------------

static std::string formatTime(time_t t, const char* fmt)
{
    struct tm tmv;
    localtime_r(&t, &tmv);
    char buf[64];
    strftime(buf, sizeof(buf), fmt, &tmv);
    return buf;
}

static JsonObject getSystemTime()
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    time_t now = ts.tv_sec;

    struct sysinfo si;
    long uptime = (sysinfo(&si) == 0) ? si.uptime : -1;

    char host[256] = {0};
    gethostname(host, sizeof(host) - 1);

    char upbuf[64];
    snprintf(upbuf, sizeof(upbuf), "%ld 天 %02ld:%02ld:%02ld", uptime / 86400, uptime % 86400 / 3600,
             uptime % 3600 / 60, uptime % 60);

    return JsonObject()
        .add("time", formatTime(now, "%Y-%m-%d %H:%M:%S"))
        .add("timezone", formatTime(now, "%Z (UTC%z)"))
        .add("epochMs", static_cast<long long>(now) * 1000 + ts.tv_nsec / 1000000)
        .add("uptimeSec", static_cast<long long>(uptime))
        .add("uptime", upbuf)
        .add("hostname", host);
}

// ---------------- CPU 使用率 ----------------

struct CpuTimes {
    unsigned long long idle = 0;   // idle + iowait
    unsigned long long total = 0;  // 所有字段之和（不含 guest，guest 已计入 user）
};

// 读取 /proc/stat 第一行：cpu user nice system idle iowait irq softirq steal guest guest_nice
static bool readCpuTimes(CpuTimes& out)
{
    std::ifstream f("/proc/stat");
    std::string label;
    unsigned long long v[8] = {0};
    if (!(f >> label) || label != "cpu")
        return false;
    for (auto& x : v)
        if (!(f >> x))
            return false;
    out.idle = v[3] + v[4];
    out.total = 0;
    for (auto x : v)
        out.total += x;
    return true;
}

// 两次读数之间的 CPU 使用率（百分比）
static double usageBetween(const CpuTimes& a, const CpuTimes& b)
{
    unsigned long long total = b.total - a.total;
    unsigned long long idle = b.idle - a.idle;
    if (total == 0)
        return 0;
    return 100.0 * static_cast<double>(total - idle) / static_cast<double>(total);
}

// 采样两次计算这段时间内的 CPU 使用率（百分比），失败返回负数
static double sampleCpuUsage(int intervalMs)
{
    CpuTimes a, b;
    if (!readCpuTimes(a))
        return -1;
    std::this_thread::sleep_for(std::chrono::milliseconds(intervalMs));
    if (!readCpuTimes(b))
        return -1;
    return usageBetween(a, b);
}

// ---------------- snmptrap 上报 ----------------

// 发送一个 CPU 使用率 trap，usage 为百分比
static JsonObject sendCpuTrap(double usage, bool& ok, std::string& error)
{
    char text[32];
    snprintf(text, sizeof(text), "%.2f%%", usage);
    std::string hundredths = std::to_string(std::lround(usage * 100));
    std::string now = formatTime(time(nullptr), "%Y-%m-%d %H:%M:%S");
    std::string target = std::string("udp:") + TRAP_HOST + ":" + std::to_string(TRAP_PORT);

    // snmptrap -v 2c -c <community> <target> <uptime> <trapOID> [oid type value]...
    // uptime 传空字符串，由 snmptrap 自动填入本机 sysUpTime
    std::vector<std::string> args = {
        std::string(SNMP_BIN) + "/snmptrap", "-v", "2c", "-c", TRAP_COMMUNITY, target, "", OID_CPU_TRAP,
        OID_CPU_USAGE, "u", hundredths,
        OID_CPU_USAGE_TEXT, "s", text,
        OID_REPORT_TIME, "s", now,
    };
    ProcessResult r = runProcess(args, TRAP_TIMEOUT);
    std::string msg = cleanSnmpStderr(r.err + r.out);

    ok = (r.exitCode == 0 && !r.timedOut);
    if (r.timedOut)
        error = "snmptrap 执行超时";
    else if (!ok)
        error = "snmptrap 失败（返回码 " + std::to_string(r.exitCode) + "）" + (msg.empty() ? "" : "：" + msg);

    return JsonObject()
        .add("cpuUsage", usage, 2)
        .add("time", now)
        .add("target", target)
        .add("trapOid", OID_CPU_TRAP)
        .add("varbinds", JsonObject()
                             .add(OID_CPU_USAGE, "Gauge32: " + hundredths + "（单位 0.01%）")
                             .add(OID_CPU_USAGE_TEXT, std::string("STRING: ") + text)
                             .add(OID_REPORT_TIME, "STRING: " + now));
}

// 采样 CPU_SAMPLE_MS 毫秒的 CPU 使用率并上报一次（网页按钮和 --trap 使用）
static JsonObject sampleAndSendCpuTrap(bool& ok, std::string& error)
{
    double usage = sampleCpuUsage(CPU_SAMPLE_MS);
    if (usage < 0) {
        ok = false;
        error = "无法读取 /proc/stat";
        return JsonObject();
    }
    return sendCpuTrap(usage, ok, error);
}

// ---------------- 定时上报（--daemon） ----------------

static volatile sig_atomic_t g_stop = 0;

static void onStopSignal(int) { g_stop = 1; }

// 每 intervalSec 秒上报一次两次上报之间的平均 CPU 使用率，直到收到 SIGTERM/SIGINT
static int runDaemon(int intervalSec)
{
    struct sigaction sa = {};
    sa.sa_handler = onStopSignal;
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGINT, &sa, nullptr);

    std::string target = std::string("udp:") + TRAP_HOST + ":" + std::to_string(TRAP_PORT);
    std::cout << "开始定时上报 CPU 使用率：每 " << intervalSec << " 秒一次，发送到 " << target << std::endl;

    CpuTimes prev;
    if (!readCpuTimes(prev)) {
        std::cerr << "无法读取 /proc/stat" << std::endl;
        return 1;
    }

    // 按固定节拍上报：下一次时间点 = 上一次时间点 + 间隔，不会因为每次上报的耗时而逐渐推迟
    using Clock = std::chrono::steady_clock;
    const auto interval = std::chrono::seconds(intervalSec);
    auto next = Clock::now() + interval;

    while (!g_stop) {
        // 分段睡眠，收到停止信号后最多 200 毫秒内退出
        while (!g_stop && Clock::now() < next)
            std::this_thread::sleep_for(std::min<Clock::duration>(next - Clock::now(), std::chrono::milliseconds(200)));
        if (g_stop)
            break;
        // 如果某次上报耗时超过一个间隔（例如系统挂起后恢复），跳过错过的时间点，不连续补发
        next += interval;
        while (next <= Clock::now())
            next += interval;

        CpuTimes cur;
        if (!readCpuTimes(cur)) {
            std::cerr << "无法读取 /proc/stat" << std::endl;
            continue;
        }
        double usage = usageBetween(prev, cur);
        prev = cur;

        bool ok = false;
        std::string error;
        sendCpuTrap(usage, ok, error);
        char line[160];
        snprintf(line, sizeof(line), "CPU 使用率 %.2f%% -> %s：", usage, target.c_str());
        // 失败时不退出，下一个间隔继续重试；错误信息会出现在 systemd 日志中
        if (ok)
            std::cout << line << "已上报" << std::endl;
        else
            std::cerr << line << error << std::endl;
    }
    std::cout << "收到停止信号，退出" << std::endl;
    return 0;
}

// ---------------- 入口 ----------------

static void runCgi()
{
    std::string op = Params::fromQuery(getenvStr("QUERY_STRING")).get("op");

    if (op == "time") {
        respond("200 OK", getSystemTime());
    } else if (op == "cpu") {
        double usage = sampleCpuUsage(CPU_SAMPLE_MS);
        if (usage < 0)
            respondError("500 Internal Server Error", "无法读取 /proc/stat");
        else
            respond("200 OK", JsonObject().add("cpuUsage", usage, 2).add("sampleMs", CPU_SAMPLE_MS));
    } else if (op == "trap") {
        // 发送 trap 有副作用：只接受 JSON 类型的 POST，其他网站的表单无法伪造这种请求
        if (getenvStr("REQUEST_METHOD") != "POST" || !startsWith(getenvStr("CONTENT_TYPE"), "application/json")) {
            respondError("400 Bad Request", "op=trap 需要 POST 且 Content-Type 为 application/json");
            return;
        }
        bool ok = false;
        std::string error;
        JsonObject result = sampleAndSendCpuTrap(ok, error);
        if (ok)
            respond("200 OK", result.add("ok", true));
        else
            respond("502 Bad Gateway", result.add("error", error));
    } else {
        respondError("400 Bad Request", "未知操作，可用：op=time、op=cpu、op=trap");
    }
}

static int usage()
{
    std::cerr << "用法：sysinfo.cgi --time | --trap | --daemon [间隔秒数，默认 " << REPORT_INTERVAL << "]\n";
    return 2;
}

static int runCli(int argc, char** argv)
{
    std::string cmd = argc > 1 ? argv[1] : "";
    if (cmd == "--time") {
        std::cout << getSystemTime().str() << "\n";
        return 0;
    }
    if (cmd == "--trap") {
        bool ok = false;
        std::string error;
        JsonObject result = sampleAndSendCpuTrap(ok, error);
        if (!ok)
            result.add("error", error);
        std::cout << result.str() << "\n";
        return ok ? 0 : 1;
    }
    if (cmd == "--daemon") {
        long interval = REPORT_INTERVAL;
        if (argc > 2) {
            char* end = nullptr;
            interval = strtol(argv[2], &end, 10);
            if (*end != '\0')
                return usage();
        }
        if (interval < 5 || interval > 86400) {
            std::cerr << "上报间隔必须在 5 ~ 86400 秒之间\n";
            return 2;
        }
        return runDaemon(static_cast<int>(interval));
    }
    return usage();
}

int main(int argc, char** argv)
{
    // 由 Web 服务器调用时会设置 GATEWAY_INTERFACE，否则按命令行模式运行
    if (!getenvStr("GATEWAY_INTERFACE").empty()) {
        try {
            runCgi();
        } catch (const std::exception& e) {
            respondError("500 Internal Server Error", std::string("服务器内部错误：") + e.what());
        }
        return 0;
    }
    try {
        return runCli(argc, argv);
    } catch (const std::exception& e) {
        std::cerr << e.what() << "\n";
        return 1;
    }
}

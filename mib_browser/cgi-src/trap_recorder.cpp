// trap_recorder.cpp - 由 snmptrapd 的 traphandle 调用，把收到的 trap 记录成 JSON，供网页“Trap 查看”使用
//
// snmptrapd.conf 中配置：
//   traphandle default /usr/local/lib/mib-browser/trap-recorder
//
// snmptrapd 通过 stdin 传入一个 trap：
//   第 1 行：发送方主机名
//   第 2 行：传输地址，如 "UDP: [127.0.0.1]:53407->[127.0.0.1]:162"
//   之后每行一个变量："OID 值"，如 "IF-MIB::ifIndex.2 2"（值中如果有换行，续行不以 OID 开头）
//
// 每个 trap 追加为 TRAP_LOG 中的一行 JSON：
//   {"id": 1, "time": "...", "epochMs": ..., "host": "...", "transport": "...", "source": "...",
//    "uptime": "...", "trapOid": "...", "varbinds": [["OID", "值"], ...]}
// 文件超过 TRAP_LOG_MAX 字节时，只保留后一半。

#include "cgi_common.h"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <ctime>
#include <sstream>
#include <string>
#include <vector>

// ---------------- 配置（由 Makefile 通过 -D 传入） ----------------

#ifndef TRAP_LOG
#define TRAP_LOG "/var/lib/mib-browser/traps.jsonl"
#endif
#ifndef TRAP_LOG_MAX
#define TRAP_LOG_MAX (2 * 1024 * 1024)
#endif

// 防止异常的 trap 把记录文件撑大
static const size_t MAX_INPUT = 256 * 1024;
static const size_t MAX_VARBINDS = 200;
static const size_t MAX_VALUE = 4096;

// ---------------- 解析 ----------------

// 判断一行的第一个词是不是 OID：带模块名（IF-MIB::ifIndex.2）或数字形式（.1.3.6.1...）
static bool looksLikeOid(const std::string& token)
{
    if (token.find("::") != std::string::npos)
        return true;
    std::string t = (!token.empty() && token[0] == '.') ? token.substr(1) : token;
    if (t.empty() || t.find('.') == std::string::npos)
        return false;
    for (char c : t)
        if (!(isdigit(static_cast<unsigned char>(c)) || c == '.'))
            return false;
    return true;
}

static bool isOneOf(const std::string& oid, std::initializer_list<const char*> names)
{
    for (auto n : names)
        if (oid == n)
            return true;
    return false;
}

static std::string limit(const std::string& s)
{
    return s.size() <= MAX_VALUE ? s : s.substr(0, MAX_VALUE) + "…（已截断）";
}

// 从 "UDP: [127.0.0.1]:53407->[...]" 中取出发送方 IP
static std::string sourceAddress(const std::string& transport)
{
    size_t b = transport.find('['), e = transport.find(']');
    if (b != std::string::npos && e != std::string::npos && e > b)
        return transport.substr(b + 1, e - b - 1);
    return "";
}

static JsonObject parseTrap(const std::string& input)
{
    std::vector<std::string> lines;
    std::istringstream in(input);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        lines.push_back(line);
    }

    std::string host = lines.size() > 0 ? lines[0] : "";
    std::string transport = lines.size() > 1 ? lines[1] : "";

    std::vector<std::pair<std::string, std::string>> vbs;
    for (size_t i = 2; i < lines.size(); i++) {
        const std::string& l = lines[i];
        size_t sp = l.find(' ');
        std::string token = l.substr(0, sp);
        if (looksLikeOid(token))
            vbs.emplace_back(token, sp == std::string::npos ? "" : l.substr(sp + 1));
        else if (!vbs.empty())
            vbs.back().second += "\n" + l;  // 值中的换行
    }

    std::string uptime, trapOid;
    JsonArray varbinds;
    size_t count = 0;
    for (auto& [oid, value] : vbs) {
        if (isOneOf(oid, {"DISMAN-EVENT-MIB::sysUpTimeInstance", "SNMPv2-MIB::sysUpTime.0", ".1.3.6.1.2.1.1.3.0"})) {
            uptime = value;
        } else if (isOneOf(oid, {"SNMPv2-MIB::snmpTrapOID.0", ".1.3.6.1.6.3.1.1.4.1.0"})) {
            trapOid = value;
        } else if (count++ < MAX_VARBINDS) {
            varbinds.add(JsonArray().add(limit(oid)).add(limit(value)));
        }
    }

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tmv;
    localtime_r(&ts.tv_sec, &tmv);
    char timebuf[32];
    strftime(timebuf, sizeof(timebuf), "%Y-%m-%d %H:%M:%S", &tmv);

    return JsonObject()
        .add("time", timebuf)
        .add("epochMs", static_cast<long long>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000)
        .add("host", limit(host))
        .add("transport", limit(transport))
        .add("source", sourceAddress(transport))
        .add("uptime", limit(uptime))
        .add("trapOid", limit(trapOid))
        .add("varbinds", varbinds);
}

// ---------------- 写入记录文件 ----------------

// 读取文件最后一条完整记录的 id，文件不存在或为空时返回 0。
// needNewline 返回文件末尾是否缺少换行（上次写入被中断留下的半行），追加前需要先补换行
static long long lastId(int fd, bool& needNewline)
{
    needNewline = false;
    off_t size = lseek(fd, 0, SEEK_END);
    if (size <= 0)
        return 0;
    off_t start = size > 65536 ? size - 65536 : 0;
    std::string tail(static_cast<size_t>(size - start), '\0');
    if (pread(fd, &tail[0], tail.size(), start) != static_cast<ssize_t>(tail.size()))
        return 0;
    needNewline = tail.back() != '\n';

    // 从后往前找第一条完整的记录行，跳过被截断的半行
    static const char prefix[] = "{\"id\": ";
    std::istringstream in(tail);
    std::string line;
    long long id = 0;
    while (std::getline(in, line))
        if (startsWith(line, prefix) && !line.empty() && line.back() == '}')
            id = atoll(line.c_str() + sizeof(prefix) - 1);
    return id;
}

// 文件过大时只保留后一半（按整行截断），写临时文件后原子替换
static void rotateIfNeeded(const std::string& path)
{
    struct stat st;
    if (stat(path.c_str(), &st) != 0 || st.st_size <= TRAP_LOG_MAX)
        return;
    FILE* f = fopen(path.c_str(), "rb");
    if (!f)
        return;
    std::string data(static_cast<size_t>(st.st_size), '\0');
    size_t n = fread(&data[0], 1, data.size(), f);
    fclose(f);
    data.resize(n);

    size_t cut = data.find('\n', data.size() / 2);
    if (cut == std::string::npos)
        return;
    std::string tmp = path + ".tmp";
    FILE* out = fopen(tmp.c_str(), "wb");
    if (!out)
        return;
    fwrite(data.data() + cut + 1, 1, data.size() - cut - 1, out);
    fclose(out);
    chmod(tmp.c_str(), 0644);
    rename(tmp.c_str(), path.c_str());
}

int main()
{
    umask(022);

    std::string input;
    char buf[8192];
    size_t n;
    // 读完全部输入（避免 snmptrapd 写入时遇到管道关闭），只保留前 MAX_INPUT 字节
    while ((n = fread(buf, 1, sizeof(buf), stdin)) > 0)
        if (input.size() < MAX_INPUT)
            input.append(buf, n);

    JsonObject record = parseTrap(input);

    std::string path = TRAP_LOG;
    std::string dir = path.substr(0, path.rfind('/'));
    mkdir(dir.c_str(), 0755);  // 已存在时忽略

    // 用单独的锁文件串行化写入，避免并发的 trap 记录交错或 id 重复
    int lock = open((path + ".lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    if (lock < 0 || flock(lock, LOCK_EX) != 0) {
        perror("trap-recorder: lock");
        return 0;  // 不影响 snmptrapd 的其他处理
    }

    int fd = open(path.c_str(), O_CREAT | O_RDWR | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) {
        perror("trap-recorder: open");
        return 0;
    }
    // id 放在最前面，traps.cgi 只看行首就能按 id 筛选
    bool needNewline = false;
    long long id = lastId(fd, needNewline) + 1;
    std::string line = (needNewline ? "\n" : "") + std::string("{\"id\": ") + std::to_string(id) + ", " +
                       record.str().substr(1) + "\n";
    if (write(fd, line.data(), line.size()) != static_cast<ssize_t>(line.size()))
        perror("trap-recorder: write");
    close(fd);

    rotateIfNeeded(path);
    close(lock);
    return 0;
}

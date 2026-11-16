// snmp.cpp - 网页版 MIB 浏览器的 CGI 后端（C++ 实现）
//
// 通过调用 net-snmp 命令行工具实现 SNMP 操作，前端用 JSON 请求：
//   GET  ?op=tree                          返回 MIB 树（名字 + 数字 OID）
//   GET  ?op=info&oid=...                  节点详情（snmptranslate -Td）
//   POST {"op": "info",    "oid": ...}
//   POST {"op": "get",     ...target, "oid"}
//   POST {"op": "getnext", ...target, "oid"}
//   POST {"op": "walk",    ...target, "oid"}
//   POST {"op": "table",   ...target, "oid"}
//   POST {"op": "set",     ...target, "oid", "type", "value"}
//
// 所有命令都以参数列表方式执行（不经过 shell），OID/主机名等输入均做白名单校验。
// 配置项（SNMP_BIN、ALLOWED_HOSTS、ALLOW_SET 等）在 Makefile 中设置。

#include "cgi_common.h"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <set>
#include <sstream>

// ---------------- 配置（由 Makefile 通过 -D 传入） ----------------

#ifndef SNMP_BIN
#define SNMP_BIN "/usr/bin/net-snmp/bin"
#endif
// 允许访问的 SNMP 代理地址，空格分隔；为空字符串表示不限制（不建议）
#ifndef ALLOWED_HOSTS
#define ALLOWED_HOSTS "127.0.0.1 localhost ::1"
#endif
#ifndef ALLOW_SET
#define ALLOW_SET 1
#endif
// walk 最多返回的条数，防止整棵树遍历时浏览器卡死
#ifndef MAX_ROWS
#define MAX_ROWS 5000
#endif
// 单个命令的最长执行时间（秒）
#ifndef CMD_TIMEOUT
#define CMD_TIMEOUT 30
#endif

// ---------------- 输入校验 ----------------

static const std::set<std::string> SET_TYPES = {"i", "u", "t", "a", "o", "s", "x", "d", "b"};
static const std::set<std::string> AUTH_PROTOS = {"MD5", "SHA", "SHA-224", "SHA-256", "SHA-384", "SHA-512"};
static const std::set<std::string> PRIV_PROTOS = {"DES", "AES", "AES-192", "AES-256"};
static const std::set<std::string> SEC_LEVELS = {"noAuthNoPriv", "authNoPriv", "authPriv"};

static bool allCharsIn(const std::string& s, const char* extra, bool alnum, bool hexOnly = false)
{
    for (unsigned char c : s) {
        bool ok = strchr(extra, c) != nullptr && c != '\0';
        if (alnum && isalnum(c))
            ok = true;
        if (hexOnly && isxdigit(c))
            ok = true;
        if (!ok)
            return false;
    }
    return true;
}

static std::set<std::string> allowedHosts()
{
    std::set<std::string> hosts;
    std::istringstream in(ALLOWED_HOSTS);
    std::string h;
    while (in >> h)
        hosts.insert(h);
    return hosts;
}

static std::string tool(const char* name) { return std::string(SNMP_BIN) + "/" + name; }

static std::string checkOid(const std::string& raw)
{
    std::string oid = trim(raw);
    if (oid.empty() || oid.size() > 256 || !allCharsIn(oid, "_.:-", true) || oid[0] == '-')
        throw RequestError("OID 格式不正确：'" + oid + "'");
    return oid;
}

// 严格解析数字：整个字符串（允许首尾空白）都必须是数字
static bool parseLong(const std::string& s, long& out)
{
    std::string t = trim(s);
    if (t.empty())
        return false;
    char* end = nullptr;
    errno = 0;
    out = strtol(t.c_str(), &end, 10);
    return errno == 0 && *end == '\0';
}

static bool parseDouble(const std::string& s, double& out)
{
    std::string t = trim(s);
    if (t.empty())
        return false;
    char* end = nullptr;
    errno = 0;
    out = strtod(t.c_str(), &end);
    return errno == 0 && *end == '\0';
}

// 根据请求生成认证参数和目标地址
static std::vector<std::string> targetArgs(const Params& req, std::string& target)
{
    std::string host = trim(req.get("host"));
    std::string transport;
    if (!host.empty() && host.size() <= 253 && allCharsIn(host, ".-", true))
        transport = "udp:" + host;
    else if (host.size() >= 2 && host.size() <= 39 && allCharsIn(host, ":", false, true) &&
             host.find(':') != std::string::npos)
        transport = "udp6:[" + host + "]";
    else
        throw RequestError("主机地址格式不正确");

    auto hosts = allowedHosts();
    if (!hosts.empty() && !hosts.count(host))
        throw RequestError("不允许访问该主机：" + host + "（可在 Makefile 的 ALLOWED_HOSTS 中添加）");

    long port, retries;
    double timeout;
    if (!parseLong(req.get("port", "161"), port) || !parseDouble(req.get("timeout", "2"), timeout) ||
        !parseLong(req.get("retries", "1"), retries))
        throw RequestError("端口、超时或重试次数不是数字");
    if (!(port >= 1 && port <= 65535 && timeout >= 0.1 && timeout <= 10 && retries >= 0 && retries <= 5))
        throw RequestError("端口、超时或重试次数超出范围");

    char tbuf[32];
    snprintf(tbuf, sizeof(tbuf), "%g", timeout);
    std::vector<std::string> args = {"-t", tbuf, "-r", std::to_string(retries)};

    std::string version = req.get("version", "2c");
    if (version == "1" || version == "2c") {
        std::string community = req.get("community", "public");
        if (community.empty())
            throw RequestError("团体名不能为空");
        args.insert(args.end(), {"-v", version, "-c", community});
    } else if (version == "3") {
        std::string user = req.get("user");
        std::string level = req.get("level", "noAuthNoPriv");
        if (user.empty() || !SEC_LEVELS.count(level))
            throw RequestError("SNMPv3 需要用户名和正确的安全级别");
        args.insert(args.end(), {"-v", "3", "-u", user, "-l", level});
        if (level == "authNoPriv" || level == "authPriv") {
            std::string proto = req.get("authProto", "SHA");
            if (!AUTH_PROTOS.count(proto) || req.get("authPass").empty())
                throw RequestError("请填写认证协议和认证密码");
            args.insert(args.end(), {"-a", proto, "-A", req.get("authPass")});
        }
        if (level == "authPriv") {
            std::string proto = req.get("privProto", "AES");
            if (!PRIV_PROTOS.count(proto) || req.get("privPass").empty())
                throw RequestError("请填写加密协议和加密密码");
            args.insert(args.end(), {"-x", proto, "-X", req.get("privPass")});
        }
    } else {
        throw RequestError("不支持的 SNMP 版本");
    }

    target = transport + ":" + std::to_string(port);
    return args;
}

// ---------------- 执行与解析 ----------------

// 拼接命令：tool -m ALL [选项...] [认证参数...] target -- [参数...]
static std::vector<std::string> buildCmd(const char* name, std::vector<std::string> opts,
                                         const std::vector<std::string>& auth, const std::string& target,
                                         const std::vector<std::string>& positional)
{
    std::vector<std::string> cmd = {tool(name), "-m", "ALL"};
    cmd.insert(cmd.end(), opts.begin(), opts.end());
    cmd.insert(cmd.end(), auth.begin(), auth.end());
    cmd.push_back(target);
    cmd.push_back("--");  // 之后的参数不会被当作选项，防止以 - 开头的值被误解析
    cmd.insert(cmd.end(), positional.begin(), positional.end());
    return cmd;
}

static ProcessResult run(const std::vector<std::string>& cmd)
{
    ProcessResult r = runProcess(cmd, CMD_TIMEOUT);
    if (r.timedOut)
        throw RequestError("命令执行超时（" + std::to_string(CMD_TIMEOUT) + " 秒）");
    r.err = cleanSnmpStderr(r.err);
    return r;
}

static std::vector<std::string> splitLines(const std::string& text)
{
    std::vector<std::string> lines;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        lines.push_back(line);
    }
    return lines;
}

static std::vector<std::string> split(const std::string& s, char sep)
{
    std::vector<std::string> parts;
    size_t start = 0, pos;
    while ((pos = s.find(sep, start)) != std::string::npos) {
        parts.push_back(s.substr(start, pos - start));
        start = pos + 1;
    }
    parts.push_back(s.substr(start));
    return parts;
}

// 一条变量的开头：".1.3.6... = TYPE: value"
static bool matchVarbind(const std::string& line, std::string& oid, std::string& rest)
{
    if (line.size() < 2 || line[0] != '.')
        return false;
    size_t eq = line.find(" = ");
    if (eq == std::string::npos || eq < 2)
        return false;
    oid = line.substr(0, eq);
    if (!allCharsIn(oid.substr(1), "0123456789.", false))
        return false;
    rest = line.substr(eq + 3);
    return true;
}

// 解析 -On 输出为 [{oid, type, value}]，处理跨行的值
static JsonArray parseVarbinds(const std::vector<std::string>& lines, size_t* count = nullptr)
{
    std::vector<std::pair<std::string, std::string>> rows;
    for (const auto& line : lines) {
        std::string oid, rest;
        if (matchVarbind(line, oid, rest))
            rows.emplace_back(oid, rest);
        else if (!rows.empty())
            rows.back().second += "\n" + line;
    }

    JsonArray result;
    for (auto& [oid, raw] : rows) {
        // "TYPE: value"，TYPE 以字母开头，只含字母、数字、空格和 -
        std::string type, value = raw;
        size_t colon = raw.find(": ");
        if (colon != std::string::npos && colon > 0 && isalpha(static_cast<unsigned char>(raw[0])) &&
            allCharsIn(raw.substr(0, colon), " -", true)) {
            type = raw.substr(0, colon);
            value = raw.substr(colon + 2);
        }
        result.add(JsonObject().add("oid", oid).add("type", type).add("value", value));
    }
    if (count)
        *count = rows.size();
    return result;
}

// ---------------- 各操作 ----------------

static JsonObject snmpQuery(const char* name, const Params& req)
{
    std::string target;
    auto auth = targetArgs(req, target);
    std::string oid = checkOid(req.get("oid"));
    ProcessResult r = run(buildCmd(name, {"-On"}, auth, target, {oid}));
    size_t n = 0;
    JsonArray rows = parseVarbinds(splitLines(r.out), &n);
    if (r.exitCode != 0 && n == 0)
        throw RequestError(!r.err.empty() ? r.err : "命令执行失败（返回码 " + std::to_string(r.exitCode) + "）");
    return JsonObject().add("rows", rows).add("warning", r.exitCode != 0 ? r.err : "");
}

static JsonObject opWalk(const Params& req)
{
    std::string target;
    auto auth = targetArgs(req, target);
    std::string oid = checkOid(req.get("oid"));
    // v2c/v3 用 GETBULK 遍历，速度比逐条 GETNEXT 快很多
    const char* name = req.get("version") == "1" ? "snmpwalk" : "snmpbulkwalk";

    // 逐行读取，超过 MAX_ROWS 时终止进程，避免遍历整棵树时返回过多数据
    std::vector<std::string> lines;
    std::string partial;
    long count = 0;
    bool truncated = false;
    auto takeLine = [&](std::string line) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (startsWith(line, ".") && ++count > MAX_ROWS) {
            truncated = true;
            return false;
        }
        lines.push_back(line);
        return true;
    };
    ProcessResult r = runProcess(buildCmd(name, {"-On"}, auth, target, {oid}), CMD_TIMEOUT,
                                 [&](const std::string& chunk) {
                                     partial += chunk;
                                     size_t nl;
                                     while ((nl = partial.find('\n')) != std::string::npos) {
                                         std::string line = partial.substr(0, nl);
                                         partial.erase(0, nl + 1);
                                         if (!takeLine(line))
                                             return false;
                                     }
                                     return true;
                                 });
    if (!truncated && !partial.empty())
        takeLine(partial);
    if (r.timedOut)
        truncated = true;

    std::string err = cleanSnmpStderr(r.err);
    size_t n = 0;
    JsonArray rows = parseVarbinds(lines, &n);
    if (r.exitCode != 0 && r.exitCode != -9 && n == 0)
        throw RequestError(!err.empty() ? err : "walk 失败");
    return JsonObject()
        .add("rows", rows)
        .add("truncated", truncated)
        .add("limit", MAX_ROWS)
        .add("warning", err);
}

static JsonObject opTable(const Params& req)
{
    std::string target;
    auto auth = targetArgs(req, target);
    std::string oid = checkOid(req.get("oid"));
    const char sep = '\x1f';
    ProcessResult r = run(buildCmd("snmptable", {"-Ci", "-Cf", std::string(1, sep)}, auth, target, {oid}));
    if (r.exitCode != 0)
        throw RequestError(!r.err.empty() ? r.err : "snmptable 失败");

    std::vector<std::string> lines;
    for (auto& l : splitLines(r.out))
        if (l.find(sep) != std::string::npos)
            lines.push_back(l);
    if (lines.empty()) {
        std::string msg = trim(r.out);
        if (msg.empty())
            msg = !r.err.empty() ? r.err : "没有数据，或该节点不是表";
        throw RequestError(msg);
    }

    JsonArray columns, rows;
    for (auto& c : split(lines[0], sep))
        columns.add(c);
    for (size_t i = 1; i < lines.size(); i++) {
        JsonArray row;
        for (auto& c : split(lines[i], sep))
            row.add(c);
        rows.add(row);
    }
    return JsonObject().add("columns", columns).add("rows", rows).add("warning", r.err);
}

static JsonObject opSet(const Params& req)
{
    if (!ALLOW_SET)
        throw RequestError("SET 操作已在服务端关闭（Makefile 中的 ALLOW_SET）");
    std::string vtype = req.get("type");
    if (!SET_TYPES.count(vtype))
        throw RequestError("不支持的值类型：'" + vtype + "'");
    std::string value = req.get("value");
    if (value.size() > 4096 || value.find('\n') != std::string::npos)
        throw RequestError("值过长或包含换行");
    std::string target;
    auto auth = targetArgs(req, target);
    std::string oid = checkOid(req.get("oid"));
    ProcessResult r = run(buildCmd("snmpset", {"-On"}, auth, target, {oid, vtype, value}));
    if (r.exitCode != 0) {
        std::string msg = !r.err.empty() ? r.err : trim(r.out);
        throw RequestError(!msg.empty() ? msg : "SET 失败");
    }
    return JsonObject().add("rows", parseVarbinds(splitLines(r.out)));
}

static std::string stripQuotes(const std::string& s)
{
    size_t b = s.find_first_not_of('"'), e = s.find_last_not_of('"');
    return b == std::string::npos ? "" : s.substr(b, e - b + 1);
}

static JsonObject opTree(const Params&)
{
    ProcessResult r = run({tool("snmptranslate"), "-m", "ALL", "-Tz"});
    JsonArray nodes;
    for (auto& line : splitLines(r.out)) {
        std::vector<std::string> parts;
        for (auto& p : split(line, '\t'))
            if (!p.empty())
                parts.push_back(p);
        if (parts.size() == 2)
            nodes.add(JsonArray().add(stripQuotes(parts[0])).add(stripQuotes(parts[1])));
    }
    if (nodes.empty())
        throw RequestError(!r.err.empty() ? r.err : "无法读取 MIB 树");
    return JsonObject().add("nodes", nodes);
}

static JsonObject opInfo(const Params& req)
{
    std::string oid = checkOid(req.get("oid"));
    auto translate = [&](const char* flag) {
        return run({tool("snmptranslate"), "-m", "ALL", "-IR", flag, "--", oid});
    };
    ProcessResult detail = translate("-Td");
    if (detail.exitCode != 0)
        throw RequestError(!detail.err.empty() ? detail.err : "未知的 OID");
    return JsonObject()
        .add("oid", trim(translate("-On").out))
        .add("name", trim(translate("-OS").out))
        .add("detail", trim(detail.out));
}

// ---------------- 入口 ----------------

static Params readRequest()
{
    std::string method = getenvStr("REQUEST_METHOD");
    if (method.empty())
        method = "GET";
    if (method == "GET") {
        Params req = Params::fromQuery(getenvStr("QUERY_STRING"));
        // GET 只允许不访问代理、不改数据的操作
        std::string op = req.get("op");
        if (op != "tree" && op != "info")
            throw RequestError("该操作只能用 POST");
        return req;
    }
    if (method == "POST") {
        // 要求 JSON 请求体：跨站表单无法发送 application/json，可防止被别的网页诱导执行 SET
        if (!startsWith(getenvStr("CONTENT_TYPE"), "application/json"))
            throw RequestError("请求必须是 application/json");
        long length = 0;
        std::string cl = getenvStr("CONTENT_LENGTH");
        if (!cl.empty() && !parseLong(cl, length))
            throw RequestError("请求长度不正确");
        if (length > 65536)
            throw RequestError("请求过大");
        std::string body(length > 0 ? length : 0, '\0');
        if (length > 0) {
            std::cin.read(&body[0], length);
            body.resize(std::cin.gcount());
        }
        return Params::fromJson(body);
    }
    throw RequestError("不支持的请求方法");
}

int main()
{
    using Clock = std::chrono::steady_clock;
    try {
        Params req = readRequest();
        std::string op = req.get("op");
        auto start = Clock::now();
        JsonObject result;
        if (op == "tree") result = opTree(req);
        else if (op == "info") result = opInfo(req);
        else if (op == "get") result = snmpQuery("snmpget", req);
        else if (op == "getnext") result = snmpQuery("snmpgetnext", req);
        else if (op == "walk") result = opWalk(req);
        else if (op == "table") result = opTable(req);
        else if (op == "set") result = opSet(req);
        else throw RequestError("未知操作：" + (req.has("op") ? "'" + op + "'" : std::string("None")));
        double elapsed = std::chrono::duration<double>(Clock::now() - start).count();
        respond("200 OK", result.add("elapsed", elapsed, 3));
    } catch (const RequestError& e) {
        respondError("400 Bad Request", e.what());
    } catch (const std::exception& e) {  // 兜底，避免 CGI 输出不完整的响应
        respondError("500 Internal Server Error", std::string("服务器内部错误：") + e.what());
    }
    return 0;
}

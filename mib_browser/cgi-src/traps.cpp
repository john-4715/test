// traps.cpp - “Trap 查看”页面的 CGI 后端：读取 trap-recorder 写下的记录
//
//   GET ?op=list&after=<id>&limit=<n>
//     返回 id 大于 after 的 trap（按 id 从小到大，最多 limit 条，取最新的），以及 snmptrapd 的配置状态：
//     {"traps": [...], "lastId": 123, "total": 456, "logExists": true,
//      "config": {"path": "...", "readable": true, "forward": ["default -> 10.166.64.7"], "recorder": true}}

#include "cgi_common.h"

#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

// ---------------- 配置（由 Makefile 通过 -D 传入） ----------------

#ifndef TRAP_LOG
#define TRAP_LOG "/var/lib/mib-browser/traps.jsonl"
#endif
#ifndef SNMPTRAPD_CONF
#define SNMPTRAPD_CONF "/usr/bin/net-snmp/etc/snmptrapd.conf"
#endif
#ifndef RECORDER_PATH
#define RECORDER_PATH "/usr/local/lib/mib-browser/trap-recorder"
#endif

static const long DEFAULT_LIMIT = 500;
static const long MAX_LIMIT = 2000;

// 读取 snmptrapd.conf，找出转发设置和是否配置了 trap-recorder
static JsonObject trapdConfig()
{
    JsonObject cfg;
    cfg.add("path", SNMPTRAPD_CONF);
    std::ifstream f(SNMPTRAPD_CONF);
    if (!f) {
        cfg.add("readable", false);
        return cfg;
    }
    JsonArray forward;
    bool recorder = false;
    std::string line;
    while (std::getline(f, line)) {
        std::string t = trim(line);
        if (t.empty() || t[0] == '#')
            continue;
        std::istringstream in(t);
        std::string key, what, target;
        in >> key >> what >> target;
        if (key == "forward")
            forward.add(what + " -> " + target);
        else if (key == "traphandle" && t.find(RECORDER_PATH) != std::string::npos)
            recorder = true;
    }
    return cfg.add("readable", true).add("forward", forward).add("recorder", recorder);
}

static long paramLong(const Params& p, const char* key, long def)
{
    std::string v = p.get(key);
    if (v.empty())
        return def;
    char* end = nullptr;
    long n = strtol(v.c_str(), &end, 10);
    if (*end != '\0')
        throw RequestError(std::string("参数不是数字：") + key);
    return n;
}

int main()
{
    try {
        if (getenvStr("REQUEST_METHOD") != "GET")
            throw RequestError("只支持 GET");
        Params req = Params::fromQuery(getenvStr("QUERY_STRING"));
        if (req.get("op") != "list")
            throw RequestError("未知操作，可用：op=list");
        long after = paramLong(req, "after", 0);
        long limit = paramLong(req, "limit", DEFAULT_LIMIT);
        if (limit < 1 || limit > MAX_LIMIT)
            limit = MAX_LIMIT;

        std::ifstream f(TRAP_LOG);
        bool exists = static_cast<bool>(f);
        std::vector<std::string> picked;
        long long lastId = 0, total = 0;
        std::string line;
        static const char prefix[] = "{\"id\": ";
        while (exists && std::getline(f, line)) {
            // 只接受完整的记录行（正在写入的半行会被跳过）
            if (!startsWith(line, prefix) || line.back() != '}')
                continue;
            long long id = atoll(line.c_str() + sizeof(prefix) - 1);
            total++;
            lastId = id > lastId ? id : lastId;
            if (id > after)
                picked.push_back(line);
        }
        if (static_cast<long>(picked.size()) > limit)
            picked.erase(picked.begin(), picked.end() - limit);

        JsonArray traps;
        for (auto& l : picked)
            traps.addRaw(l);
        respond("200 OK", JsonObject()
                              .add("traps", traps)
                              .add("lastId", lastId)
                              .add("total", total)
                              .add("logExists", exists)
                              .add("logPath", TRAP_LOG)
                              .add("config", trapdConfig()));
    } catch (const RequestError& e) {
        respondError("400 Bad Request", e.what());
    } catch (const std::exception& e) {
        respondError("500 Internal Server Error", std::string("服务器内部错误：") + e.what());
    }
    return 0;
}

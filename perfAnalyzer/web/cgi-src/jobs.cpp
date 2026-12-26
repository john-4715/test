// jobs.cpp - 任务列表、结果文件、删除任务（jobs.cgi）
//
// GET  jobs.cgi?op=list                         所有任务（排队中 + 已处理，新的在前）和上传的符号表状态
// GET  jobs.cgi?op=file&id=<id>&name=<文件名>     读取结果文件（只允许白名单中的文件名）
//                                    [&download=1] 以附件形式下载
// POST jobs.cgi  {"op":"delete","id":"<id>"}     删除任务（处理中的任务不能删除）
// POST jobs.cgi  {"op":"clear"}                 清空：删除除处理中以外的所有任务（含排队中的）
//
// 任务目录由 worker 写入：<数据目录>/jobs/<id>/{meta.json,status.json,out/...}；
// 排队中的任务在 <数据目录>/incoming/<id>/，只有 meta.json 和 upload.tar.gz。

#include "cgi_common.h"
#include "perfweb.h"

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <iostream>

#ifndef MAX_UPLOAD_MB
#define MAX_UPLOAD_MB 1024
#endif
#ifndef MAX_SYMFS_MB
#define MAX_SYMFS_MB 256
#endif

struct OutFile {
    const char* name;
    const char* type;
};

// 允许读取的结果文件（都在 jobs/<id>/out/ 下）
static const OutFile OUT_FILES[] = {
    {"flame.svg", "image/svg+xml"},
    {"flame_mem.svg", "image/svg+xml"},
    {"flame_offcpu.svg", "image/svg+xml"},
    {"perf_report.md", "text/markdown; charset=utf-8"},
    {"bottleneck_report.md", "text/markdown; charset=utf-8"},
    {"offcpu_report.md", "text/markdown; charset=utf-8"},
    {"except_report.md", "text/markdown; charset=utf-8"},
    {"info.txt", "text/plain; charset=utf-8"},
    {"gen_flame.log", "text/plain; charset=utf-8"},
    {"gen_flame_mem.log", "text/plain; charset=utf-8"},
    {"gen_flame_offcpu.log", "text/plain; charset=utf-8"},
    {"worker.log", "text/plain; charset=utf-8"},
};

static std::vector<std::string> listIds(const std::string& dir)
{
    std::vector<std::string> ids;
    DIR* d = opendir(dir.c_str());
    if (!d)
        return ids;
    while (struct dirent* e = readdir(d)) {
        std::string n = e->d_name;
        if (validJobId(n) && isDir(dir + "/" + n))
            ids.push_back(n);
    }
    closedir(d);
    return ids;
}

static void opList()
{
    std::string base = dataDir();
    std::vector<std::pair<std::string, std::string>> items;  // (id, json)

    for (const auto& id : listIds(base + "/incoming")) {
        std::string dir = base + "/incoming/" + id;
        items.push_back({id, "{\"id\": " + jsonString(id) + ", \"meta\": " +
                                 rawObject(dir + "/meta.json", "{}") +
                                 ", \"status\": {\"state\": \"queued\", \"step\": \"等待处理\"}}"});
    }
    for (const auto& id : listIds(base + "/jobs")) {
        std::string dir = base + "/jobs/" + id;
        items.push_back({id, "{\"id\": " + jsonString(id) + ", \"meta\": " +
                                 rawObject(dir + "/meta.json", "{}") + ", \"status\": " +
                                 rawObject(dir + "/status.json",
                                           "{\"state\": \"queued\", \"step\": \"等待处理\"}") +
                                 "}"});
    }
    std::sort(items.begin(), items.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });

    JsonArray arr;
    for (const auto& it : items)
        arr.addRaw(it.second);
    // 符号表状态也一起返回，页面只需轮询这一个接口
    std::cout << "Status: 200 OK\r\nContent-Type: application/json; charset=utf-8\r\n"
              << "Cache-Control: no-store\r\n\r\n"
              << "{\"jobs\": " << arr.str() << ", \"maxUploadMb\": " << MAX_UPLOAD_MB
              << ", \"maxSymfsMb\": " << MAX_SYMFS_MB << ", \"symfs\": " << symfsStateJson() << "}";
}

static void opFile(const Params& q)
{
    std::string id = q.get("id"), name = q.get("name");
    if (!validJobId(id))
        throw RequestError("任务 ID 不正确");
    const OutFile* of = nullptr;
    for (const auto& f : OUT_FILES)
        if (name == f.name)
            of = &f;
    if (!of)
        throw RequestError("不允许读取的文件：" + name);

    std::string path = dataDir() + "/jobs/" + id + "/out/" + name;
    if (!isFile(path)) {
        respondError("404 Not Found", "文件不存在：" + name);
        return;
    }
    FILE* f = fopen(path.c_str(), "rb");
    if (!f)
        throw std::runtime_error("无法读取 " + name);
    struct stat st;
    fstat(fileno(f), &st);

    std::cout << "Status: 200 OK\r\n"
              << "Content-Type: " << of->type << "\r\n"
              << "Content-Length: " << st.st_size << "\r\n"
              << "Cache-Control: no-cache\r\n"
              << "X-Content-Type-Options: nosniff\r\n";
    if (q.get("download") == "1")
        std::cout << "Content-Disposition: attachment; filename=\"" << id << "-" << name << "\"\r\n";
    std::cout << "\r\n";
    std::cout.flush();

    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
        fwrite(buf, 1, n, stdout);
    fclose(f);
    fflush(stdout);
}

static void opDelete(const Params& p)
{
    std::string id = p.get("id");
    if (!validJobId(id))
        throw RequestError("任务 ID 不正确");
    std::string base = dataDir();

    std::string queued = base + "/incoming/" + id;
    std::string done = base + "/jobs/" + id;
    if (isDir(queued)) {
        if (!removeTree(queued))
            throw std::runtime_error("删除失败（worker 可能正在接手该任务），请稍后再试");
    } else if (isDir(done)) {
        std::string status = readFile(done + "/status.json", 64 * 1024);
        if (status.find("\"running\"") != std::string::npos) {
            respondError("409 Conflict", "任务正在处理，完成后才能删除");
            return;
        }
        if (!removeTree(done))
            throw std::runtime_error("删除失败，请检查 " + done + " 的权限");
    } else {
        respondError("404 Not Found", "任务不存在");
        return;
    }
    respond("200 OK", JsonObject().add("ok", true));
}

static bool isRunning(const std::string& jobDir)
{
    return readFile(jobDir + "/status.json", 64 * 1024).find("\"running\"") != std::string::npos;
}

static void opClear()
{
    std::string base = dataDir();
    int deleted = 0, running = 0, failed = 0;
    // 排队中的任务（worker 可能恰好在接手，删除失败的计入 failed）
    for (const auto& id : listIds(base + "/incoming"))
        removeTree(base + "/incoming/" + id) ? deleted++ : failed++;
    for (const auto& id : listIds(base + "/jobs")) {
        std::string dir = base + "/jobs/" + id;
        if (isRunning(dir)) {
            running++;
            continue;
        }
        removeTree(dir) ? deleted++ : failed++;
    }
    respond("200 OK", JsonObject()
                          .add("ok", true)
                          .add("deleted", deleted)
                          .add("running", running)
                          .add("failed", failed));
}

static void handle()
{
    std::string method = getenvStr("REQUEST_METHOD");
    Params q = Params::fromQuery(getenvStr("QUERY_STRING"));

    if (method == "GET") {
        std::string op = q.get("op", "list");
        if (op == "list")
            opList();
        else if (op == "file")
            opFile(q);
        else
            throw RequestError("未知操作：" + op);
        return;
    }
    if (method == "POST") {
        long long len = atoll(getenvStr("CONTENT_LENGTH").c_str());
        if (len <= 0 || len > 64 * 1024)
            throw RequestError("请求体为空或过大");
        std::string body(static_cast<size_t>(len), '\0');
        size_t got = fread(&body[0], 1, body.size(), stdin);
        body.resize(got);
        Params p = Params::fromJson(body);
        std::string op = p.get("op");
        if (op == "delete")
            opDelete(p);
        else if (op == "clear")
            opClear();
        else
            throw RequestError("未知操作：" + op);
        return;
    }
    throw RequestError("不支持的请求方法：" + method);
}

int main()
{
    try {
        handle();
    } catch (const RequestError& e) {
        respondError("400 Bad Request", e.what());
    } catch (const std::exception& e) {
        respondError("500 Internal Server Error", e.what());
    }
    return 0;
}

// jobs.cpp - job list, result files, job deletion (jobs.cgi)
//
// GET  jobs.cgi?op=list                         all jobs (queued + processed, newest first) and the uploaded symbol table state
// GET  jobs.cgi?op=file&id=<id>&name=<file>     read a result file (only file names in the allow list)
//                                    [&download=1] download as an attachment
// POST jobs.cgi  {"op":"delete","id":"<id>"}     delete a job (a job being processed cannot be deleted)
// POST jobs.cgi  {"op":"clear"}                 clear: delete all jobs except those being processed (including queued ones)
//
// Job directories are written by the worker: <data dir>/jobs/<id>/{meta.json,status.json,out/...};
// queued jobs are in <data dir>/incoming/<id>/, with only meta.json and upload.tar.gz.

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

// Result files that may be read (all under jobs/<id>/out/)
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
                                 ", \"status\": {\"state\": \"queued\", \"step\": \"Waiting to be processed\"}}"});
    }
    for (const auto& id : listIds(base + "/jobs")) {
        std::string dir = base + "/jobs/" + id;
        items.push_back({id, "{\"id\": " + jsonString(id) + ", \"meta\": " +
                                 rawObject(dir + "/meta.json", "{}") + ", \"status\": " +
                                 rawObject(dir + "/status.json",
                                           "{\"state\": \"queued\", \"step\": \"Waiting to be processed\"}") +
                                 "}"});
    }
    std::sort(items.begin(), items.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });

    JsonArray arr;
    for (const auto& it : items)
        arr.addRaw(it.second);
    // The symbol table state is returned too, so the page only polls this one endpoint
    std::cout << "Status: 200 OK\r\nContent-Type: application/json; charset=utf-8\r\n"
              << "Cache-Control: no-store\r\n\r\n"
              << "{\"jobs\": " << arr.str() << ", \"maxUploadMb\": " << MAX_UPLOAD_MB
              << ", \"maxSymfsMb\": " << MAX_SYMFS_MB << ", \"symfs\": " << symfsStateJson() << "}";
}

static void opFile(const Params& q)
{
    std::string id = q.get("id"), name = q.get("name");
    if (!validJobId(id))
        throw RequestError("Invalid job ID");
    const OutFile* of = nullptr;
    for (const auto& f : OUT_FILES)
        if (name == f.name)
            of = &f;
    if (!of)
        throw RequestError("File not allowed: " + name);

    std::string path = dataDir() + "/jobs/" + id + "/out/" + name;
    if (!isFile(path)) {
        respondError("404 Not Found", "File not found: " + name);
        return;
    }
    FILE* f = fopen(path.c_str(), "rb");
    if (!f)
        throw std::runtime_error("Cannot read " + name);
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
        throw RequestError("Invalid job ID");
    std::string base = dataDir();

    std::string queued = base + "/incoming/" + id;
    std::string done = base + "/jobs/" + id;
    if (isDir(queued)) {
        if (!removeTree(queued))
            throw std::runtime_error("Delete failed (the worker may be taking over this job), please try again later");
    } else if (isDir(done)) {
        std::string status = readFile(done + "/status.json", 64 * 1024);
        if (status.find("\"running\"") != std::string::npos) {
            respondError("409 Conflict", "The job is being processed and can only be deleted after it finishes");
            return;
        }
        if (!removeTree(done))
            throw std::runtime_error("Delete failed, please check the permissions of " + done);
    } else {
        respondError("404 Not Found", "Job not found");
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
    // Queued jobs (the worker may just be taking one over; failed deletions are counted in failed)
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
            throw RequestError("Unknown operation: " + op);
        return;
    }
    if (method == "POST") {
        long long len = atoll(getenvStr("CONTENT_LENGTH").c_str());
        if (len <= 0 || len > 64 * 1024)
            throw RequestError("The request body is empty or too large");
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
            throw RequestError("Unknown operation: " + op);
        return;
    }
    throw RequestError("Unsupported request method: " + method);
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

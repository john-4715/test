// symfs.cpp - add/delete the uploaded symbol table (symfs.cgi)
//
// POST symfs.cgi?op=add&name=<file name> the request body is the symbol table package <rootfs>.syms.tar.gz built by G4 (export_syms.sh)
// POST symfs.cgi?op=delete                delete the uploaded symbol table
// GET  symfs.cgi                          current state (also returned by jobs.cgi?op=list)
//
// The CGI only queues the request: <data dir>/incoming/symfs-<id>-add (with upload.tar.gz, meta.json)
// or symfs-<id>-del; the worker extracts/deletes in order (the worker does one thing at a time,
// so no job is using the symbol table for a flame graph while it is replaced). The worker checks it is a symbol table package (.perf-syms in the root).
// When a symbol table exists, the worker uses it to resolve user-space function names in flame graphs (gen_flame.sh -s); otherwise only kernel function names are shown.

#include "cgi_common.h"
#include "perfweb.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <iostream>

#ifndef MAX_SYMFS_MB
#define MAX_SYMFS_MB 256
#endif

// Rename the prepared tmp/<name> directory as a whole to incoming/<name>, so the worker only sees complete requests
static void submit(const std::string& name, const JsonObject& meta)
{
    std::string base = dataDir();
    std::string tmpDir = base + "/tmp/" + name;
    if (!writeFile(tmpDir + "/meta.json", meta.str())) {
        removeTree(tmpDir);
        throw std::runtime_error("Cannot write the request info");
    }
    std::string target = base + "/incoming/" + name;
    if (rename(tmpDir.c_str(), target.c_str()) != 0) {
        removeTree(tmpDir);
        throw std::runtime_error("Cannot submit the request to " + target);
    }
}

static std::string makeTmpDir(const std::string& name)
{
    std::string tmpDir = dataDir() + "/tmp/" + name;
    // mode without the setgid bit: the parent tmp/ is 2775 (setgid), the kernel makes subdirectories inherit the setgid bit and the
    // www-data group. The lighttpd service has RestrictSUIDSGID=yes, so seccomp rejects a mkdir whose mode has the sgid bit
    // (EPERM); therefore pass 0775 instead of 02775 (umask(002) is already set in handle()).
    if (mkdir(tmpDir.c_str(), 0775) != 0)
        throw std::runtime_error("Cannot create " + tmpDir + ", please check that install.sh created the data directory");
    return tmpDir;
}

static void opAdd(const Params& q)
{
    long long length = contentLength();
    if (length > static_cast<long long>(MAX_SYMFS_MB) * 1024 * 1024) {
        respondError("413 Payload Too Large", "File exceeds the " + std::to_string(MAX_SYMFS_MB) + " MB limit");
        return;
    }
    std::string id = newJobId();
    std::string name = "symfs-" + id + "-add";
    std::string tmpDir = makeTmpDir(name);

    long long got = 0;
    try {
        got = receiveGzipBody(tmpDir + "/upload.tar.gz", length,
                              "Not a gzip file, please upload the symbol table package <rootfs>.syms.tar.gz built by G4");
    } catch (...) {
        removeTree(tmpDir);
        throw;
    }
    submit(name, JsonObject()
                     .add("id", id)
                     .add("name", cleanName(q.get("name"), "rootfs.syms.tar.gz"))
                     .add("size", got)
                     .add("uploaded", nowString())
                     .add("client", getenvStr("REMOTE_ADDR")));
    respond("200 OK", JsonObject().add("ok", true).add("id", id).add("size", got));
}

static void opDelete()
{
    std::string id = newJobId();
    std::string name = "symfs-" + id + "-del";
    makeTmpDir(name);
    submit(name, JsonObject().add("id", id).add("uploaded", nowString()).add("client", getenvStr("REMOTE_ADDR")));
    respond("200 OK", JsonObject().add("ok", true).add("id", id));
}

static void handle()
{
    std::string method = getenvStr("REQUEST_METHOD");
    Params q = Params::fromQuery(getenvStr("QUERY_STRING"));
    std::string op = q.get("op", "status");

    if (method == "GET" && op == "status") {
        std::string body = symfsStateJson();
        std::cout << "Status: 200 OK\r\nContent-Type: application/json; charset=utf-8\r\n"
                  << "Cache-Control: no-store\r\nContent-Length: " << body.size() << "\r\n\r\n"
                  << body;
        return;
    }
    if (method != "POST")
        throw RequestError("Add and delete only support POST");

    // Group (www-data) writable: the worker runs as hejr with the extra www-data group and needs to move and delete these files
    umask(002);
    if (op == "add")
        opAdd(q);
    else if (op == "delete")
        opDelete();
    else
        throw RequestError("Unknown operation: " + op);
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

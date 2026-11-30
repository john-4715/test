// symfs.cpp - 添加/删除上传的符号目录 rootfs_partition_unstripped（symfs.cgi）
//
// POST symfs.cgi?op=add&name=<原文件名>   请求体是 rootfs_partition_unstripped 的 .tar.gz
// POST symfs.cgi?op=delete                删除已上传的符号目录
// GET  symfs.cgi                          当前状态（jobs.cgi?op=list 也会一起返回）
//
// CGI 只把请求放进队列：<数据目录>/incoming/symfs-<id>-add（含 upload.tar.gz、meta.json）
// 或 symfs-<id>-del，由 worker 按顺序解压/删除（worker 同一时间只处理一件事，
// 替换符号目录时不会有任务正在用它生成火焰图）。
// 符号目录存在时，worker 生成火焰图用它（gen_flame.sh -s），否则用工程里按平台选择的目录。

#include "cgi_common.h"
#include "perfweb.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <iostream>

#ifndef MAX_SYMFS_MB
#define MAX_SYMFS_MB 4096
#endif

// 把准备好的 tmp/<name> 目录整体改名到 incoming/<name>，worker 只会看到完整的请求
static void submit(const std::string& name, const JsonObject& meta)
{
    std::string base = dataDir();
    std::string tmpDir = base + "/tmp/" + name;
    if (!writeFile(tmpDir + "/meta.json", meta.str())) {
        removeTree(tmpDir);
        throw std::runtime_error("无法写入请求信息");
    }
    std::string target = base + "/incoming/" + name;
    if (rename(tmpDir.c_str(), target.c_str()) != 0) {
        removeTree(tmpDir);
        throw std::runtime_error("无法提交请求到 " + target);
    }
}

static std::string makeTmpDir(const std::string& name)
{
    std::string tmpDir = dataDir() + "/tmp/" + name;
    if (mkdir(tmpDir.c_str(), 02775) != 0)
        throw std::runtime_error("无法创建 " + tmpDir + "，请检查 install.sh 是否已创建数据目录");
    return tmpDir;
}

static void opAdd(const Params& q)
{
    long long length = contentLength();
    if (length > static_cast<long long>(MAX_SYMFS_MB) * 1024 * 1024) {
        respondError("413 Payload Too Large", "文件超过 " + std::to_string(MAX_SYMFS_MB) + " MB 上限");
        return;
    }
    std::string id = newJobId();
    std::string name = "symfs-" + id + "-add";
    std::string tmpDir = makeTmpDir(name);

    long long got = 0;
    try {
        got = receiveGzipBody(tmpDir + "/upload.tar.gz", length,
                              "不是 gzip 压缩文件，请上传 rootfs_partition_unstripped 目录打包的 .tar.gz");
    } catch (...) {
        removeTree(tmpDir);
        throw;
    }
    submit(name, JsonObject()
                     .add("id", id)
                     .add("name", cleanName(q.get("name"), "rootfs_partition_unstripped.tar.gz"))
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
        throw RequestError("添加和删除只支持 POST");

    // 组（www-data）可写：worker 以 hejr 身份、附加 www-data 组运行，需要移动和删除这些文件
    umask(002);
    if (op == "add")
        opAdd(q);
    else if (op == "delete")
        opDelete();
    else
        throw RequestError("未知操作：" + op);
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

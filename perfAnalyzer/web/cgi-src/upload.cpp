// upload.cpp - 接收上传的 perf 数据压缩包（upload.cgi）
//
// POST /perf/cgi-bin/upload.cgi?name=<原文件名>&platform=auto|ss|e3&variant=short|full
// 请求体就是 .tar.gz 文件本身（application/octet-stream），不使用 multipart。
//
// 先写到 <数据目录>/tmp/<id>/upload.tar.gz 和 meta.json，完整收到后把整个目录改名为
// <数据目录>/incoming/<id>。systemd 的 perf-web-worker.path 监视 incoming/，由以 hejr
// 身份运行的 worker 解压并生成火焰图和报告（CGI 以 www-data 运行，访问不了 /home/hejr）。

#include "cgi_common.h"
#include "perfweb.h"

#include <sys/stat.h>
#include <unistd.h>


#ifndef MAX_UPLOAD_MB
#define MAX_UPLOAD_MB 1024
#endif

static void handle()
{
    if (getenvStr("REQUEST_METHOD") != "POST")
        throw RequestError("只支持 POST");

    Params q = Params::fromQuery(getenvStr("QUERY_STRING"));
    std::string name = cleanName(q.get("name"), "upload.tar.gz");
    std::string platform = q.get("platform", "auto");
    std::string variant = q.get("variant", "short");
    if (platform != "auto" && platform != "ss" && platform != "e3")
        throw RequestError("平台只能是 auto、ss 或 e3");
    if (variant != "short" && variant != "full")
        throw RequestError("E3 固件版本只能是 short 或 full");

    long long length = contentLength();
    if (length > static_cast<long long>(MAX_UPLOAD_MB) * 1024 * 1024) {
        respondError("413 Payload Too Large",
                     "文件超过 " + std::to_string(MAX_UPLOAD_MB) + " MB 上限");
        return;
    }

    // 组（www-data）可写：worker 以 hejr 身份、附加 www-data 组运行，需要移动和改写这些文件
    umask(002);
    std::string base = dataDir();
    std::string id = newJobId();
    std::string tmpDir = base + "/tmp/" + id;
    // mode 不带 setgid 位：数据目录本身是 2775(setgid)，子目录由内核自动继承 setgid 位和
    // www-data 组，结果仍是 2775。lighttpd 的 systemd 服务带 RestrictSUIDSGID=yes，会用
    // seccomp 拒绝 mode 里显式带 suid/sgid 位的 mkdir(返回 EPERM)，所以这里传 0775 而非 02775。
    if (mkdir(tmpDir.c_str(), 0775) != 0)
        throw std::runtime_error("无法创建 " + tmpDir + "，请检查 install.sh 是否已创建数据目录");

    long long got = 0;
    try {
        got = receiveGzipBody(tmpDir + "/upload.tar.gz", length,
                              "不是 gzip 压缩文件，请上传 .tar.gz（如 perf_capture.sh -z 或 PerfMonitor 生成的压缩包）");
    } catch (...) {
        removeTree(tmpDir);
        throw;
    }

    JsonObject meta;
    meta.add("id", id)
        .add("name", name)
        .add("size", got)
        .add("platform", platform)
        .add("variant", variant)
        .add("uploaded", nowString())
        .add("client", getenvStr("REMOTE_ADDR"));
    if (!writeFile(tmpDir + "/meta.json", meta.str())) {
        removeTree(tmpDir);
        throw std::runtime_error("无法写入任务信息");
    }

    // 目录整体改名，worker 只会看到完整的任务
    std::string target = base + "/incoming/" + id;
    if (rename(tmpDir.c_str(), target.c_str()) != 0) {
        removeTree(tmpDir);
        throw std::runtime_error("无法提交任务到 " + target);
    }

    respond("200 OK", JsonObject().add("ok", true).add("id", id).add("size", got));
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

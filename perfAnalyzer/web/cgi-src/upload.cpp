// upload.cpp - receive uploaded perf data archives (upload.cgi)
//
// POST /perf/cgi-bin/upload.cgi?name=<file name>&platform=auto|ss|e3&variant=short|full
// The request body is the .tar.gz file itself (application/octet-stream), no multipart.
//
// First written to <data dir>/tmp/<id>/upload.tar.gz and meta.json; once fully received the whole directory is renamed to
// <data dir>/incoming/<id>. systemd's perf-web-worker.path watches incoming/, and the worker running as hejr
// extracts it and generates the flame graphs and reports (the CGI runs as www-data and cannot access /home/hejr).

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
        throw RequestError("Only POST is supported");

    Params q = Params::fromQuery(getenvStr("QUERY_STRING"));
    std::string name = cleanName(q.get("name"), "upload.tar.gz");
    std::string platform = q.get("platform", "auto");
    std::string variant = q.get("variant", "short");
    if (platform != "auto" && platform != "ss" && platform != "e3")
        throw RequestError("Platform must be auto, ss or e3");
    if (variant != "short" && variant != "full")
        throw RequestError("E3 firmware variant must be short or full");

    long long length = contentLength();
    if (length > static_cast<long long>(MAX_UPLOAD_MB) * 1024 * 1024) {
        respondError("413 Payload Too Large",
                     "File exceeds the " + std::to_string(MAX_UPLOAD_MB) + " MB limit");
        return;
    }

    // Group (www-data) writable: the worker runs as hejr with the extra www-data group and needs to move and rewrite these files
    umask(002);
    std::string base = dataDir();
    std::string id = newJobId();
    std::string tmpDir = base + "/tmp/" + id;
    // mode without the setgid bit: the data directory itself is 2775 (setgid), the kernel makes subdirectories inherit the setgid bit and the
    // www-data group, so the result is still 2775. The lighttpd systemd service has RestrictSUIDSGID=yes and uses
    // seccomp to reject a mkdir whose mode explicitly has the suid/sgid bit (returns EPERM), so pass 0775 here instead of 02775.
    if (mkdir(tmpDir.c_str(), 0775) != 0)
        throw std::runtime_error("Cannot create " + tmpDir + ", please check that install.sh created the data directory");

    long long got = 0;
    try {
        got = receiveGzipBody(tmpDir + "/upload.tar.gz", length,
                              "Not a gzip file, please upload a .tar.gz (such as the archive made by perf_capture.sh -z or PerfMonitor)");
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
        throw std::runtime_error("Cannot write the job info");
    }

    // Rename the directory as a whole, so the worker only sees complete jobs
    std::string target = base + "/incoming/" + id;
    if (rename(tmpDir.c_str(), target.c_str()) != 0) {
        removeTree(tmpDir);
        throw std::runtime_error("Cannot submit the job to " + target);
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

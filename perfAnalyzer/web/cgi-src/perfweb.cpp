// perfweb.cpp - utility functions shared by upload.cgi, jobs.cgi, symfs.cgi
#include "perfweb.h"
#include "cgi_common.h"

#include <dirent.h>

#include <fcntl.h>
#include <ftw.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <algorithm>
#include <vector>

std::string dataDir()
{
    const char* env = getenv("PERF_WEB_DATA");
    return (env && *env) ? env : DATA_DIR;
}

bool validJobId(const std::string& id)
{
    // 20261127-134040-a3f9
    if (id.size() != 20 || id[8] != '-' || id[15] != '-')
        return false;
    for (size_t i = 0; i < id.size(); i++) {
        if (i == 8 || i == 15)
            continue;
        unsigned char c = id[i];
        bool ok = (i < 15) ? isdigit(c) : (isxdigit(c) && !isupper(c));
        if (!ok)
            return false;
    }
    return true;
}

std::string newJobId()
{
    char stamp[32];
    time_t t = time(nullptr);
    struct tm tmv;
    localtime_r(&t, &tmv);
    strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tmv);

    unsigned short rnd = 0;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0 || read(fd, &rnd, sizeof(rnd)) != sizeof(rnd))
        rnd = static_cast<unsigned short>(getpid() ^ t);
    if (fd >= 0)
        close(fd);

    char id[40];
    snprintf(id, sizeof(id), "%s-%04x", stamp, rnd);
    return id;
}

bool isDir(const std::string& path)
{
    struct stat st;
    return lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool isFile(const std::string& path)
{
    struct stat st;
    return lstat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

std::string readFile(const std::string& path, size_t maxBytes)
{
    std::string out;
    FILE* f = fopen(path.c_str(), "rb");
    if (!f)
        return out;
    char buf[65536];
    size_t n;
    while (out.size() < maxBytes && (n = fread(buf, 1, sizeof(buf), f)) > 0)
        out.append(buf, n);
    fclose(f);
    if (out.size() > maxBytes)
        out.resize(maxBytes);
    return out;
}

static int removeEntry(const char* path, const struct stat*, int, struct FTW*)
{
    return remove(path) == 0 ? 0 : -1;
}

bool removeTree(const std::string& path)
{
    return nftw(path.c_str(), removeEntry, 32, FTW_DEPTH | FTW_PHYS) == 0;
}

std::string cleanName(const std::string& raw, const std::string& def)
{
    std::string name = raw;
    size_t slash = name.find_last_of("/\\");
    if (slash != std::string::npos)
        name = name.substr(slash + 1);
    std::string out;
    for (unsigned char c : name)
        if (c >= 0x20 && c != 0x7f)
            out += static_cast<char>(c);
    if (out.size() > 200)
        out.resize(200);
    return out.empty() ? def : out;
}

std::string nowString()
{
    char buf[32];
    time_t t = time(nullptr);
    struct tm tmv;
    localtime_r(&t, &tmv);
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tmv);
    return buf;
}

bool writeFile(const std::string& path, const std::string& content)
{
    FILE* f = fopen(path.c_str(), "w");
    if (!f)
        return false;
    bool ok = fwrite(content.data(), 1, content.size(), f) == content.size();
    return (fclose(f) == 0) && ok;
}

std::string rawObject(const std::string& path, const std::string& fallback)
{
    std::string s = trim(readFile(path, 64 * 1024));
    if (s.size() < 2 || s.front() != '{' || s.back() != '}')
        return fallback;
    return s;
}

long long contentLength()
{
    std::string lenStr = getenvStr("CONTENT_LENGTH");
    char* end = nullptr;
    long long length = strtoll(lenStr.c_str(), &end, 10);
    if (lenStr.empty() || *end != '\0' || length <= 0)
        throw RequestError("No file content received");
    return length;
}

long long receiveGzipBody(const std::string& path, long long length, const std::string& notGzipMsg)
{
    FILE* out = fopen(path.c_str(), "wb");
    if (!out)
        throw std::runtime_error("Cannot write " + path);

    long long got = 0;
    char buf[65536];
    bool headerOk = true;
    while (got < length) {
        size_t want = static_cast<size_t>(std::min<long long>(sizeof(buf), length - got));
        size_t n = fread(buf, 1, want, stdin);
        if (n == 0)
            break;
        // gzip files start with 1f 8b
        if (got == 0 && (n < 2 || static_cast<unsigned char>(buf[0]) != 0x1f ||
                         static_cast<unsigned char>(buf[1]) != 0x8b))
            headerOk = false;
        if (!headerOk || fwrite(buf, 1, n, out) != n)
            break;
        got += static_cast<long long>(n);
    }
    bool writeOk = (fclose(out) == 0);

    if (!headerOk)
        throw RequestError(notGzipMsg);
    if (!writeOk || got != length)
        throw std::runtime_error("File not fully received (" + std::to_string(got) + " / " +
                                 std::to_string(length) + " bytes)");
    return got;
}

std::string symfsStateJson()
{
    std::string base = dataDir();
    // Queued requests: incoming/symfs-<id>-add|del (in time order)
    std::vector<std::string> names;
    if (DIR* d = opendir((base + "/incoming").c_str())) {
        while (struct dirent* e = readdir(d)) {
            std::string n = e->d_name;
            if (n.size() == 30 && startsWith(n, "symfs-") && validJobId(n.substr(6, 20)) &&
                (n.substr(26) == "-add" || n.substr(26) == "-del"))
                names.push_back(n);
        }
        closedir(d);
    }
    std::sort(names.begin(), names.end());
    JsonArray pending;
    for (const auto& n : names)
        pending.addRaw("{\"op\": " + jsonString(n.substr(27)) + ", \"meta\": " +
                       rawObject(base + "/incoming/" + n + "/meta.json", "{}") + "}");
    return "{\"status\": " + rawObject(base + "/symfs/status.json", "{\"state\": \"none\"}") +
           ", \"pending\": " + pending.str() + "}";
}

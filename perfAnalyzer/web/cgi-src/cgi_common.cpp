// cgi_common.cpp - implementation of the shared CGI utilities
#include "cgi_common.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <sstream>

extern char** environ;

// ---------------- JSON output ----------------

std::string jsonString(const std::string& s)
{
    std::string out = "\"";
    for (unsigned char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8];
                snprintf(buf, sizeof(buf), "\\u%04x", c);
                out += buf;
            } else {
                out += static_cast<char>(c);
            }
        }
    }
    return out + "\"";
}

JsonObject& JsonObject::raw(const std::string& key, const std::string& json)
{
    if (!body_.empty())
        body_ += ", ";
    body_ += jsonString(key) + ": " + json;
    return *this;
}
JsonObject& JsonObject::add(const std::string& key, const std::string& v) { return raw(key, jsonString(v)); }
JsonObject& JsonObject::add(const std::string& key, const char* v) { return raw(key, jsonString(v)); }
JsonObject& JsonObject::add(const std::string& key, long long v) { return raw(key, std::to_string(v)); }
JsonObject& JsonObject::add(const std::string& key, int v) { return raw(key, std::to_string(v)); }
JsonObject& JsonObject::add(const std::string& key, bool v) { return raw(key, v ? "true" : "false"); }
JsonObject& JsonObject::add(const std::string& key, const JsonObject& v) { return raw(key, v.str()); }
JsonObject& JsonObject::add(const std::string& key, const JsonArray& v) { return raw(key, v.str()); }
JsonObject& JsonObject::add(const std::string& key, double v, int decimals)
{
    char buf[64];
    snprintf(buf, sizeof(buf), "%.*f", decimals, v);
    return raw(key, buf);
}

JsonArray& JsonArray::raw(const std::string& json)
{
    if (!body_.empty())
        body_ += ", ";
    body_ += json;
    return *this;
}
JsonArray& JsonArray::add(const std::string& v) { return raw(jsonString(v)); }
JsonArray& JsonArray::add(const JsonObject& v) { return raw(v.str()); }
JsonArray& JsonArray::add(const JsonArray& v) { return raw(v.str()); }

// ---------------- JSON input ----------------

namespace {

// JSON parser that supports only a flat object
class FlatJsonParser {
public:
    explicit FlatJsonParser(const std::string& s) : s_(s) {}

    std::map<std::string, std::string> parse()
    {
        std::map<std::string, std::string> out;
        skipWs();
        if (pos_ == s_.size())
            return out;  // an empty request body is treated as {}
        if (s_[pos_] != '{') {
            // Valid JSON that is not an object (e.g. an array or string) gives "invalid format"; invalid JSON gives "not valid JSON"
            checkValidJson();
            throw RequestError("Invalid request format");
        }
        pos_++;
        skipWs();
        if (peek() == '}') {
            pos_++;
        } else {
            for (;;) {
                skipWs();
                std::string key = parseString();
                skipWs();
                expect(':');
                skipWs();
                bool isNull = false;
                std::string value = parseScalar(isNull);
                // the last of duplicate keys is used; null counts as not provided
                if (isNull)
                    out.erase(key);
                else
                    out[key] = value;
                skipWs();
                if (peek() == ',') { pos_++; continue; }
                expect('}');
                break;
            }
        }
        skipWs();
        if (pos_ != s_.size())
            invalid();
        return out;
    }

private:
    [[noreturn]] void invalid() { throw RequestError("The request is not valid JSON"); }
    char peek() const { return pos_ < s_.size() ? s_[pos_] : '\0'; }
    void skipWs()
    {
        while (pos_ < s_.size() && strchr(" \t\r\n", s_[pos_]))
            pos_++;
    }
    void expect(char c)
    {
        if (peek() != c)
            invalid();
        pos_++;
    }

    // When the top level is not an object, check that it is at least valid JSON
    void checkValidJson()
    {
        skipValue();
        skipWs();
        if (pos_ != s_.size())
            invalid();
    }
    void skipValue()
    {
        skipWs();
        char c = peek();
        if (c == '{' || c == '[') {
            char close = c == '{' ? '}' : ']';
            pos_++;
            skipWs();
            if (peek() == close) { pos_++; return; }
            for (;;) {
                if (c == '{') {
                    skipWs();
                    parseString();
                    skipWs();
                    expect(':');
                }
                skipValue();
                skipWs();
                if (peek() == ',') { pos_++; continue; }
                expect(close);
                return;
            }
        }
        bool isNull;
        parseScalar(isNull);
    }

    std::string parseScalar(bool& isNull)
    {
        isNull = false;
        char c = peek();
        if (c == '"')
            return parseString();
        if (c == '{' || c == '[')
            throw RequestError("Invalid request format: parameter values cannot be objects or arrays");
        for (const char* lit : {"true", "false", "null"}) {
            size_t n = strlen(lit);
            if (s_.compare(pos_, n, lit) == 0) {
                pos_ += n;
                isNull = (lit[0] == 'n');
                return lit;
            }
        }
        // Number: checked against the JSON syntax, kept as written
        size_t start = pos_;
        if (peek() == '-') pos_++;
        if (!isdigit(static_cast<unsigned char>(peek()))) invalid();
        if (peek() == '0') pos_++;
        else while (isdigit(static_cast<unsigned char>(peek()))) pos_++;
        if (peek() == '.') {
            pos_++;
            if (!isdigit(static_cast<unsigned char>(peek()))) invalid();
            while (isdigit(static_cast<unsigned char>(peek()))) pos_++;
        }
        if (peek() == 'e' || peek() == 'E') {
            pos_++;
            if (peek() == '+' || peek() == '-') pos_++;
            if (!isdigit(static_cast<unsigned char>(peek()))) invalid();
            while (isdigit(static_cast<unsigned char>(peek()))) pos_++;
        }
        return s_.substr(start, pos_ - start);
    }

    unsigned hex4()
    {
        if (pos_ + 4 > s_.size())
            invalid();
        unsigned v = 0;
        for (int i = 0; i < 4; i++) {
            char c = s_[pos_++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= c - '0';
            else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
            else invalid();
        }
        return v;
    }

    static void appendUtf8(std::string& out, unsigned cp)
    {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    std::string parseString()
    {
        expect('"');
        std::string out;
        for (;;) {
            if (pos_ >= s_.size())
                invalid();
            unsigned char c = s_[pos_++];
            if (c == '"')
                return out;
            if (c < 0x20)
                invalid();
            if (c != '\\') {
                out += static_cast<char>(c);
                continue;
            }
            if (pos_ >= s_.size())
                invalid();
            char e = s_[pos_++];
            switch (e) {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'u': {
                unsigned cp = hex4();
                // UTF-16 surrogate pair
                if (cp >= 0xD800 && cp <= 0xDBFF && s_.compare(pos_, 2, "\\u") == 0) {
                    size_t save = pos_;
                    pos_ += 2;
                    unsigned lo = hex4();
                    if (lo >= 0xDC00 && lo <= 0xDFFF)
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    else
                        pos_ = save;
                }
                appendUtf8(out, cp);
                break;
            }
            default:
                invalid();
            }
        }
    }

    const std::string& s_;
    size_t pos_ = 0;
};

int hexValue(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string urlDecode(const std::string& s)
{
    std::string out;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '+') {
            out += ' ';
        } else if (s[i] == '%' && i + 2 < s.size() && hexValue(s[i + 1]) >= 0 && hexValue(s[i + 2]) >= 0) {
            out += static_cast<char>(hexValue(s[i + 1]) * 16 + hexValue(s[i + 2]));
            i += 2;
        } else {
            out += s[i];
        }
    }
    return out;
}

}  // namespace

Params Params::fromJson(const std::string& text)
{
    Params p;
    p.values_ = FlatJsonParser(text).parse();
    return p;
}

Params Params::fromQuery(const std::string& qs)
{
    Params p;
    std::istringstream in(qs);
    std::string pair;
    while (std::getline(in, pair, '&')) {
        size_t eq = pair.find('=');
        std::string key = urlDecode(pair.substr(0, eq));
        std::string value = eq == std::string::npos ? "" : urlDecode(pair.substr(eq + 1));
        if (eq != std::string::npos && !value.empty() && !p.values_.count(key))
            p.values_[key] = value;
    }
    return p;
}

std::string Params::get(const std::string& key, const std::string& def) const
{
    auto it = values_.find(key);
    return it == values_.end() ? def : it->second;
}

// ---------------- HTTP responses ----------------

void respond(const char* status, const JsonObject& body)
{
    std::string data = body.str();
    std::cout << "Status: " << status << "\r\n"
              << "Content-Type: application/json; charset=utf-8\r\n"
              << "Cache-Control: no-store\r\n"
              << "Content-Length: " << data.size() << "\r\n\r\n"
              << data;
    std::cout.flush();
}

void respondError(const char* status, const std::string& msg)
{
    respond(status, JsonObject().add("error", msg));
}

// ---------------- Child processes ----------------

ProcessResult runProcess(const std::vector<std::string>& args, double timeoutSec,
                         const std::function<bool(const std::string&)>& onStdout)
{
    ProcessResult r;
    int outPipe[2], errPipe[2];
    if (pipe2(outPipe, O_CLOEXEC) != 0)
        throw std::runtime_error(std::string("pipe failed: ") + strerror(errno));
    if (pipe2(errPipe, O_CLOEXEC) != 0) {
        close(outPipe[0]);
        close(outPipe[1]);
        throw std::runtime_error(std::string("pipe failed: ") + strerror(errno));
    }

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&fa, outPipe[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&fa, errPipe[1], STDERR_FILENO);

    std::vector<char*> argv;
    for (auto& a : args)
        argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);

    pid_t pid;
    int rc = posix_spawn(&pid, argv[0], &fa, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    close(outPipe[1]);
    close(errPipe[1]);
    if (rc != 0) {
        close(outPipe[0]);
        close(errPipe[0]);
        if (rc == ENOENT)
            throw RequestError("net-snmp tool not found: " + args[0] + ", please check SNMP_BIN in the Makefile");
        throw std::runtime_error("Cannot execute " + args[0] + ": " + strerror(rc));
    }

    using Clock = std::chrono::steady_clock;
    auto deadline = Clock::now() + std::chrono::milliseconds(static_cast<long long>(timeoutSec * 1000));
    struct pollfd fds[2] = {{outPipe[0], POLLIN, 0}, {errPipe[0], POLLIN, 0}};
    int open = 2;
    char buf[8192];

    while (open > 0) {
        long long left =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (left <= 0) {
            r.timedOut = true;
            break;
        }
        int n = poll(fds, 2, static_cast<int>(left > 1000 ? 1000 : left));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        for (int i = 0; i < 2; i++) {
            if (fds[i].fd < 0 || !(fds[i].revents & (POLLIN | POLLHUP | POLLERR)))
                continue;
            ssize_t len = read(fds[i].fd, buf, sizeof(buf));
            if (len <= 0) {
                close(fds[i].fd);
                fds[i].fd = -1;
                open--;
                continue;
            }
            std::string chunk(buf, len);
            if (i == 1) {
                r.err += chunk;
            } else if (!onStdout) {
                r.out += chunk;
            } else if (!onStdout(chunk)) {
                r.stopped = true;
            }
        }
        if (r.stopped)
            break;
    }

    if (r.timedOut || r.stopped)
        kill(pid, SIGKILL);
    for (auto& f : fds)
        if (f.fd >= 0)
            close(f.fd);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (WIFEXITED(status))
        r.exitCode = WEXITSTATUS(status);
    else if (WIFSIGNALED(status))
        r.exitCode = -WTERMSIG(status);
    return r;
}

// ---------------- Other ----------------

std::string getenvStr(const char* name)
{
    const char* v = getenv(name);
    return v ? v : "";
}

bool startsWith(const std::string& s, const std::string& prefix)
{
    return s.compare(0, prefix.size(), prefix) == 0;
}

std::string trim(const std::string& s)
{
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos)
        return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

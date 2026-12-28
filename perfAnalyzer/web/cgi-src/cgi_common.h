// cgi_common.h - shared utilities for the CGI programs: JSON read/write, HTTP responses, request parameters, child process execution
#pragma once

#include <functional>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

// ---------------- Request errors ----------------

// Error caused by user input; responds with 400 and the error message
struct RequestError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// ---------------- JSON output ----------------

// Convert to a quoted, escaped JSON string
std::string jsonString(const std::string& s);

class JsonArray;

// JSON object, fields are output in the order they were added
class JsonObject {
public:
    JsonObject& add(const std::string& key, const std::string& value);
    JsonObject& add(const std::string& key, const char* value);
    JsonObject& add(const std::string& key, long long value);
    JsonObject& add(const std::string& key, int value);
    JsonObject& add(const std::string& key, bool value);
    JsonObject& add(const std::string& key, double value, int decimals);
    JsonObject& add(const std::string& key, const JsonObject& value);
    JsonObject& add(const std::string& key, const JsonArray& value);
    std::string str() const { return "{" + body_ + "}"; }

private:
    JsonObject& raw(const std::string& key, const std::string& json);
    std::string body_;
};

class JsonArray {
public:
    JsonArray& add(const std::string& value);
    JsonArray& add(const JsonObject& value);
    JsonArray& add(const JsonArray& value);
    // Add text that is already valid JSON as is (the caller guarantees the format)
    JsonArray& addRaw(const std::string& json) { return raw(json); }
    bool empty() const { return body_.empty(); }
    std::string str() const { return "[" + body_ + "]"; }

private:
    JsonArray& raw(const std::string& json);
    std::string body_;
};

// ---------------- JSON input ----------------

// Request parameters: from a JSON request body (only a flat object is supported) or the URL query string. Numbers and true/false are kept as strings, as written
class Params {
public:
    // Parse {"key": "value", "port": 161, ...}; throws RequestError on a bad format
    static Params fromJson(const std::string& text);
    // Parse a=1&b=%E4%B8%AD and URL-decode it (+ decodes to a space); empty values are ignored, the first of duplicate keys is used
    static Params fromQuery(const std::string& qs);

    bool has(const std::string& key) const { return values_.count(key) > 0; }
    std::string get(const std::string& key, const std::string& def = "") const;

private:
    std::map<std::string, std::string> values_;
};

// ---------------- HTTP responses ----------------

void respond(const char* status, const JsonObject& body);
void respondError(const char* status, const std::string& msg);

// ---------------- Child processes ----------------

struct ProcessResult {
    int exitCode = -1;      // exit code on normal exit; -signal number when killed by a signal
    std::string out;        // stdout (when onStdout is not set)
    std::string err;        // stderr
    bool timedOut = false;  // killed after exceeding timeoutSec
    bool stopped = false;   // killed after onStdout returned false
};

// Run a command from an argument list (no shell), stdin is /dev/null.
// When onStdout is set, stdout is passed to the callback in chunks; the callback returns false to stop early (the process is killed)
ProcessResult runProcess(const std::vector<std::string>& args, double timeoutSec,
                         const std::function<bool(const std::string&)>& onStdout = nullptr);

// ---------------- Other ----------------

std::string getenvStr(const char* name);
bool startsWith(const std::string& s, const std::string& prefix);
std::string trim(const std::string& s);

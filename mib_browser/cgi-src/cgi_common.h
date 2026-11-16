// cgi_common.h - CGI 程序公用工具：JSON 读写、HTTP 响应、请求参数、子进程执行
#pragma once

#include <functional>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

// ---------------- 请求错误 ----------------

// 由用户输入引起的错误，返回 400 和错误信息
struct RequestError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// ---------------- JSON 输出 ----------------

// 转成带引号、已转义的 JSON 字符串
std::string jsonString(const std::string& s);

class JsonArray;

// JSON 对象，按添加顺序输出字段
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
    // 直接加入一段已经是合法 JSON 的文本（调用方保证格式正确）
    JsonArray& addRaw(const std::string& json) { return raw(json); }
    bool empty() const { return body_.empty(); }
    std::string str() const { return "[" + body_ + "]"; }

private:
    JsonArray& raw(const std::string& json);
    std::string body_;
};

// ---------------- JSON 输入 ----------------

// 请求参数：来自 JSON 请求体（只支持一层对象）或 URL 查询串。数字、true/false 按原文保存为字符串
class Params {
public:
    // 解析 {"key": "value", "port": 161, ...}，格式不对时抛 RequestError
    static Params fromJson(const std::string& text);
    // 解析 a=1&b=%E4%B8%AD 并做 URL 解码（+ 解码为空格）；忽略空值，重复的键取第一个
    static Params fromQuery(const std::string& qs);

    bool has(const std::string& key) const { return values_.count(key) > 0; }
    std::string get(const std::string& key, const std::string& def = "") const;

private:
    std::map<std::string, std::string> values_;
};

// ---------------- HTTP 响应 ----------------

void respond(const char* status, const JsonObject& body);
void respondError(const char* status, const std::string& msg);

// ---------------- 子进程 ----------------

struct ProcessResult {
    int exitCode = -1;      // 正常退出时的返回码；被信号终止时为 -信号值
    std::string out;        // stdout（未设置 onStdout 时）
    std::string err;        // stderr
    bool timedOut = false;  // 超过 timeoutSec 被终止
    bool stopped = false;   // onStdout 返回 false 后被终止
};

// 以参数列表方式执行命令（不经过 shell），stdin 为 /dev/null。
// 设置 onStdout 时，stdout 按块交给回调处理，回调返回 false 表示提前结束（进程会被终止）
ProcessResult runProcess(const std::vector<std::string>& args, double timeoutSec,
                         const std::function<bool(const std::string&)>& onStdout = nullptr);

// 去掉 MIB 文件解析警告（如 GHOST-MIB 的语法问题），只保留真正的错误信息
std::string cleanSnmpStderr(const std::string& text);

// ---------------- 其他 ----------------

std::string getenvStr(const char* name);
bool startsWith(const std::string& s, const std::string& prefix);
std::string trim(const std::string& s);

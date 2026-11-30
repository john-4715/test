// perfweb.h - upload.cgi、jobs.cgi、symfs.cgi 共用：数据目录、任务 ID、文件读写
#pragma once

#include <string>

#ifndef DATA_DIR
#define DATA_DIR "/var/lib/perf-web"
#endif

// 数据目录。正式部署时为编译时的 DATA_DIR；dev-server.sh 通过环境变量 PERF_WEB_DATA 指定临时目录
std::string dataDir();

// 任务 ID 格式：YYYYmmdd-HHMMSS-xxxx（x 为十六进制），按字符串排序即按时间排序
bool validJobId(const std::string& id);
std::string newJobId();

bool isDir(const std::string& path);
bool isFile(const std::string& path);
// 读取整个文件，超过 maxBytes 时截断；文件不存在返回空串
std::string readFile(const std::string& path, size_t maxBytes = 1 << 20);
// 递归删除目录（不跟随符号链接）
bool removeTree(const std::string& path);

// 只保留文件名部分，去掉控制字符，限制长度（仅用于页面显示）
std::string cleanName(const std::string& raw, const std::string& def);
// 当前时间 "YYYY-mm-dd HH:MM:SS"
std::string nowString();
// 写入整个文件
bool writeFile(const std::string& path, const std::string& content);
// worker 写入的 JSON 对象原文；内容不像 JSON 对象时返回 fallback
std::string rawObject(const std::string& path, const std::string& fallback);

// 请求体长度（CONTENT_LENGTH）；没有内容时抛出 RequestError
long long contentLength();
// 把请求体（gzip 文件）完整写入 path，返回字节数；不是 gzip 或接收不完整时抛出异常（调用方负责清理）
long long receiveGzipBody(const std::string& path, long long length, const std::string& notGzipMsg);

// 上传的符号目录（rootfs_partition_unstripped）：worker 写的状态 + 排队中的添加/删除请求，JSON 对象
std::string symfsStateJson();

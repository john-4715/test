// perfweb.h - shared by upload.cgi, jobs.cgi, symfs.cgi: data directory, job IDs, file read/write
#pragma once

#include <string>

#ifndef DATA_DIR
#define DATA_DIR "/var/lib/perf-web"
#endif

// Data directory. In a real deployment it is the DATA_DIR set at build time; dev-server.sh sets a temporary directory through the PERF_WEB_DATA environment variable
std::string dataDir();

// Job ID format: YYYYmmdd-HHMMSS-xxxx (x is hexadecimal); sorting as strings sorts by time
bool validJobId(const std::string& id);
std::string newJobId();

bool isDir(const std::string& path);
bool isFile(const std::string& path);
// Read a whole file, truncated beyond maxBytes; returns an empty string if the file does not exist
std::string readFile(const std::string& path, size_t maxBytes = 1 << 20);
// Delete a directory recursively (does not follow symlinks)
bool removeTree(const std::string& path);

// Keep only the file name part, remove control characters, limit the length (for display in the page only)
std::string cleanName(const std::string& raw, const std::string& def);
// Current time "YYYY-mm-dd HH:MM:SS"
std::string nowString();
// Write a whole file
bool writeFile(const std::string& path, const std::string& content);
// Raw text of a JSON object written by the worker; returns fallback if the content does not look like a JSON object
std::string rawObject(const std::string& path, const std::string& fallback);

// Request body length (CONTENT_LENGTH); throws RequestError if there is no content
long long contentLength();
// Write the whole request body (a gzip file) to path and return the byte count; throws if it is not gzip or was not fully received (the caller cleans up)
long long receiveGzipBody(const std::string& path, long long length, const std::string& notGzipMsg);

// Uploaded symbol table (<rootfs>.syms.tar.gz): state written by the worker + queued add/delete requests, as a JSON object
std::string symfsStateJson();

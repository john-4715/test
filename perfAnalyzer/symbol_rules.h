// symbol_rules.h - function name classification rules (kernel/library/application, system call entries, anomalous frames, etc.)
#pragma once

#include <string>
#include <unordered_set>

// Common libc/system library function names
extern const std::unordered_set<std::string> kLibcNames;

// Function names that "cannot appear among the hotspots", common when the libc version does not match
extern const std::unordered_set<std::string> kSuspiciousLibc;

// System call entries (used to decide whether a sample is inside a system call)
bool isSyscallEntry(const std::string& n);

// Exception entries such as interrupts and page faults: user space enters the kernel but not through a system call
bool isExceptionEntry(const std::string& n);

// Infer the kernel architecture from kernel function names: "arm64" / "arm" / "x86_64", returns an empty string when unknown
std::string kernelArchHint(const std::string& n);

// Kernel function (heuristic when folded stacks have no _[k] marker)
bool looksLikeKernel(const std::string& n);

// Anomalous root frames: [perf-PID.map], [JIT], [unknown]
bool isRootAnomaly(const std::string& n);

// Unresolved frame: only a library name or [unknown]
bool isUnresolved(const std::string& n);

// Library function / runtime function (not application code)
bool isLibName(const std::string& raw);

// Address frame generated in --addr mode, in the form "file name+0xlink address"
bool isAddrFrame(const std::string& n);

// System library file names (libc, libstdc++, etc.), used to tell whether an address frame belongs to a system library or to application code
bool isSystemLibFile(const std::string& fileName);

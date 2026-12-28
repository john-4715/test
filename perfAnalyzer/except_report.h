// except_report.h - turns the controller's exception log (ExceptLog.txt) into an exception report
//
// When a process crashes, the SSWatchdog signal handler writes the signal, registers, stack, memory maps, gdb backtrace
// and the return addresses found on the stack to /data/System/SysLogs/ex_<process>.txt, which is later merged into
// ExceptLog.txt (each record starts with a line of 68 *). PerfMonitor copies it into the package as raw/ExceptLog.txt.
//
// On the host this module:
//   ① parses each record (process, thread, signal, registers, Map Data, Backtrace, Exception / Abort Location);
//   ② uses the --symfs symbol tables (an unstripped rootfs or the .sym files exported by export_syms.sh) and the
//      record's Map Data to resolve the backtrace addresses that gdb can only show as ?? into function names, and gives "library + offset";
//   ③ determines the crash cause from the glibc check functions in the backtrace (__chk_fail, __stack_chk_fail, malloc_printerr, __assert_fail...)
//      and the signal, and takes the first function that does not belong to glibc/libstdc++/the watchdog as the fault location;
//   ④ writes a Markdown report: summary table, identical exceptions grouped, details of each exception.
//
// Usage: perf_analyzer --except-log raw/ExceptLog.txt --symfs <symbol directory>
//                     [--except-since "YYYY-MM-DD HH:MM:SS" --except-until "..."]   marks the exceptions during the capture
#pragma once

struct Options;

// Entry point: reads opt.exceptLog and writes the report to standard output. Returns the process exit code.
int exceptReport(const Options& opt);

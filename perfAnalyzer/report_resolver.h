// report_resolver.h - resolve the addresses in a PerfMonitor bottleneck report to names in place
//
// The programs on the board are stripped, so the user space call sites in the bottleneck report (bottleneck_report.txt)
// can only appear as addresses. This module resolves them to names on the host with the unstripped symbol directory (--symfs)
// and writes an annotated report (addresses that cannot be resolved stay as they are):
//   ① "<lib>+0x<offset>" tokens (section 2 "Why threads leave the CPU" etc.)   -> replaced by function names
//   ③ column style hotspot/page fault rows "<lib>  .  0x<addr>" (sections 1, 6) -> replaced by function names
//   ② bare lock addresses in section 5 "Most contended locks" (needs --maps)   -> appends "=> global variable name"
//
// Lock names (②) need data symbols: a complete unstripped rootfs, or the .sym symbol table package exported by
// export_syms.sh (its "data" lines are the data symbols) both work. Locks in heap/anonymous mappings have no symbol and cannot be named.
#pragma once

struct Options;

// Entry point: reads the report given by opt.resolveReport, resolves it with opt.symfs / opt.mapsFile,
// and writes the annotated report to standard output. Returns the process exit code.
int resolveReportFile(const Options& opt);

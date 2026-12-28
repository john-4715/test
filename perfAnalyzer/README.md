# perfAnalyzer

Performance analysis tool set for the development boards (SS / E3): capture perf data on the board, resolve symbols and generate hotspot reports and flame graphs on the host;
it can also be deployed as a web service that generates the results automatically after a data package is uploaded.

## Directory structure

| Directory / file | Content |
| --- | --- |
| `*.cpp` `*.h` `Makefile` | perf_analyzer: analyzes perf script output, generates the hotspot report and folded stacks (`make` builds it, `make report` does everything in one step) |
| `script/` | `gen_flame.sh` (generates the report and flame graph on the host), `perf_capture.sh` (capture on the board), `perf_bottleneck.sh` (manually capture one cycle on the board and package it, calls PerfMonitor --collect), `latprobe.c` |
| `web/` | Flame graph analysis web pages: lighttpd + C++ CGI + background worker, see [web/README.md](web/README.md) |
| `package/` | Builds the installation package for deploying to other Ubuntu machines, see [package/README.md](package/README.md) |
| `doc/` | User guide (PDF) |
| `build/` `report/` `dist/` | Build output, output of `make report`, generated installation packages (all can be deleted) |

## Flow

```
Board                                     Host (this project)
perf_capture.sh -z      ──┐
PerfMonitor (G4 project) ─┴─ .tar.gz ──▶  script/gen_flame.sh ──▶ perf script (symbol directory) ──▶ perf_analyzer ──▶ FlameGraph
                                          ▲                                                                              │
                                          └── web/: web upload, worker calls gen_flame.sh ◀──────────────────────────────┘ report.md, flame.svg
```

## Common commands

```sh
make                                              # build perf_analyzer
./script/gen_flame.sh <data directory or .tar.gz> # generate report/ and the flame graphs
cd web && sudo ./install.sh                       # deploy the web service on this machine (http://<this machine>/perf/)
cd web && ./dev-server.sh 8081                    # start the web service temporarily for testing, without installing
cd package && ./build_package.sh                  # build the installation package into dist/, to deploy to other Ubuntu machines
```

Off-CPU data (the offcpu/ directory of a PerfMonitor result): gen_flame.sh adds `--offcpu` to perf_analyzer, and reads the `-C N`
used at capture time from offcpu/info.txt and passes `--switch-period N` (the wait reason table gets an "estimate for all switches" column scaled by N, consistent with section 2 of the bottleneck report);
when the same result directory has raw/offcpu.txt it passes `--offcpu-totals <raw/offcpu.txt>` (the thread table gets the exact sleep and preempted seconds of all switches,
tids are replaced by thread names using raw/snap_*/threads). Both options can also be given to perf_analyzer on their own.

In the worker configuration of the web service, `/etc/perf-web/perf-web.conf`, `ANALYZER_DIR` points to the root directory of this project.

## Host version of the PerfMonitor report generator (make pm_report)

```sh
make pm_report [PM_SRC=<G4_small/source/PerfMonitorProcess>]
build/pm_report <PerfMonitor result directory>     # writes bottleneck_report.md/.txt and raw/flags.txt
```

Compiles `BnReport.cpp` and `BnUtil.cpp` of PerfMonitor in the G4 project directly (no dependency on dbus/glib/LibG4), the result is the same as `PerfMonitor --report` in the firmware.
Generating the report on the device is very slow (nice 10, a hundred times slower than the host when the CPU is busy); when it is interrupted by the timeout the package has no report but the raw data is complete, so use this to generate it on the host;
the perf-web worker uses it automatically.

## Exception report (--except-log)

When packaging, PerfMonitor copies the controller's exception log to `raw/ExceptLog.txt` in the result directory
(`/data/System/SysLogs/ExceptLog.txt`, plus the `ex_*.txt` crash records not yet merged into it). This mode turns it into a Markdown exception report:

```sh
perf_analyzer --except-log raw/ExceptLog.txt --symfs <symbol directory> \
    [--except-since "2026-12-10 07:58:00" --except-until "2026-12-10 08:07:00"] > except_report.md
```

- Each record is parsed into process, thread, signal, registers, memory maps (Map Data), gdb call stack (Backtrace) and the return addresses from the stack scan.
- Addresses that gdb shows as `??` in the call stack are converted to "library + file offset" with the Map Data of the record, then resolved to function names with `--symfs`
  (libraries under `/lib/arm-linux-gnueabihf/` on the board are looked up by file name under `/usr/lib` and `/lib` in the symbol table package).
- **Version check**: frames that gdb resolved to names on the board are compared with the symbol table results; a mismatch means the symbol table was not built from this firmware, only the gdb results are used for that library, and the report marks it "symbol table version mismatch".
- Cause detection: `__chk_fail`/`__fortify_fail` (buffer overflow, naming which function such as sprintf/memcpy), `__stack_chk_fail` (stack protector),
  `malloc_printerr` (heap corruption), `__assert_fail`, uncaught C++ exceptions, pure virtual function calls; without these the signal decides
  (SIGSEGV with fault_address below 0x1000 is a null pointer access, equal to pc is a jump to an invalid address...).
- The error location is the first function in the crash stack that does not belong to glibc, libstdc++ or the watchdog; when a static function cannot be resolved it is written as "caller called function".
- Handled according to how SSWatchdog::action_ProcessTerminate() writes the log:
  - gdb output is written in 128-byte chunks, so long C++ frames are split over several lines; a line of exactly 127 characters is joined with the next line;
  - `thread apply all backtrace` prints all threads: the crashed thread is the one whose LWP equals the Thread ID in the record, the other threads are listed in a table (where they stopped), and the frames of all threads take part in the symbol table version check;
  - the Signal Data text comes from getSignalCodeString(), which does not distinguish signals (the descriptions for SIGSEGV/SIGBUS/SIGFPE are often wrong), so it is interpreted from the si_signo + si_code values instead (SEGV_MAPERR/ACCERR, SI_TKILL...; si_code is an unsigned number in the log);
  - when the record name is ex_<PID> (unmonitored processes such as CGI), the process name is taken from the executable in Map Data; records of SSWatchdog itself note that the system restarted afterwards;
  - the fault_address of SIGSEGV/SIGBUS is located with Map Data: null pointer, below the main thread [stack] or a thread stack guard page (stack overflow), read-only mapping (write to read-only memory), non-executable mapping, no mapping; on ARM trap_no 0xe + error_code bit 11 tells read from write, pc equal to fault_address means execution;
  - pc and lr are resolved to functions; without a gdb call stack (gdb could not run), the error location is taken in this order from the application code at pc or lr, the throw/abort site marked by the watchdog stack scan (only for SIGABRT), or code addresses found in Stack Data (.rodata data filtered out), preferring the first application function outside the glibc check functions (__sprintf_chk etc.);
  - the old watchdog dumps only the main thread [stack], so there is no stack data when another thread crashes; the report notes this;
  - the new watchdog (SSWatchdog.cpp has been changed) records the sender of kill/tgkill/sigqueue signals (si_pid, si_uid, Sender), the report shows it and gives advice based on it; for "ERROR: unable to run gdb" the report notes that the watchdog could not start gdb.
- The report has three parts: a conclusion table (newest first, those between `--except-since/--except-until` marked ★), a summary of identical exceptions (same process, cause and location merged and counted),
  and the details of each exception (at most `--except-max`, default 20, those during the capture are always listed).

## Resolving the bottleneck report (--resolve-report)

In the bottleneck report `bottleneck_report.txt` generated by PerfMonitor (G4 project), the user space call sites of programs stripped on the board
can only appear as addresses. This mode converts them to names in place on the host with the unstripped symbol directory and writes an annotated report:

```sh
perf_analyzer --resolve-report bottleneck_report.txt \
    --symfs <rootfs_partition_unstripped> \
    --maps raw/maps.txt > resolved.txt       # --maps is optional, used only for lock names
```

Three kinds of addresses are resolved:

| | Location | Form | Result |
| --- | --- | --- | --- |
| ① | Section 2 "Why threads leave the CPU" etc. | `<lib>+0x<offset>` | Replaced by function names (addresses that cannot be resolved stay) |
| ③ | Section 1 CPU hotspots, section 6 page fault locations | Column style `<lib>  .  0x<addr>`, or table `\| <lib> \| . \| 0x<addr> \|` | Replaced by function names (addresses that cannot be resolved stay); in tables, rows of the same function are merged and their shares added |
| ② | Section 5 Most contended locks | Bare lock address `0x…` | Appends `=> global/static variable name` |

- `--wait-report` (used by perf-web when it generated a wait report): the per-reason thread table, location table and pthread mutex notes of section 2 repeat the wait report and are replaced by one line pointing to it; the reason summary, the threads that switch most often and the sleep time per thread stay.
- Each reason in section 2 (`[futex wait …]` etc.) becomes a `####` subheading followed by the thread table and location table of that reason; identical locations after the replacement by function names are merged into one row and their counts added.
- `--symfs` is required (base names are matched to unstripped files allowing different `.so` version numbers; symbol table package directories that only have `<file>.sym` are supported too); statistics go to standard error.
- ② lock names need **data symbols** (`.data`/`.bss` global variables): a complete `rootfs_partition_unstripped`,
  or the `.sym` symbol table package exported by `export_syms.sh` (its `data` lines are the data symbols) both work.
- Locks on the heap or in anonymous mappings (allocated at runtime) have no symbol and are marked `=> (heap/anon …)`.
- When the input is a run `.tar.gz`, unpack it with `gen_flame.sh` first; the report is in the root directory, maps in `raw/maps.txt`.

## Symbol table package (instead of a symbol directory)

Resolving function names needs symbols from the same build as the board firmware. Besides the unstripped rootfs (`rootfs_partition_unstripped`, over 100 MB),
the symbol table package generated during the G4 build, `G4_Builder/symbols/<rootfs>.syms.tar.gz` (1-4 MB), can be used:

- Generated automatically by `G4_Builder/scripts/export_syms.sh` in `image_builder.sh`: one `<file>.sym` per ELF file,
  recording the PT_LOAD segments, function symbols (FUNC symbols of readelf -sW + PLT entries), data symbols (OBJECT symbols with a size, `data` lines,
  used by `--resolve-report` for lock names) and the md5 of the file on the board
- Usage: `./script/gen_flame.sh -s rootfs_newarm.syms.tar.gz <data>`, or upload it under "Symbol Table" in the web page
- When old firmware has no symbol table package, export one manually from its `rootfs_partition_unstripped`:
  `export_syms.sh -r <rootfs_partition_unstripped> [-b <stripped rootfs_partition>] -o xxx.syms.tar.gz`
- The E3 short firmware (rootfs_arm64-short) does not contain the system libraries; libc, libpthread, libstdc++, glib, dbus, etc. are in the base system of the board,
  so with only its rootfs_partition_unstripped these frames show only the library name. image_builder.sh automatically adds
  `-x rootfs_arm64-full/base` when exporting, to add the shared libraries from it (about 4 MB; about 2 minutes the first time, then about 30 seconds with the cache)
- When the symbol directory has no ELF file but has `<file>.sym`, perf_analyzer resolves with the `.sym` (same result as reading the ELF,
  when one address has several names it chooses by perf's rules); gen_flame.sh checks the version with the md5 in it

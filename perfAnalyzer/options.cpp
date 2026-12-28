// options.cpp
#include "options.h"

#include <cstdlib>
#include <iostream>

using namespace std;

void usage(const char* prog)
{
	cerr << "Usage: " << prog << " <perf script output or folded stacks file> [options]\n"
		 << "  --format auto|script|folded  Input format (default: detected automatically)\n"
		 << "  --duration <s>               Capture duration, used to compute the average CPU usage\n"
		 << "  --freq <Hz>                  Sampling frequency (used to estimate CPU time when there is no period)\n"
		 << "  --top <N>                    Number of entries in the rankings (default 15)\n"
		 << "  --min-pct <percent>          Rule check threshold (default 1.0)\n"
		 << "  --comm <thread name>         Only analyze the given thread\n"
		 << "  --platform <description>     Platform description, written at the top of the report (filled in by gen_flame.sh)\n"
		 << "  --keep-root-anomalies        Keep the [perf-N.map]/[JIT]/[unknown] frames at the stack root\n"
		 << "  --folded-out <file>          Write folded stacks (can be passed directly to flamegraph.pl)\n"
		 << "  --mark-kernel                Add the _[k] suffix to kernel frames in the folded stacks\n"
		 << "  --offcpu                     Off-CPU mode: data of perf record -e context-switches -g --switch-events,\n"
		 << "                               printed with perf script --show-switch-events; each call stack is weighted by how long the thread\n"
		 << "                               was off the CPU until it came back (us), the flame graph width shows the wait time\n"
		 << "  --switch-period <N>          Off-CPU: -C N at capture time (1 call stack recorded every N switches), the wait reason table gets a column scaled by N\n"
		 << "  --offcpu-totals <file>       Off-CPU: PerfMonitor's raw/offcpu.txt, the thread table gets the exact sleep/preempted time of all switches\n"
		 << "  --collector-writes <K>:<D>   Off-CPU: in the capture window PerfMonitor itself wrote K KB of perf.data and the most written disk got D KB in total;\n"
		 << "                               when K is more than half of D, the disk IO / kernel lock waits of kernel IO threads such as jbd2 and kworker are caused\n"
		 << "                               by the capture tool and are left out of the rule checks\n"
		 << "  --children                   Child process merging: child processes forked by the captured processes (sh, cp, etc. started by system/popen)\n"
		 << "                               keep no call stack and are merged as \"launching thread;child process: sh -> cp;exec cp\",\n"
		 << "                               the report counts the launches of each command. Needs perf script --show-task-events\n"
		 << "  --watch <file>               System-wide capture: PerfMonitor's raw/watch.txt, only count the processes in the Target Process list,\n"
		 << "                               the child processes they start and kernel threads, samples of other processes are not counted. Needs perf script -F +pid\n"
		 << "                               --show-task-events (samples carry the process ID, FORK/COMM records identify processes started during the capture)\n"
		 << "\n"
		 << "ELF symbol resolution (when perf cannot resolve user space function names, this tool resolves them from the ELF symbol table):\n"
		 << "  --symfs <dir>                ELF file path prefix, not needed when resolving directly on the board\n"
		 << "  --maps <file>                Memory map file in /proc/PID/maps format; frames whose library is [unknown] in perf script\n"
		 << "                               (perf record timed out reading maps) are resolved after finding their library in it by address\n"
		 << "  --maps-threads <file,...>    --maps is used only for these threads (PerfMonitor's raw/snap_*/threads, first column is the thread ID),\n"
		 << "                               so the target process mappings are not applied to the child processes it starts\n"
		 << "  --no-elf                     Turn off ELF symbol resolution\n"
		 << "  Recommended: perf script -i perf.data --show-mmap-events > out.perf\n"
		 << "\n"
		 << "Address mode (when the board has no symbols, record addresses first and convert them to function names on the host later):\n"
		 << "  --addr                       Show \"file name+0xlink address\" when the function name cannot be resolved\n"
		 << "  --addr-list <file>           Write the address list (enables --addr automatically)\n"
		 << "  --resolve-addrs <file>       Resolve the address list to function names, needs --symfs <unstripped root directory>\n"
		 << "  --resolve-report <file>      Resolve the addresses in a bottleneck report (bottleneck_report.txt) to function names in place;\n"
		 << "                               needs --symfs, lock names in section 5 also need --maps <process maps.txt>; the result goes to standard output\n"
		 << "  --mmap-events <file>         With --resolve-report: MMAP records from perf script --show-mmap-events output; in reports of system-wide\n"
		 << "                               captures, user space locations without memory maps are \"lib@0xruntime address\", converted to \"lib+0xoffset\" with the records, then resolved\n"
		 << "  --wait-report                With --resolve-report: a perf-web wait report exists, the per-reason thread and location details of section 2\n"
		 << "                               (which repeat the wait report) become one line of explanation\n"
		 << "\n"
		 << "Exception report (the controller's ExceptLog.txt: crash cause, error location, call stack, ?? addresses resolved with the symbol table):\n"
		 << "  --except-log <file>          raw/ExceptLog.txt in the PerfMonitor result directory, with --symfs; the result goes to standard output\n"
		 << "  --except-since <time>        Capture start time \"YYYY-MM-DD HH:MM:SS\", exceptions between it and --except-until are marked ★\n"
		 << "  --except-until <time>        Capture end time\n"
		 << "  --except-max <N>             List at most N exceptions in detail (default 20, those during the capture are always listed)\n"
		 << "  Examples: on the board: perf_analyzer out.perf --addr-list addrs.txt > report.txt\n"
		 << "            on the host:  perf_analyzer --resolve-addrs addrs.txt --symfs <rootfs_partition_unstripped>\n"
		 << "            on the host:  perf_analyzer --resolve-report bottleneck_report.txt --symfs <unstripped rootfs> \\\n"
		 << "                                        --maps raw/maps.txt > resolved.txt\n";
}

int parseOptions(int argc, char** argv, Options& opt)
{
	for (int i = 1; i < argc; i++)
	{
		string a = argv[i];
		auto next = [&]() -> string
		{
			if (i + 1 >= argc)
			{
				usage(argv[0]);
				exit(1);
			}
			return argv[++i];
		};
		if (a == "--format")
			opt.format = next();
		else if (a == "--duration")
			opt.duration = stod(next());
		else if (a == "--freq")
			opt.freq = stod(next());
		else if (a == "--top")
			opt.top = stoi(next());
		else if (a == "--min-pct")
			opt.minPct = stod(next());
		else if (a == "--comm")
			opt.comm = next();
		else if (a == "--platform")
			opt.platform = next();
		else if (a == "--folded-out")
			opt.foldedOut = next();
		else if (a == "--keep-root-anomalies")
			opt.keepRootAnomalies = true;
		else if (a == "--mark-kernel")
			opt.markKernel = true;
		else if (a == "--offcpu")
			opt.offcpu = true;
		else if (a == "--children")
			opt.children = true;
		else if (a == "--watch")
			opt.watchFile = next();
		else if (a == "--switch-period")
			opt.switchPeriod = stoi(next());
		else if (a == "--collector-writes")
		{
			string v = next();
			if (sscanf(v.c_str(), "%lf:%lf", &opt.collectorKb, &opt.diskWriteKb) != 2)
				opt.collectorKb = opt.diskWriteKb = 0;
		}
		else if (a == "--offcpu-totals")
			opt.offcpuTotals = next();
		else if (a == "--no-elf")
			opt.elf = false;
		else if (a == "--symfs")
			opt.symfs = next();
		else if (a == "--maps")
			opt.mapsFile = next();
		else if (a == "--maps-threads")
			opt.mapsThreads = next();
		else if (a == "--mmap-events")
			opt.mmapEvents = next();
		else if (a == "--addr")
			opt.addrMode = true;
		else if (a == "--addr-list")
		{
			opt.addrList = next();
			opt.addrMode = true;
		}
		else if (a == "--resolve-addrs")
			opt.resolveAddrs = next();
		else if (a == "--resolve-report")
			opt.resolveReport = next();
		else if (a == "--wait-report")
			opt.waitReport = true;
		else if (a == "--except-log")
			opt.exceptLog = next();
		else if (a == "--except-since")
			opt.exceptSince = next();
		else if (a == "--except-until")
			opt.exceptUntil = next();
		else if (a == "--except-max")
			opt.exceptMax = stoi(next());
		else if (a == "-h" || a == "--help")
		{
			usage(argv[0]);
			return -1;
		}
		else if (!a.empty() && a[0] == '-')
		{
			cerr << "Unknown option: " << a << "\n";
			usage(argv[0]);
			return 1;
		}
		else
			opt.input = a;
	}
	if (opt.input.empty() && opt.resolveAddrs.empty() && opt.resolveReport.empty() && opt.exceptLog.empty())
	{
		usage(argv[0]);
		return 1;
	}
	return 0;
}

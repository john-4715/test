// options.h - command line options
#pragma once

#include <string>

struct Options
{
	std::string input;
	std::string format = "auto"; // auto | script | folded
	double duration = 0;		 // Capture duration (s), used to compute the average CPU usage
	double freq = 0;			 // Sampling frequency (Hz), used to estimate CPU time when there is no period information
	int top = 15;				 // Number of entries in the rankings
	double minPct = 1.0;		 // Minimum share threshold (%) for the rule checks
	std::string foldedOut;		 // Output folded stacks file
	bool keepRootAnomalies = false;
	bool markKernel = false;  // Add _[k] to kernel frames when writing folded stacks
	std::string comm;		  // Only analyze this thread name
	std::string platform;	  // Platform description (e.g. "E3 (short rootfs), aarch64, kernel 5.10.72"), written at the top of the report
	bool elf = true;		  // User space addresses that perf did not resolve are resolved by this tool from the ELF symbol table
	std::string symfs;		  // ELF file path prefix (like perf's --symfs), empty when resolving on the board
	std::string mapsFile;	  // Memory map file in /proc/PID/maps format (used when perf script has no mmap events)
	std::string mapsThreads;  // --maps is used only for the samples of these threads: PerfMonitor's raw/snap_*/threads (first column is the thread ID), several files separated by commas;
							  // when not given, used for all samples
	bool addrMode = false;	  // Show "file name+0xlink address" when the function name cannot be resolved
	std::string addrList;	  // Output address list file (together with --addr)
	std::string resolveAddrs; // Resolve an address list to function names (used on the host, together with --symfs)
	std::string resolveReport; // Resolve the addresses in a bottleneck report to function/lock names in place (together with --symfs, lock names also need --maps)
	std::string mmapEvents;	   // --resolve-report: MMAP records of perf script --show-mmap-events (converts "lib@0xruntime address" of system-wide captures to lib+0xoffset)
	std::string exceptLog;	   // Exception report: the controller's ExceptLog.txt (raw/ExceptLog.txt in the PerfMonitor result directory), together with --symfs
	std::string exceptSince;   // Exception report: capture start time "YYYY-MM-DD HH:MM:SS", exceptions within the capture are marked ★
	std::string exceptUntil;   // Exception report: capture end time
	int exceptMax = 20;		   // Exception report: maximum number of exceptions listed in detail (exceptions during the capture are always listed)
	bool waitReport = false;   // --resolve-report: a perf-web wait report exists, the per-reason thread/location details in section 2 become one line pointing to it
	bool offcpu = false;	  // Off-CPU mode: the input has PERF_RECORD_SWITCH (perf script --show-switch-events),
							  // each call stack is weighted by how long (us) the thread was off the CPU this time
	int switchPeriod = 0;	  // Off-CPU: -C N, 1 call stack recorded every N switches (info.txt), wait time scaled by N to estimate all switches
	double collectorKb = 0;	  // Off-CPU: perf.data written by PerfMonitor itself within the statistics window (KB, --collector-writes)
	double diskWriteKb = 0;	  // Off-CPU: amount written (KB) to the most written disk in the same window
	std::string offcpuTotals; // Off-CPU: PerfMonitor's raw/offcpu.txt, the T lines are the exact sleep/preempted time of all switches per thread
	std::string watchFile;	  // System-wide capture: PerfMonitor's raw/watch.txt, only count the processes in the Target Process list, their child processes and kernel threads
							  // (the input needs the process ID and FORK/COMM, i.e. perf script -F +pid --show-task-events)
	bool children = false;	  // Child process merging: samples of forked child processes are merged into "parent thread;child process: command chain;exec command"
							  // (the input needs PERF_RECORD_FORK/COMM, i.e. perf script --show-task-events)
};

// Print the usage
void usage(const char* prog);

// Parse the command line. Return value: 0 continue; >0 exit with this value as the exit code (returns -1 for --help, meaning a normal exit)
int parseOptions(int argc, char** argv, Options& opt);

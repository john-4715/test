// analyzer.cpp
#include "analyzer.h"
#include "string_utils.h"
#include "symbol_rules.h"

#include <algorithm>
#include <cstring>
#include <cmath>
#include <fstream>
#include <iostream>
#include <sstream>

using namespace std;

void Analyzer::run()
{
	aggregate();
	if (opt.offcpu)
		collectLockWaits();
	printHeader();
	printQuality();
	printOverview();
	printThreads();
	printTopLists();
	detect();
	printFindings();
	printSummary();
	printCaveats();
}

const string& Analyzer::nm(int id) const { return ds.names.str(id); }

// "Main location" in the summary of findings: the application function with the largest share; the thread with the largest share (counted separately, not necessarily the same samples).
// When the backtrace is broken the caller is a placeholder such as "(caller unknown...)"; write only the thread
static string whereOf(const string& caller, const string& thread)
{
	bool known = !caller.empty() && !startsWith(caller, "(caller unknown");
	string t = thread.empty() ? "" : "thread " + thread;
	if (!known)
		return t;
	return pretty(caller, 60) + (t.empty() ? "" : "; " + t);
}

bool Analyzer::isApp(const Stack& s, size_t i) const { return i > 0 && !s.k[i] && !isLibName(nm(s.f[i])); }

void Analyzer::aggregate()
{
	W = ds.totalSamples;
	selfW.assign(N, 0);
	inclW.assign(N, 0);
	vector<int> stamp(N, -1);
	for (size_t si = 0; si < ds.stacks.size(); si++)
	{
		const Stack& s = ds.stacks[si];
		threadW[nm(s.f[0])] += s.w;
		selfW[s.f.back()] += s.w;
		for (size_t i = 1; i < s.f.size(); i++)
		{
			int id = s.f[i];
			if (stamp[id] != (int)si)
			{
				stamp[id] = (int)si;
				inclW[id] += s.w;
			}
		}
		if (s.k.back())
			kernelLeafW += s.w;
		// System call detection:
		//   1. The stack has a system call entry function (el0_svc, vector_swi, sys_xxx, etc.)
		//   2. Otherwise, entering the kernel from user space where the kernel part is not an exception path such as an interrupt or page fault also counts as a system call
		//      (the call stacks of a 32-bit ARM kernel usually do not show the entry function)
		int entry = -1, firstK = -1;
		bool exception = false;
		for (size_t i = 1; i < s.f.size(); i++)
		{
			if (!s.k[i])
				continue;
			const string& kn = nm(s.f[i]);
			if (kernelArch.empty())
				kernelArch = kernelArchHint(kn);
			if (firstK < 0)
				firstK = (int)i;
			if (isExceptionEntry(kn))
				exception = true;
			if (entry < 0 && isSyscallEntry(kn))
				entry = (int)i;
		}
		int at = entry;
		if (at < 0 && firstK > 1 && !s.k[firstK - 1] && !exception)
			at = firstK;
		if (at > 0)
		{
			syscallW += s.w;
			string wrapper = "[unknown]";
			for (int j = at; j-- > 1;)
			{
				if (!s.k[j] && !isRootAnomaly(nm(s.f[j])))
				{
					wrapper = nm(s.f[j]);
					break;
				}
			}
			syscallWrapperW[wrapper] += s.w;
		}
	}
	detectEntryFrames();
}

// Thread entry wrapper function: in at least 3 threads, it appears as the lowest application function in more than 25% of that thread's samples
void Analyzer::detectEntryFrames()
{
	map<int, map<string, double>> firstApp; // function -> thread -> samples
	for (const auto& s : ds.stacks)
	{
		for (size_t i = 1; i < s.f.size(); i++)
		{
			if (!isApp(s, i))
				continue;
			bool hasDeeper = false;
			for (size_t j = i + 1; j < s.f.size(); j++)
				if (!s.k[j])
				{
					hasDeeper = true;
					break;
				}
			if (hasDeeper)
				firstApp[s.f[i]][nm(s.f[0])] += s.w;
			break;
		}
	}
	for (auto& p : firstApp)
	{
		int threads = 0;
		for (auto& t : p.second)
		{
			auto it = threadW.find(t.first);
			if (it != threadW.end() && it->second > 0 && t.second / it->second >= 0.25)
				threads++;
		}
		const string& n = nm(p.first);
		if (threads >= 3 || n == "PosixTaskWrapper" || n == "PosixTaskSpawn")
			entryIds.insert(p.first);
	}
	for (int id = 0; id < (int)N; id++)
	{
		const string& n = nm(id);
		if (n == "PosixTaskWrapper" || n == "PosixTaskSpawn")
			entryIds.insert(id);
	}
}

double Analyzer::inclOf(const set<string>& targets, const string& thread) const
{
	double w = 0;
	for (const auto& s : ds.stacks)
	{
		if (!thread.empty() && nm(s.f[0]) != thread)
			continue;
		for (size_t i = 1; i < s.f.size(); i++)
			if (targets.count(stripVersion(nm(s.f[i]))))
			{
				w += s.w;
				break;
			}
	}
	return w;
}

vector<pair<string, double>> Analyzer::appCallers(const set<string>& targets, size_t n) const
{
	map<string, double> m;
	for (const auto& s : ds.stacks)
	{
		for (size_t i = s.f.size(); i-- > 1;)
		{
			if (!targets.count(stripVersion(nm(s.f[i]))))
				continue;
			string caller = "(caller unknown, backtrace broken in a library or at the stack bottom)";
			for (size_t j = i; j-- > 1;)
				if (isApp(s, j) && !targets.count(stripVersion(nm(s.f[j]))))
				{
					caller = nm(s.f[j]);
					break;
				}
			m[caller] += s.w;
			break;
		}
	}
	vector<pair<string, double>> v(m.begin(), m.end());
	sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
	if (v.size() > n)
		v.resize(n);
	return v;
}

vector<pair<string, double>> Analyzer::byThread(const set<string>& targets) const
{
	map<string, double> m;
	for (const auto& s : ds.stacks)
		for (size_t i = 1; i < s.f.size(); i++)
			if (targets.count(stripVersion(nm(s.f[i]))))
			{
				m[nm(s.f[0])] += s.w;
				break;
			}
	vector<pair<string, double>> v(m.begin(), m.end());
	sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
	return v;
}

void Analyzer::printHeader() const
{
	cout << (opt.offcpu ? "# off-CPU Wait Analysis Report\n\n" : "# perf Sample Analysis Report\n\n");
	if (!opt.platform.empty())
		cout << "- Platform: " << opt.platform << "\n";
	if (!opt.symfs.empty())
		cout << "- Symbol directory: " << opt.symfs << "\n";
	cout << "- Input file: " << opt.input << " (" << ds.inputFormat << ")\n";
	if (!ds.event.empty())
		cout << "- Sample event: " << ds.event << "\n";
	if (opt.offcpu)
		cout << "- off-CPU mode: each call stack is weighted by how long the thread stayed off the CPU, from leaving it to coming back (us); \"samples\" and \"share\" below "
				"all mean wait time, not CPU time; only switches with a call stack are counted (with -C N, 1 in every N switches). "
				"Idle threads waiting for events (select/poll/nanosleep/condition variables) also take a large share; focus on places that should not wait, such as locks, IO and page faults\n";
	if (!opt.comm.empty())
		cout << "- Only threads analyzed: " << opt.comm << "\n";
	cout << "\n";
}

void Analyzer::printQuality()
{
	cout << "## 1. Data quality check\n\n";
	vector<string> issues;
	dataIssues.clear();

	if (opt.offcpu)
		; // weights are microseconds, not sample counts
	else if (W < 300)
	{
		issues.push_back("Only " + numStr(W) +
						 " samples, statistically very weak; items under 2% are basically noise. Raise the sampling frequency (-F "
						 "199), capture for longer, and capture while the application is busy.");
		dataIssues.push_back("Only " + numStr(W) + " samples, statistically very weak: raise the sampling frequency, capture for longer, and capture while the application is busy");
	}
	else if (W < 1000)
	{
		issues.push_back("Sample count " + numStr(W) + ", rather few; the conclusions only indicate a direction. Capture several thousand samples or more.");
		dataIssues.push_back("Sample count " + numStr(W) + ", rather few, the conclusions only indicate a direction: capture several thousand samples or more");
	}

	if (ds.watchOn && ds.watchNoPid > 0)
	{
		issues.push_back("There are " + numStr((double)ds.watchNoPid) + " samples without a process ID (perf script without -F +pid); they cannot be filtered by the Target Process "
						 "list, so they are all counted. gen_flame.sh adds it automatically.");
		dataIssues.push_back("Some samples have no process ID and cannot be filtered by the Target Process list: add -F +pid to perf script");
	}

	// Unresolved frames
	double unresolvedLeaf = 0;
	map<string, double> unresolvedBy;
	for (const auto& s : ds.stacks)
	{
		size_t li = opt.offcpu ? (size_t)innermostUser(s) : s.f.size() - 1;
		if (li == 0)
			continue;
		const string& leaf = nm(s.f[li]);
		if (isUnresolved(leaf) && !isAddrFrame(leaf) && !s.k[li])
		{
			unresolvedLeaf += s.w;
			unresolvedBy[leaf] += s.w;
		}
	}
	if (W > 0 && unresolvedLeaf / W > 0.05)
	{
		ostringstream os;
		os << "Share of sample points that show only a library name and no function name: " << pctStr(unresolvedLeaf, W) << ", mainly: ";
		vector<pair<string, double>> v(unresolvedBy.begin(), unresolvedBy.end());
		sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
		for (size_t i = 0; i < v.size() && i < 4; i++)
			os << (i ? ", " : "") << v[i].first << " (" << pctStr(v[i].second, W) << ")";
		os << ". A library name alone means the file is missing from --symfs, the file is stripped, or its path differs from the one on the board; "
			  "static functions inside a stripped library can never be recovered.";
		issues.push_back(os.str());
		dataIssues.push_back(pctStr(unresolvedLeaf, W) + " of sample points have no function name (mainly " + v[0].first +
							 "): add unstripped files of the same version as on the board to --symfs");
	}

	// libc version mismatch
	double suspicious = 0;
	set<string> hit;
	for (int id = 0; id < (int)N; id++)
	{
		string n = stripVersion(nm(id));
		if (kSuspiciousLibc.count(n) && inclW[id] > 0)
		{
			suspicious += inclW[id];
			hit.insert(n);
		}
	}
	if (W > 0 && suspicious / W > 0.01)
	{
		string list;
		for (auto& h : hit)
			list += (list.empty() ? "" : ", ") + h;
		issues.push_back("libc functions that normally can never be hotspots appear, such as " + list + " (total " + pctStr(suspicious, W) +
						 "); the libc in symfs most likely differs from the version on the board, so the function names are \"mismatched\". "
						 "Use the libc copied from the board directly, or compare the Build IDs of the two.");
		dataIssues.push_back("The libc in symfs probably differs from the version on the board (" + pctStr(suspicious, W) +
							 "), function names may be wrong: use the libc copied from the board, or compare the Build IDs");
	}

	// Anomalous frames at the stack bottom
	if (W > 0 && ds.anomalyStripped / W > 0.3)
		issues.push_back(
			pctStr(ds.anomalyStripped, W) +
			" of call stacks have a [perf-N.map]/[JIT]/[unknown] frame at the bottom; "
			"this happens when the frame pointer backtrace goes past the stack bottom into executable anonymous memory (such as an executable thread stack). These frames were removed in the analysis and do not affect the hotspots above them.");

	// Broken backtrace: only one user-space frame
	double shallow = 0;
	for (const auto& s : ds.stacks)
	{
		int userFrames = 0;
		for (size_t i = 1; i < s.f.size(); i++)
			if (!s.k[i])
				userFrames++;
		if (userFrames <= 1)
			shallow += s.w;
	}
	if (W > 0 && shallow / W > 0.25)
		issues.push_back(pctStr(shallow, W) +
						 " of samples have only one user-space stack frame, the caller is lost. A common cause is a sample point in a library function without a frame pointer "
						 "(such as a libc qsort callback, memcpy), or a program not built with -marm -mapcs-frame (ARM32) / "
						 "-fno-omit-frame-pointer.");
	if (W > 0 && shallow / W > 0.25)
		dataIssues.push_back(pctStr(shallow, W) + " of samples have broken call stacks, the caller is lost: build the program with -fno-omit-frame-pointer "
												 "(ARM32: -marm -mapcs-frame)");

	// Unreasonable call chains cannot be detected automatically; give a hint
	// ELF symbol resolution
	const ElfStats& es = ds.elf;
	if (es.enabled && (es.resolved > 0 || es.failed > 0))
	{
		ostringstream os;
		os << "ELF symbol resolution: of the user-space stack frames perf could not resolve, this tool resolved " << es.resolved << " frames and failed on " << es.failed
		   << " frames (" << es.mappings << " memory mappings). ";
		if (es.mapsFixed > 0)
			os << "Of these, " << es.mapsFixed << " frames were in a library unknown to perf (perf record timed out reading the maps of the target process during the capture, "
			   << "so there were no shared library mapping records); their library was found from the maps.txt saved at the start of the capture and they were then resolved. ";
		if (!es.onlyDynsym.empty())
		{
			os << "The following files have only a dynamic symbol table (fully stripped), so their internal functions cannot be resolved; deploy them with strip --strip-debug "
				  "to keep function names: ";
			for (size_t i = 0; i < es.onlyDynsym.size() && i < 6; i++)
				os << (i ? ", " : "") << es.onlyDynsym[i];
			if (es.onlyDynsym.size() > 6)
				os << " (" << es.onlyDynsym.size() << " in total)";
			os << ". ";
			dataIssues.push_back(to_string(es.onlyDynsym.size()) + " files are fully stripped (such as " + es.onlyDynsym[0] +
								 "), their internal functions cannot be resolved: deploy them with strip --strip-debug");
		}
		if (!es.unreadable.empty())
		{
			os << "The following files cannot be opened (the path does not exist or --symfs is wrong): ";
			for (size_t i = 0; i < es.unreadable.size() && i < 4; i++)
				os << (i ? ", " : "") << es.unreadable[i];
			if (es.unreadable.size() > 4)
				os << " (" << es.unreadable.size() << " in total)";
			os << ". ";
			dataIssues.push_back(to_string(es.unreadable.size()) + " files cannot be found in the symbol directory (such as " + es.unreadable[0] +
								 "): check the --symfs setting");
		}
		issues.push_back(os.str());
	}
	if (es.addrFrames > 0)
		dataIssues.push_back(to_string(es.addrFrames) + " stack frames have only an address and no function name: convert them with --resolve-addrs and --symfs");
	if (es.addrFrames > 0)
		issues.push_back(
			"Address mode: " + to_string(es.addrFrames) +
			" stack frames are shown as \"file name+0x link address\"; different addresses in the same function are counted separately. " +
			(opt.addrList.empty()
					? string("Export the address list with --addr-list, then convert it to function names on the host with --resolve-addrs and --symfs.")
					: "The address list was exported to " + opt.addrList +
						  "; copy it to the host and convert it to function names with --resolve-addrs and --symfs."));
	if (es.enabled && es.mappings == 0 && W > 0 && unresolvedLeaf / W > 0.2)
		dataIssues.push_back("The input has no memory mapping information, user-space addresses cannot be resolved: regenerate it with perf script --show-mmap-events, "
							 "or give the /proc/<PID>/maps of the capture with --maps");
	if (es.enabled && es.mappings == 0 && W > 0 && unresolvedLeaf / W > 0.2)
		issues.push_back("The input has no memory mapping information, so user-space addresses cannot be resolved with the ELF symbol table. Regenerate the input with perf script --show-mmap-events"
						 ", "
						 "or give the /proc/<PID>/maps saved during the capture with --maps.");

	issues.push_back("The tool cannot judge automatically whether the application call chains are reasonable: if you see call relationships that clearly do not match the application logic, "
					 "the program used for resolution differs from the version running on the board; check with md5sum before analyzing.");

	for (auto& s : issues)
		cout << "- " << s << "\n";
	cout << "\n";
}

double Analyzer::cpuSeconds() const
{
	if (opt.offcpu)
		return -1; // weights are wait times, there is no CPU time
	if (ds.periodIsNs && ds.periodSum > 0)
		return ds.periodSum / 1e9;
	if (opt.freq > 0)
		return W / opt.freq;
	return -1;
}

void Analyzer::printOverview() const
{
	cout << "## 2. Overview\n\n";
	cout << "| Metric | Value |\n| --- | --- |\n";
	if (opt.offcpu)
		cout << "| off-CPU time (switches with a call stack) | " << numStr(W / 1e6, 1) << " s |\n";
	else
		cout << "| Samples | " << numStr(W) << " |\n";
	double cpuSec = cpuSeconds();
	if (cpuSec >= 0)
		cout << "| CPU time | about " << numStr(cpuSec, 2) << " s |\n";
	if (cpuSec >= 0 && opt.duration > 0)
		cout << "| Average CPU usage | about " << numStr(100.0 * cpuSec / opt.duration, 1) << "% of one core (capture "
			 << numStr(opt.duration) << " s) |\n";
	if (!kernelArch.empty())
		cout << "| Kernel architecture (inferred) | "
			 << (kernelArch == "arm64"	  ? "64-bit ARM (aarch64)"
					: kernelArch == "arm" ? "32-bit ARM"
										  : "x86_64")
			 << " |\n";
	if (!opt.offcpu) // off-CPU: all sample points are in the kernel scheduler functions
	{
		cout << "| Sample point in the kernel | " << pctStr(kernelLeafW, W) << " |\n";
		cout << "| In a system call | " << pctStr(syscallW, W) << " |\n";
	}
	cout << "| Threads | " << threadW.size() << " |\n";
	if (ds.watchOn)
	{
		string names;
		for (auto& n : ds.watchNames)
			names += (names.empty() ? "" : ", ") + n;
		cout << "| Scope | System-wide capture; only the processes in the Target Process list (" << names
			 << "), the child processes they start and kernel threads are counted; the " << numStr(ds.watchSkipped) << " "
			 << (opt.offcpu ? "switches with a call stack" : "samples") << " of other processes (" << pctStr(ds.watchSkipped, ds.watchSeen)
			 << " of all) are not counted";
		if (ds.watchIdle > 0)
			cout << "; the " << numStr(ds.watchIdle) << " "
				 << (opt.offcpu ? "switches with a call stack" : "samples") << " of the idle CPU (swapper, pid 0) (" << pctStr(ds.watchIdle, ds.watchSeen) << ") are not counted either, "
				 << "and the shares below are relative to the counted part";
		cout << " |\n";
	}
	cout << "\n";

	if (cpuSec >= 0 && opt.duration > 0 && cpuSec / opt.duration < 0.2)
		cout << "The overall CPU usage of the process is low; the hotspots below are relative shares, so optimizing them gives a limited absolute gain in overall CPU; "
				"to investigate high load or stalls, capture while the problem happens.\n\n";
	if (cpuSec >= 0 && opt.duration <= 0)
		cout << "Tip: add --duration <capture seconds> to compute the average CPU usage.\n\n";

	if (!opt.offcpu && !syscallWrapperW.empty())   // off-CPU: the same table is in "4. Wait locations"
	{
		vector<pair<string, double>> v(syscallWrapperW.begin(), syscallWrapperW.end());
		sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
		cout << (opt.offcpu ? "Waits by user-space function of the system call:\n\n| Function | Share of off-CPU |\n| --- | --- |\n"
							: "System calls by user-space function:\n\n| Function | Share of all samples |\n| --- | --- |\n");
		for (size_t i = 0; i < v.size() && i < 8; i++)
			cout << "| " << pretty(v[i].first) << " | " << pctStr(v[i].second, W) << " |\n";
		cout << "\n";
	}
	if (opt.offcpu)
	{
		printWaitReasons();
		printLockWaits();
	}
}

// User-space function name prefix -> wait type; search from the sample point toward the callers, the pthread function closest to the sample point decides the type
// (when a condition variable is woken up and locks the mutex again, the sample point is in the lock function, so it counts as a mutex wait)
static const char* lockKindOf(const string& fn)
{
	static const pair<const char*, const char*> rules[] = {
		{"__lll_lock_wait", "mutex"},			 // includes __lll_lock_wait_private (libc internal locks: malloc, stdio, etc.)
		{"__lll_timedlock_wait", "mutex"},
		{"__pthread_mutex_", "mutex"},
		{"pthread_mutex_", "mutex"},
		{"__GI___pthread_mutex", "mutex"},
		{"__pthread_rwlock_", "rwlock"},
		{"pthread_rwlock_", "rwlock"},
		{"__GI___pthread_rwlock", "rwlock"},
		{"__pthread_cond_", "condition variable"},
		{"pthread_cond_", "condition variable"},
		{"__condvar_", "condition variable"},
		{"do_futex_wait", "semaphore"},
		{"__new_sem_wait", "semaphore"},
		{"sem_wait", "semaphore"},
		{"sem_timedwait", "semaphore"},
		{"sem_clockwait", "semaphore"},
	};
	for (const auto& r : rules)
		if (fn.compare(0, strlen(r.first), r.first) == 0)
			return r.second;
	return nullptr;
}

// Lock implementation functions (skipped when looking for the call site)
static bool isLockImpl(const string& fn)
{
	const char* k = lockKindOf(fn);
	return k != nullptr || fn.compare(0, 5, "lll_") == 0;
}

void Analyzer::collectLockWaits()
{
	map<string, LockSite> sites;
	for (const auto& s : ds.stacks)
	{
		bool futex = false;
		for (size_t i = 1; i < s.f.size(); i++)
			if (s.k[i] && (nm(s.f[i]).compare(0, 6, "futex_") == 0 || nm(s.f[i]).compare(0, 8, "do_futex") == 0))
			{
				futex = true;
				break;
			}
		if (!futex)
			continue;
		futexW += s.w;
		const char* kind = nullptr;
		size_t at = 0;
		for (size_t i = s.f.size() - 1; i >= 1 && kind == nullptr; i--)
			if (!s.k[i])
			{
				kind = lockKindOf(stripVersion(nm(s.f[i])));
				at = i;
			}
		string k = kind != nullptr ? kind : "unrecognized (no pthread function in the user-space stack)";
		lockKindW[k] += s.w;
		if (kind == nullptr || (string(kind) != "mutex" && string(kind) != "rwlock"))
			continue;
		// Call site: the two frames after skipping all lock implementation functions (and pthread_cond_wait itself)
		size_t from = at;
		while (from >= 1 && !s.k[from] && isLockImpl(stripVersion(nm(s.f[from]))))
			from--;
		string site;
		for (size_t i = from, n = 0; i >= 1 && n < 2; i--, n++)
			site += (site.empty() ? "" : " ← ") + pretty(nm(s.f[i]), 60);
		if (site.empty())
			site = "(no caller frame)";
		LockSite& ls = sites[string(kind) + "\t" + site];
		ls.kind = kind;
		ls.site = site;
		ls.w += s.w;
		ls.threads[nm(s.f[0])] += s.w;
	}
	for (auto& p : sites)
		lockSites.push_back(p.second);
	sort(lockSites.begin(), lockSites.end(), [](const LockSite& a, const LockSite& b) { return a.w > b.w; });
}

void Analyzer::printLockWaits() const
{
	cout << "### Lock and synchronization waits\n\n";
	if (futexW <= 0)
	{
		cout << "No futex waits among the switches with a call stack (no pthread lock, condition variable or semaphore waits).\n\n";
		return;
	}
	cout << "Time with a futex wait in the kernel stack: " << numStr(futexW / 1e6, 2) << " s (" << pctStr(futexW, W) << " of off-CPU time"
		 << "), by user-space pthread function:\n\n| Type | Wait time (s) | Share of futex waits |\n| --- | --- | --- |\n";
	vector<pair<string, double>> v(lockKindW.begin(), lockKindW.end());
	sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
	for (auto& k : v)
		cout << "| " << k.first << " | " << numStr(k.second / 1e6, 2) << " | " << pctStr(k.second, futexW) << " |\n";
	cout << "\n";
	auto un = lockKindW.find("unrecognized (no pthread function in the user-space stack)");
	if (un != lockKindW.end() && un->second / futexW > 0.5)
		cout << "The type of most futex waits cannot be recognized: the libpthread at the sample points has no resolved function names. Mutex waits are in the libpthread "
				"internal function __lll_lock_wait, which can only be recognized with a libpthread that has .symtab; upload "
				"rootfs_partition_unstripped on the web page (or give it with --symfs).\n\n";
	cout << "Condition variable and semaphore waits are mostly idle threads waiting for tasks, which is normal; mutex and rwlock waits are lock contention: "
			"the thread has work to do but cannot do it while waiting.\n\n";
	if (lockSites.empty())
	{
		cout << "No mutex or rwlock waits.\n\n";
		return;
	}
	cout << "Mutex and rwlock waits by call site (caller of the lock function ← the level above):\n\n"
			"| Type | Call site | Wait time (s) | Share of off-CPU | Main threads |\n| --- | --- | --- | --- | --- |\n";
	for (size_t i = 0; i < lockSites.size() && i < 10; i++)
	{
		const LockSite& ls = lockSites[i];
		vector<pair<string, double>> th(ls.threads.begin(), ls.threads.end());
		sort(th.begin(), th.end(), [](auto& a, auto& b) { return a.second > b.second; });
		string ts;
		for (size_t k = 0; k < th.size() && k < 3; k++)
			ts += (k ? ", " : "") + th[k].first + " (" + numStr(th[k].second / 1e6, 2) + " s)";
		if (th.size() > 3)
			ts += " (" + to_string(th.size()) + " in total)";
		cout << "| " << ls.kind << " | " << ls.site << " | " << numStr(ls.w / 1e6, 2) << " | " << pctStr(ls.w, W)
			 << " | " << ts << " |\n";
	}
	cout << "\n";
}

// ---- off-CPU: wait reasons ----

static const char* const R_LOCK = "mutex/rwlock (lock contention)";
static const char* const R_SYNC = "condition variable/semaphore (mostly idle, waiting for tasks)";
static const char* const R_FUTEX = "futex wait (user-space function not recognized)";
static const char* const R_PREEMPT = "waiting for CPU after preemption";

// Kernel function name prefix -> wait reason, checked in order, the first match wins (same as section 2 of the PerfMonitor Bottleneck Report)
struct KernelWaitRule
{
	const char* reason;
	bool blocking; // the thread has work to do but is waiting (not idle, waiting for events)
	vector<const char*> prefixes;
};
static const vector<KernelWaitRule>& kernelWaitRules()
{
	static const vector<KernelWaitRule> r = {
		{R_PREEMPT, true,
		 {"preempt_schedule", "_cond_resched", "do_work_pending", "slow_work_pending", "__irq_usr", "__irq_svc",
		  "el1_preempt"}},
		{"futex", false, {"futex_wait", "futex_wait_queue_me", "do_futex", "futex_lock_pi"}},
		{"kernel lock (mutex/rwsem/semaphore)", true,
		 {"__mutex_lock", "mutex_lock", "rwsem_down", "down_read", "down_write", "__down", "rt_mutex"}},
		{"page fault (reading pages from disk)", true,
		 {"do_page_fault", "handle_mm_fault", "filemap_fault", "do_DataAbort", "do_PrefetchAbort", "do_mem_abort"}},
		{"disk/file IO", true,
		 {"io_schedule", "wait_on_page_bit", "__lock_page", "blk_", "submit_bio", "bit_wait_io", "jbd2", "ubifs",
		  "jffs2", "mmc_", "nfs_", "do_sync", "fsync", "wait_on_buffer"}},
		{"network send/receive", false,
		 {"sk_wait_data", "skb_recv", "__skb_wait", "wait_for_more_packets", "sock_", "inet_", "tcp_", "udp_",
		  "unix_", "wait_woken", "sk_stream_wait"}},
		{"select/poll/epoll events", false, {"do_select", "core_sys_select", "do_sys_poll", "ep_poll", "poll_schedule"}},
		{"pipe", false, {"pipe_wait", "pipe_read", "pipe_write"}},
		{"POSIX message queue", false, {"wq_sleep", "mqueue", "mq_timed"}},
		{"explicit sleep (nanosleep etc.)", false, {"do_nanosleep", "hrtimer_nanosleep", "msleep", "usleep"}},
		{"waiting for a signal/child process", false, {"do_wait", "sigsuspend", "sys_pause", "sigtimedwait", "do_sigtimedwait"}},
	};
	return r;
}

int Analyzer::innermostUser(const Stack& s) const
{
	for (size_t i = s.f.size() - 1; i >= 1; i--)
		if (!s.k[i])
			return (int)i;
	return 0;
}

string Analyzer::waitReason(const Stack& s, bool* blocking) const
{
	if (blocking)
		*blocking = false;
	for (const auto& r : kernelWaitRules())
		for (size_t i = 1; i < s.f.size(); i++)
		{
			if (!s.k[i])
				continue;
			const string& n = nm(s.f[i]);
			bool hit = false;
			for (const char* p : r.prefixes)
				if (n.compare(0, strlen(p), p) == 0)
				{
					hit = true;
					break;
				}
			if (!hit)
				continue;
			if (string(r.reason) != "futex")
			{
				if (blocking)
					*blocking = r.blocking;
				return r.reason;
			}
			// futex: tell apart by the pthread function closest to the sample point
			for (size_t j = s.f.size() - 1; j >= 1; j--)
				if (!s.k[j])
				{
					const char* k = lockKindOf(stripVersion(nm(s.f[j])));
					if (k == nullptr)
						continue;
					bool lock = string(k) == "mutex" || string(k) == "rwlock";
					if (blocking)
						*blocking = lock;
					return lock ? R_LOCK : R_SYNC;
				}
			return R_FUTEX;
		}
	// Other: write the last non-scheduler kernel function before leaving the CPU
	for (size_t i = s.f.size() - 1; i >= 1 && s.k[i]; i--)
	{
		const string& n = nm(s.f[i]);
		if (n == "__schedule" || n == "schedule" || n == "__switch_to" || n == "preempt_schedule_common" ||
			n.compare(0, 16, "schedule_timeout") == 0 || n.compare(0, 17, "schedule_hrtimeout") == 0)
			continue;
		return "other (" + n + ")";
	}
	return "other";
}

void Analyzer::printWaitReasons() const
{
	map<string, double> r;
	map<string, bool> blk;
	for (const auto& s : ds.stacks)
	{
		bool b = false;
		string k = waitReason(s, &b);
		r[k] += s.w;
		blk[k] = b;
	}
	vector<pair<string, double>> v(r.begin(), r.end());
	sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
	int n = opt.switchPeriod;
	cout << "### Wait reasons\n\nClassified by kernel stack (where the thread left the CPU) and user-space pthread function; the \"blocked with work\" kinds are threads that want to work but cannot, "
			"the rest are mostly idle threads waiting for events, and a long time there does not mean a problem.";
	if (n > 1)
		cout << " During the capture 1 call stack was recorded every " << n << " switches: \"wait time\" is the sum of the actual durations of these switches, "
				"\"estimate for all switches\" scales it up " << n << " times and equals the off-CPU seconds in section 2 of the Bottleneck Report.";
	cout << "\n\n" << (n > 1 ? "| Reason | Wait time (s) | Estimate for all switches (s) | Share of off-CPU | Blocked with work |\n| --- | --- | --- | --- | --- |\n"
						   : "| Reason | Wait time (s) | Share of off-CPU | Blocked with work |\n| --- | --- | --- | --- |\n");
	for (auto& p : v)
	{
		cout << "| " << p.first << " | " << numStr(p.second / 1e6, 2) << " | ";
		if (n > 1)
			cout << numStr(p.second * n / 1e6, 1) << " | ";
		cout << pctStr(p.second, W) << " | " << (blk[p.first] ? "yes" : "") << " |\n";
	}
	cout << "\n";
}

// off-CPU thread table: sorted by "blocked with work" time (idle threads sleep through the whole window, so sorting by total wait time shows nothing);
// with the raw/offcpu.txt of PerfMonitor, add the exact sleep/preemption time of all switches (T lines; tid names come from snap_end/threads)
void Analyzer::printOffcpuThreads(const std::function<string(const string&)>& topFuncs) const
{
	map<string, double> blockW;
	for (const auto& s : ds.stacks)
	{
		bool b = false;
		waitReason(s, &b);
		if (b)
			blockW[nm(s.f[0])] += s.w;
	}
	map<string, pair<double, double>> exact;   // thread name -> sleep and preemption microseconds of all switches
	if (!opt.offcpuTotals.empty())
	{
		string dir = opt.offcpuTotals.substr(0, opt.offcpuTotals.find_last_of('/') + 1);
		map<string, string> names;
		for (const char* snap : {"snap_start/threads", "snap_end/threads"})
		{
			ifstream f(dir + snap);
			string l;
			while (getline(f, l))
			{
				istringstream is(l);
				string tid, name;
				if (is >> tid >> name)
					names[tid] = name;
			}
		}
		ifstream f(opt.offcpuTotals);
		string l;
		while (getline(f, l))
		{
			istringstream is(l);
			string t, tid;
			double sleeps = 0, sleepUs = 0, maxSleep = 0, maxAt = 0, preempts = 0, preemptUs = 0;
			if (!(is >> t >> tid >> sleeps >> sleepUs >> maxSleep >> maxAt >> preempts >> preemptUs) || t != "T")
				continue;
			auto it = names.find(tid);
			if (it == names.end())
				continue;   // child processes that exited within the window (sh, cp, etc.)
			exact[it->second].first += sleepUs;
			exact[it->second].second += preemptUs;
		}
	}
	bool hasExact = !exact.empty();
	// Do not sort by it when the blocked-with-work time is too small (e.g. only a few preemptions); a thread with less than 10 ms counts as none
	const double BLOCK_SORT_MIN_US = 0.5e6, BLOCK_ROW_MIN_US = 10e3;
	double blockTotal = 0;
	for (auto it = blockW.begin(); it != blockW.end();)
		if (it->second < BLOCK_ROW_MIN_US)
			it = blockW.erase(it);
		else
			blockTotal += (it++)->second;
	if (blockTotal < BLOCK_SORT_MIN_US)
		blockW.clear();
	vector<pair<string, double>> v(threadW.begin(), threadW.end());
	sort(v.begin(), v.end(), [&](auto& a, auto& b) {
		double ba = blockW.count(a.first) ? blockW.at(a.first) : 0, bb = blockW.count(b.first) ? blockW.at(b.first) : 0;
		return ba != bb ? ba > bb : a.second > b.second;
	});
	cout << (!blockW.empty() ? "Sorted by \"blocked with work\" time (lock contention, kernel locks, IO, page faults, waiting for CPU after preemption); "
							 : "\"Blocked with work\" (lock contention, kernel locks, IO, page faults, waiting for CPU after preemption) totals less than 0.5 s, so the table is sorted by total wait time; ")
		 << "for idle threads waiting for events and timed sleeps, see the wait reasons table above. Times count only switches with a call stack"
		 << (hasExact ? "; the two \"all switches\" columns are the exact times of every switch-out/switch-in recorded by PerfMonitor (same as sections 2 and 4 of the Bottleneck Report)" : "") << ".\n\n";
	cout << "| Thread | Blocked with work (s) | Total wait (s) | Share of off-CPU |"
		 << (hasExact ? " All switches: sleep (s) | All switches: preempted (s) |" : "") << " Main application functions (cumulative share of total wait time) |\n"
		 << "| --- | --- | --- | --- |" << (hasExact ? " --- | --- |" : "") << " --- |\n";
	int shown = 0;
	for (auto& t : v)
	{
		double b = blockW.count(t.first) ? blockW.at(t.first) : 0;
		if ((b <= 0 && t.second / W * 100 < 0.5) || shown >= 20)   // b > 0: blocked with work >= 10 ms
			continue;
		shown++;
		cout << "| " << t.first << " | " << (b > 0 ? numStr(b / 1e6, 2) : string("—")) << " | " << numStr(t.second / 1e6, 1)
			 << " | " << pctStr(t.second, W) << " |";
		if (hasExact)
		{
			auto e = exact.find(t.first);
			if (e == exact.end())
				cout << " — | — |";
			else
				cout << " " << numStr(e->second.first / 1e6, 1) << " | " << numStr(e->second.second / 1e6, 2) << " |";
		}
		cout << " " << topFuncs(t.first) << " |\n";
	}
	cout << "\n";
}

void Analyzer::printThreads() const
{
	cout << "## 3. Thread distribution\n\n";
	// The application functions with the highest cumulative share in this thread
	auto topFuncs = [this](const string& thread) {
		map<int, double> inc;
		for (const auto& s : ds.stacks)
		{
			if (nm(s.f[0]) != thread)
				continue;
			set<int> seen;
			for (size_t i = 1; i < s.f.size(); i++)
				if (isApp(s, i) && seen.insert(s.f[i]).second)
					inc[s.f[i]] += s.w;
		}
		vector<pair<int, double>> iv(inc.begin(), inc.end());
		sort(iv.begin(), iv.end(), [](auto& a, auto& b) { return a.second > b.second; });
		string tops;
		int shown = 0;
		for (auto& p : iv)
		{
			if (shown >= 3)
				break;
			if (isEntry(p.first))
				continue;
			tops += (tops.empty() ? "" : "; ") + pretty(nm(p.first), 60) + " " + pctStr(p.second, W);
			shown++;
		}
		return tops.empty() ? string("—") : tops;
	};
	if (opt.offcpu)
		printOffcpuThreads(topFuncs);
	else
	{
		vector<pair<string, double>> v(threadW.begin(), threadW.end());
		sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
		cout << "| Thread | Share | Main application functions (cumulative share of all samples) |\n| --- | --- | --- |\n";
		for (auto& t : v)
		{
			if (t.second / W * 100 < 0.5)
				continue;
			cout << "| " << t.first << " | " << pctStr(t.second, W) << " | " << topFuncs(t.first) << " |\n";
		}
		cout << "\n";
	}
	printChildren();
	if (!entryIds.empty())
	{
		cout << "Thread entry functions (the bottom of most thread stacks passes through them; not hotspots, skipped in the thread distribution, call paths and cumulative time): ";
		int k = 0;
		for (int id : entryIds)
		{
			if (inclW[id] <= 0)
				continue;
			cout << (k++ ? ", " : "") << pretty(nm(id), 60);
		}
		cout << "\n\n";
	}

	// Hottest call paths of the main threads
	cout << (opt.offcpu ? "Call paths where the main threads wait most (application functions, callers above callees; paths of idle threads waiting for events also show up here):\n\n"
						: "Hottest call paths of the main threads (application functions, callers above callees):\n\n");
	vector<pair<string, double>> v(threadW.begin(), threadW.end());
	sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
	int shownThreads = 0;
	for (auto& t : v)
	{
		if (shownThreads >= 3 || t.second / W < 0.08)
			break;
		printHotPath(t.first, t.second);
		shownThreads++;
	}
}

void Analyzer::printHotPath(const string& thread, double threadWeight) const
{
	struct Node
	{
		double w = 0;
		map<int, Node> ch;
	};
	Node root;
	for (const auto& s : ds.stacks)
	{
		if (nm(s.f[0]) != thread)
			continue;
		Node* cur = &root;
		cur->w += s.w;
		for (size_t i = 1; i < s.f.size(); i++)
		{
			if (!isApp(s, i) || isEntry(s.f[i]))
				continue;
			cur = &cur->ch[s.f[i]];
			cur->w += s.w;
		}
	}
	cout << "**" << thread << "** (" << pctStr(threadWeight, W) << ")\n\n";
	if (root.ch.empty())
	{
		cout << "No recognizable application function in the samples of this thread (user-space symbols missing, see the data quality check).\n\n";
		return;
	}
	ostringstream lines;
	const Node* cur = &root;
	int depth = 0;
	while (!cur->ch.empty() && depth < 10)
	{
		const pair<const int, Node>* best = nullptr;
		for (auto& c : cur->ch)
			if (!best || c.second.w > best->second.w)
				best = &c;
		if (best->second.w / W < 0.02)
			break;
		lines << string(depth * 2, ' ') << pretty(nm(best->first), 90) << "  " << pctStr(best->second.w, W) << "\n";
		cur = &best->second;
		depth++;
	}
	if (depth == 0)
	{
		cout << (opt.offcpu ? "The waits of this thread are scattered; no application call path takes 2% or more of the total wait time.\n\n"
							: "The time of this thread is scattered; no application call path takes 2% or more of all samples.\n\n");
		return;
	}
	cout << "```\n" << lines.str() << "```\n\n";
}

void Analyzer::printTopLists() const
{
	cout << (opt.offcpu ? "## 4. Wait locations\n\n" : "## 4. Hotspots\n\n");
	vector<int> ids(N);
	for (size_t i = 0; i < N; i++)
		ids[i] = (int)i;

	if (opt.offcpu)
	{
		// All sample points are in kernel scheduler functions; count the user-space function at the moment of leaving the CPU instead (mostly system call wrappers or pthread functions)
		vector<double> leafU(N, 0);
		for (const auto& s : ds.stacks)
		{
			int i = innermostUser(s);
			if (i > 0)
				leafU[s.f[i]] += s.w;
		}
		cout << "### User-space function when leaving the CPU\n\n| Rank | Function | Share of off-CPU | Type |\n| --- | --- | --- | --- |\n";
		sort(ids.begin(), ids.end(), [&](int a, int b) { return leafU[a] > leafU[b]; });
		for (int r = 0, i = 0; i < (int)ids.size() && r < opt.top; i++)
		{
			if (leafU[ids[i]] <= 0)
				break;
			cout << "| " << ++r << " | " << pretty(nm(ids[i])) << " | " << pctStr(leafU[ids[i]], W) << " | "
				 << kindOf(ids[i]) << " |\n";
		}
	}
	else
	{
		cout << "### Self time (sample point directly in the function)\n\n| Rank | Function | Share | Type |\n| --- | --- | --- | --- |\n";
		sort(ids.begin(), ids.end(), [&](int a, int b) { return selfW[a] > selfW[b]; });
		for (int r = 0, i = 0; i < (int)ids.size() && r < opt.top; i++)
		{
			if (selfW[ids[i]] <= 0)
				break;
			cout << "| " << ++r << " | " << pretty(nm(ids[i])) << " | " << pctStr(selfW[ids[i]], W) << " | "
				 << kindOf(ids[i]) << " |\n";
		}
	}
	cout << (opt.offcpu ? "\n### Cumulative wait (including called functions, application functions only)\n\n| Rank | Function | Share of off-CPU |\n| --- | --- | --- |\n"
						: "\n### Cumulative time (including called functions, application functions only)\n\n| Rank | Function | Share |\n| --- | --- | --- |\n");
	sort(ids.begin(), ids.end(), [&](int a, int b) { return inclW[a] > inclW[b]; });
	int printed = 0;
	for (int r = 0, i = 0; i < (int)ids.size() && r < opt.top; i++)
	{
		const string& n = nm(ids[i]);
		if (inclW[ids[i]] <= 0)
			break;
		if (isLibName(n) || threadW.count(n) || isKernelId(ids[i]))
			continue;
		if (isEntry(ids[i]))
			continue;
		cout << "| " << ++r << " | " << pretty(n) << " | " << pctStr(inclW[ids[i]], W) << " |\n";
		printed++;
	}
	if (printed == 0)
		cout << "| — | No recognizable application function (user-space symbols missing) | — |\n";
	cout << "\n";
}

bool Analyzer::isKernelId(int id) const
{
	for (const auto& s : ds.stacks)
		for (size_t i = 1; i < s.f.size(); i++)
			if (s.f[i] == id)
				return s.k[i];
	return false;
}

string Analyzer::kindOf(int id) const
{
	const string& n = nm(id);
	if (isKernelId(id))
		return "kernel";
	if (isAddrFrame(n))
		return isLibName(n) ? "address (system library)" : "address (application)";
	if (isUnresolved(n))
		return "unresolved";
	if (isLibName(n))
		return "library/runtime";
	return "application";
}

void Analyzer::addCallerDetails(Finding& f, const set<string>& targets) const
{
	auto callers = appCallers(targets);
	for (auto& c : callers)
		f.details.push_back("Caller " + pretty(c.first, 90) + ": " + pctStr(c.second, W));
	auto bt = byThread(targets);
	f.where = whereOf(callers.empty() ? "" : callers[0].first, bt.empty() ? "" : bt[0].first);
	if (!bt.empty())
	{
		string s = "Threads: ";
		for (size_t i = 0; i < bt.size() && i < 4; i++)
			s += (i ? ", " : "") + bt[i].first + " " + pctStr(bt[i].second, W);
		f.details.push_back(s);
	}
}

bool Analyzer::over(double w) const { return W > 0 && 100.0 * w / W >= opt.minPct; }

// ---- off-CPU rules: only "blocked with work" waits count (lock contention, kernel locks, IO, page faults, preemption); idle waits are not problems ----

static const double OFFCPU_FLAG_US = 500e3; // one kind of wait totaling 0.5 s among switches with a call stack (in reality about N times more with -C N)

// Kernel threads that do disk IO for other tasks: file system journal, block device layer, work queues
static bool isIoKernelThread(const string& name)
{
	return name.rfind("jbd2/", 0) == 0 || name.rfind("kworker/", 0) == 0 || name.rfind("mmcqd/", 0) == 0 ||
		   name.rfind("kblockd", 0) == 0 || name.rfind("flush-", 0) == 0 || name.rfind("writeback", 0) == 0;
}

Finding Analyzer::waitFinding(const string& reason, const string& title) const
{
	Finding f;
	f.title = title;
	map<string, double> th, callers;
	// When the disk writes are mainly the capture tool's own perf.data, IO / kernel lock waits of kernel IO threads are not an application problem
	bool skipIo = collectorIo() && (reason == "disk/file IO" || reason.rfind("kernel lock", 0) == 0);
	for (const auto& s : ds.stacks)
	{
		if (waitReason(s) != reason)
			continue;
		if (skipIo && isIoKernelThread(nm(s.f[0])))
		{
			collSkippedW += s.w;
			continue;
		}
		f.weight += s.w;
		th[nm(s.f[0])] += s.w;
		for (size_t i = s.f.size() - 1; i >= 1; i--)
			if (isApp(s, i) && !isEntry(s.f[i]))
			{
				callers[nm(s.f[i])] += s.w;
				break;
			}
	}
	auto top = [](const map<string, double>& m)
	{
		vector<pair<string, double>> v(m.begin(), m.end());
		sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
		return v;
	};
	f.details.push_back("Total wait " + numStr(f.weight / 1e6, 2) + " s (" + pctStr(f.weight, W) + " of off-CPU)");
	auto c = top(callers);
	for (size_t i = 0; i < c.size() && i < 5; i++)
		f.details.push_back("Application function " + pretty(c[i].first, 90) + ": " + numStr(c[i].second / 1e6, 2) + " s");
	auto t = top(th);
	f.where = whereOf(c.empty() ? "" : c[0].first, t.empty() ? "" : t[0].first);
	if (!t.empty())
	{
		string x = "Threads: ";
		for (size_t i = 0; i < t.size() && i < 4; i++)
			x += (i ? ", " : "") + t[i].first + " " + numStr(t[i].second / 1e6, 2) + " s";
		f.details.push_back(x);
	}
	return f;
}

void Analyzer::detectOffCpu()
{
	auto flagged = [&](double w) { return w >= OFFCPU_FLAG_US || over(w); };
	// 1. Mutex / rwlock contention (by call site)
	{
		double lw = 0;
		for (auto& ls : lockSites)
			lw += ls.w;
		if (flagged(lw))
		{
			Finding f;
			f.title = "Lock contention: threads waiting for a mutex / rwlock";
			f.weight = lw;
			for (size_t i = 0; i < lockSites.size() && i < 5; i++)
				f.details.push_back(lockSites[i].kind + " " + lockSites[i].site + ": waited " +
									numStr(lockSites[i].w / 1e6, 2) + " s (" + pctStr(lockSites[i].w, W) + ")");
			f.advice = "While waiting for a lock the thread cannot do its work. Shorten the critical sections (move slow operations, IO, logging and cross-thread calls out of the lock), "
					   "or split one big lock into several; use the CPU Flame Graph to see what the lock holder does inside the lock.";
			f.effort = "medium";
			f.action = "Shorten the critical sections (move slow operations, IO and logging out of the lock), or split the big lock into several";
			if (!lockSites.empty())
				f.where = lockSites[0].kind + " " + pretty(lockSites[0].site, 60);
			findings.push_back(f);
		}
	}
	// 2. Kernel locks
	{
		Finding f = waitFinding("kernel lock (mutex/rwsem/semaphore)", "Waiting for kernel locks (several threads accessing the same file/device/memory mapping)");
		if (flagged(f.weight))
		{
			f.advice = "Kernel lock contention is common when several threads read and write the same file or device at the same time, or call mmap/munmap or change the heap size often (mmap_sem). "
					   "See which system calls the application functions above make; let one thread handle the concurrent accesses serially, or reduce mmap/munmap.";
			f.effort = "medium";
			f.action = "Let one thread handle concurrent accesses to the same file/device serially, reduce mmap/munmap";
			findings.push_back(f);
		}
	}
	// 3. Disk/file IO
	{
		Finding f = waitFinding("disk/file IO", "Waiting for disk/file IO");
		if (flagged(f.weight))
		{
			f.advice = "Threads are waiting to read/write flash/the file system (including fsync and log flushing). Move file IO to a dedicated thread, "
					   "merge small writes and call fsync less often; do not write files directly in threads that handle messages or timed tasks.";
			f.effort = "medium";
			f.action = "Move file IO to a dedicated thread, merge small writes, reduce fsync";
			findings.push_back(f);
		}
	}
	// 4. Page faults
	{
		Finding f = waitFinding("page fault (reading pages from disk)", "Waiting for pages to be read from flash on page faults");
		if (flagged(f.weight))
		{
			f.advice = "The accessed code or file-mapped pages are not in memory and must be read from flash (this also happens when pages are reclaimed under memory pressure and accessed again). "
					   "Check the free memory and page cache reclaim (section 6 of the Bottleneck Report), reduce mmap of large files, or touch key data in advance at startup.";
			f.effort = "medium";
			f.action = "Check free memory and page cache reclaim, reduce mmap of large files or touch key data in advance";
			findings.push_back(f);
		}
	}
	// 5. Waiting for CPU after preemption
	{
		Finding f = waitFinding(R_PREEMPT, "Waiting for CPU after preemption (CPU contention)");
		if (flagged(f.weight))
		{
			f.advice = "The thread can run but the CPU is taken by other threads. See the CPU Flame Graph and section 4 of the Bottleneck Report for who is using the CPU; "
					   "raise the priority of time-sensitive threads, or lower the priority of background threads.";
			f.effort = "medium";
			f.action = "Find the threads using the CPU (CPU Flame Graph), adjust the priorities of time-sensitive and background threads";
			findings.push_back(f);
		}
	}
	sort(findings.begin(), findings.end(), [](const Finding& a, const Finding& b) { return a.weight > b.weight; });
}

void Analyzer::detect()
{
	if (opt.offcpu)
	{
		detectOffCpu();
		return;
	}
	// 1. gettid
	{
		double w = inclOf({"gettid", "__gettid"});
		if (over(w))
		{
			Finding f;
			f.title = "Frequent gettid calls to get the thread ID";
			f.weight = w;
			addCallerDetails(f, {"gettid", "__gettid"});
			f.advice = "Every gettid is a system call. Get it once at thread entry and cache it (local variable or "
					   "thread_local); do not call it repeatedly in loops, logging or locking paths.";
			f.effort = "very small";
			f.action = "Get the thread ID once at thread entry and cache it, do not call it repeatedly in loops and logging";
			findings.push_back(f);
		}
	}
	// 2. Getting the time
	{
		set<string> t = {"clock_gettime", "__clock_gettime", "gettimeofday", "__gettimeofday", "time"};
		double w = inclOf(t);
		if (over(w))
		{
			Finding f;
			f.title = "Frequent system time queries";
			f.weight = w;
			addCallerDetails(f, t);
			double sys = 0;
			for (auto& p : syscallWrapperW)
				if (t.count(stripVersion(p.first)))
					sys += p.second;
			if (sys > 0)
			{
				string why = kernelArch == "arm64" ? " (not on the vDSO fast path, common for 32-bit programs on a 64-bit kernel)"
							 : kernelArch == "arm"
								 ? " (not on the vDSO fast path, common when a 32-bit ARM kernel has vDSO disabled or the clock source does not support it)"
								 : " (not on the vDSO fast path)";
				f.details.push_back("Of which entering the kernel: " + pctStr(sys, W) + why);
			}
			f.advice = "Get the time only once per processing cycle and reuse it; where precision matters little, use a cached timestamp.";
			f.effort = "small";
			f.action = "Get the time only once per processing cycle and reuse it";
			findings.push_back(f);
		}
	}
	// 3. 64-bit software division
	{
		set<string> t = {"__udivmoddi4", "__aeabi_uldivmod", "__aeabi_ldivmod", "__divdi3", "__udivdi3", "__moddi3",
			"__umoddi3", "__divmoddi4"};
		double w = inclOf(t);
		if (over(w))
		{
			Finding f;
			f.title = "64-bit integer software division (__udivmoddi4 etc.)";
			f.weight = w;
			addCallerDetails(f, t);
			f.advice = "32-bit ARM has no 64-bit division instruction; / and % on int64/uint64 are done in software and are expensive. Common in time unit conversion; "
					   "convert only once per cycle, use shift or multiplication approximations, or keep one time unit throughout to avoid division.";
			f.effort = "small";
			f.action = "Use one time unit, convert once per cycle, or use shifts/multiplication instead of 64-bit division";
			findings.push_back(f);
		}
	}
	// 4. Sort comparison functions (qsort callbacks, etc.)
	for (int id = 0; id < (int)N; id++)
	{
		const string& n = nm(id);
		string low = toLower(n);
		bool isCmp = (contains(low, "compare") || contains(low, "cmp")) && !startsWith(low, "memcmp") &&
					 !startsWith(low, "strcmp") && !startsWith(low, "strncmp") && !contains(low, "strcasecmp") &&
					 !isLibName(n);
		if (!isCmp || !over(selfW[id]))
			continue;
		// Count caller types: library function/stack bottom -> callback-style sort
		double viaLib = 0, total = 0;
		map<string, double> thr;
		for (const auto& s : ds.stacks)
		{
			for (size_t i = s.f.size(); i-- > 1;)
			{
				if (s.f[i] != id)
					continue;
				total += s.w;
				thr[nm(s.f[0])] += s.w;
				if (i == 1 || isLibName(nm(s.f[i - 1])) || isRootAnomaly(nm(s.f[i - 1])))
					viaLib += s.w;
				break;
			}
		}
		string mainThread;
		double mt = 0;
		for (auto& p : thr)
			if (p.second > mt)
			{
				mt = p.second;
				mainThread = p.first;
			}
		// Samples of unresolved libc internal functions in the same thread (the sort algorithm itself)
		double libInternal = 0;
		for (const auto& s : ds.stacks)
			if (nm(s.f[0]) == mainThread && startsWith(nm(s.f.back()), "[libc"))
				libInternal += s.w;
		Finding f;
		f.title = "Comparison function " + pretty(n, 70) + " called frequently (probably repeated sorting)";
		f.weight = inclW[id] + libInternal;
		f.details.push_back("Comparison function self: " + pctStr(selfW[id], W));
		if (total > 0)
			f.details.push_back("Share called by library functions or broken stacks: " + pctStr(viaLib, total).substr(0) +
								" (typical of library callbacks such as qsort)");
		if (!mainThread.empty())
		{
			double tw = threadW.count(mainThread) ? threadW.at(mainThread) : 0;
			f.details.push_back("Mainly in thread " + mainThread + " (the thread has " + pctStr(tw, W) +
								" in total); libc internal functions in the same thread " + pctStr(libInternal, W) +
								", comparison function + sort itself as a share of the thread: about " +
								(tw > 0 ? pctStr(selfW[id] + libInternal, tw) : string("?")));
		}
		f.advice = "If qsort/std::sort is called on the whole list every cycle, use a min-heap (std::priority_queue) or sorted insertion instead, "
				   "and process only new and expired elements; also check whether the comparison function itself has unnecessary overhead.";
		f.effort = "medium";
		f.action = "Use a min-heap or sorted insertion instead of sorting the whole list every cycle";
		f.where = whereOf(n, mainThread);
		findings.push_back(f);
	}
	// 5. map/unordered_map with string keys
	{
		double w = 0;
		set<string> rbNames;
		for (int id = 0; id < (int)N; id++)
		{
			const string& n = nm(id);
			bool rb = (contains(n, "_Rb_tree<std::__cxx11::basic_string") || contains(n, "_Rb_tree<std::string") ||
					   contains(n, "map<std::__cxx11::basic_string") ||
					   contains(n, "_Hashtable<std::__cxx11::basic_string"));
			if (rb)
				rbNames.insert(n);
		}
		if (!rbNames.empty())
			w = inclOf(rbNames);
		set<string> strOps = {"memcmp", "strcmp", "strlen", "strncmp"};
		double strW = 0;
		for (int id = 0; id < (int)N; id++)
		{
			const string& n = stripVersion(nm(id));
			if (strOps.count(n) ||
				(startsWith(n, "std::__cxx11::basic_string") &&
					(contains(n, "_M_construct") || contains(n, "_M_replace") || contains(n, "_M_assign") ||
						contains(n, "compare") || contains(n, "basic_string("))) ||
				contains(n, "basic_string<char, std::char_traits<char>, std::allocator<char> >::_M_construct"))
				strW += selfW[id];
		}
		if (over(w) || (over(strW) && !rbNames.empty()))
		{
			Finding f;
			f.title = "std::map lookups with string keys and string operations";
			f.weight = w + strW;
			f.details.push_back("Red-black tree/hash table (string keys): " + pctStr(w, W));
			f.details.push_back("String compare/length/construct/assign (memcmp, strlen, std::string, etc.) self: " + pctStr(strW, W));
			for (auto& c : appCallers(rbNames))
			{
				f.details.push_back("Lookup caller " + pretty(c.first, 90) + ": " + pctStr(c.second, W));
				if (f.where.empty())
					f.where = whereOf(c.first, "");
			}
			f.advice =
				"Attributes/configuration are looked up by name string on hot paths. Resolve the names to indexes, enums or cached pointers at initialization and access them directly in the cycle; "
				"avoid building temporary std::string objects for lookups (use std::string_view or the transparent comparator std::less<>).";
			f.effort = "medium";
			f.action = "Resolve names to indexes/pointers at initialization and cache them, access them directly in the cycle";
			findings.push_back(f);
		}
	}
	// 6. select/poll/epoll/nanosleep polling
	{
		set<string> t = {"select", "__select", "pselect", "poll", "__poll", "ppoll", "epoll_wait", "epoll_pwait",
			"nanosleep", "__nanosleep", "clock_nanosleep", "usleep", "sleep"};
		double w = inclOf(t);
		if (over(w))
		{
			Finding f;
			f.title = "Waiting calls such as select/poll/sleep use CPU (probably polling with short timeouts)";
			f.weight = w;
			for (auto& bt : byThread(t))
			{
				double tw = threadW.count(bt.first) ? threadW.at(bt.first) : 0;
				if (bt.second / W * 100 < opt.minPct)
					continue;
				f.details.push_back("Thread " + bt.first + ": " + pctStr(bt.second, W) + " (" +
									(tw > 0 ? pctStr(bt.second, tw) : string("?")) + " of the thread)");
				if (f.where.empty())
					f.where = "thread " + bt.first;
			}
			int dsId = ds.names.find("do_select");
			if (dsId >= 0 && selfW[dsId] > 0)
				f.details.push_back("Kernel do_select self: " + pctStr(selfW[dsId], W));
			f.advice = "Blocking waits use no CPU themselves; a clear share means the thread is woken up often. Check whether the select/poll timeout is too short "
					   "or sleep is used for polling in a loop; use longer timeouts or pure event-driven code where possible.";
			f.effort = "small";
			f.action = "Use longer select/poll timeouts or pure event-driven code, avoid polling with short timeouts";
			findings.push_back(f);
		}
	}
	// 7. Memory allocation
	{
		set<string> t = {"malloc", "free", "cfree", "realloc", "calloc", "_int_malloc", "_int_free", "_int_realloc",
			"_int_memalign", "malloc_consolidate", "operator new(unsigned int)", "operator new(unsigned long)",
			"operator delete(void*)", "operator new", "operator delete", "memalign"};
		double w = inclOf(t);
		if (over(w * 0.5) && over(w))
		{
			Finding f;
			f.title = "Frequent memory allocation/free";
			f.weight = w;
			addCallerDetails(f, t);
			f.advice =
				"Check temporary objects, std::string/std::vector copies and Json object construction in hot loops; reduce allocations with reserve, object reuse, "
				"passing by reference or move.";
			f.effort = "medium";
			f.action = "Reduce temporary objects and copies on hot paths (reserve, object reuse, pass by reference, move)";
			findings.push_back(f);
		}
	}
	// 8. Locks/synchronization
	{
		set<string> t = {"sem_wait", "sem_trywait", "sem_timedwait", "sem_post", "pthread_mutex_lock",
			"pthread_mutex_unlock", "__pthread_mutex_lock", "__pthread_mutex_unlock_usercnt", "pthread_cond_wait",
			"pthread_cond_timedwait", "__lll_lock_wait", "PosixSemTake", "PosixSemGive"};
		double w = inclOf(t);
		if (over(w))
		{
			Finding f;
			f.title = "Lock and semaphore operations";
			f.weight = w;
			addCallerDetails(f, t);
			f.advice = "Non-blocking operations such as sem_trywait "
					   "amount to busy waiting when retried in a loop. Check for polling-style locking, and the lock granularity and hold time.";
			f.effort = "medium";
			f.action = "Remove trylock-style busy waiting in loops, reduce the lock granularity and hold time";
			findings.push_back(f);
		}
	}
	// 9. JSON parsing
	{
		set<string> t;
		for (int id = 0; id < (int)N; id++)
		{
			const string& n = nm(id);
			if (startsWith(n, "Json::Reader::") || startsWith(n, "nlohmann::") || contains(n, "json_parse") ||
				startsWith(n, "json_tokener_"))
				t.insert(n);
		}
		double w = t.empty() ? 0 : inclOf(t);
		if (over(w))
		{
			Finding f;
			f.title = "JSON parsing";
			f.weight = w;
			addCallerDetails(f, t);
			f.advice = "Check whether the same JSON string is parsed repeatedly on periodic paths; parse it once and cache the result.";
			f.effort = "medium";
			f.action = "Parse the same JSON only once and cache the result";
			findings.push_back(f);
		}
	}
	// 10. Overall share of system calls
	if (W > 0 && syscallW / W > 0.2)
	{
		Finding f;
		f.title = "Overall share of system calls is high";
		f.weight = syscallW;
		vector<pair<string, double>> v(syscallWrapperW.begin(), syscallWrapperW.end());
		sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
		for (size_t i = 0; i < v.size() && i < 5; i++)
			f.details.push_back(pretty(v[i].first) + ": " + pctStr(v[i].second, W));
		f.advice =
			"Entering the kernel has a fixed cost of its own; once the top kinds of calls above (gettid, polling, getting the time) are handled, this share drops clearly.";
		f.effort = "—";
		f.action = "Drops once the top kinds of calls above (gettid, polling, getting the time) are handled";
		findings.push_back(f);
	}

	sort(findings.begin(), findings.end(),
		[](const Finding& a, const Finding& b)
		{
			// "Overall share of system calls" is a summary item, put it last
			bool as = startsWith(a.title, "Overall share of system calls"), bs = startsWith(b.title, "Overall share of system calls");
			if (as != bs)
				return bs;
			return a.weight > b.weight;
		});
}

void Analyzer::printFindings() const
{
	cout << "## 5. Rule check results\n\n";
	if (opt.offcpu && opt.collectorKb > 0 && opt.diskWriteKb > 0)
	{
		cout << "The disk written most in the capture window received " << numStr(opt.diskWriteKb / 1024, 1) << " MB in total, of which about "
			 << numStr(opt.collectorKb / 1024, 1) << " MB (" << pctStr(min(opt.collectorKb, opt.diskWriteKb), opt.diskWriteKb)
			 << ") is the perf.data written by the capture tool itself";
		if (collectorIo())
			cout << "; the disk/file IO and kernel lock waits of kernel IO threads such as jbd2 and kworker ("
				 << numStr(collSkippedW / 1e6, 2) << " s among switches with a call stack) are mainly caused by it and are not counted in the rule checks";
		cout << ".\n\n";
	}
	if (findings.empty())
	{
		if (opt.offcpu)
			cout << "No \"blocked with work\" waits such as lock contention, kernel locks, IO, page faults or waiting for CPU were found (threshold: a total of "
				 << numStr(OFFCPU_FLAG_US / 1e6, 1) << " s among switches with a call stack, or " << opt.minPct << "%).\n\n";
		else
			cout << "No rule matched (threshold " << opt.minPct << "%).\n\n";
		return;
	}
	int i = 0;
	for (const auto& f : findings)
	{
		cout << "### " << ++i << ". " << f.title << " (about " << pctStr(f.weight, W) << ")\n\n";
		for (const auto& d : f.details)
			cout << "- " << d << "\n";
		cout << "\nAdvice: " << f.advice << "\n\n";
	}
	// The optimization priority is in the problem table of "6. Summary of findings"
}

vector<const Finding*> Analyzer::prioritized() const
{
	// Sort by "share / effort": smaller effort comes first; effort "—" marks summary rules, which are not problems that can be fixed in code
	auto cost = [](const string& e) { return e == "very small" ? 1.0 : e == "small" ? 1.5 : e == "medium" ? 2.5 : 4.0; };
	vector<const Finding*> v;
	for (auto& f : findings)
		if (f.effort != "—")
			v.push_back(&f);
	stable_sort(v.begin(), v.end(),
		[&](const Finding* a, const Finding* b) { return a->weight / cost(a->effort) > b->weight / cost(b->effort); });
	return v;
}

void Analyzer::printCaveats() const
{
	cout << "## 7. Notes\n\n";
	if (opt.offcpu)
	{
		cout << "- All shares are relative to the total off-CPU time (switches with a call stack); it is normal for idle threads waiting for events and timed sleeps to take most of it.\n";
		cout << "- off-CPU only shows the time threads spend off the CPU; for the time threads use the CPU, see the CPU Flame Graph and the Hotspot Report.\n";
		cout << "- Only switches with a call stack are counted (with -C N, 1 in every N switches); the wait time is the sum of the actual durations of these switches, "
				"not the total of all switches; the \"estimate for all switches\" in the wait reasons table scales it up N times, and the two \"all switches\" columns of the thread table are exact values "
				"(they need raw/offcpu.txt from the PerfMonitor results).\n";
	}
	else
	{
		cout << "- All shares are relative to all samples; different rules may overlap (e.g. gettid is also counted in the overall share of system calls).\n";
		cout << "- The CPU Flame Graph only shows time spent on the CPU; time threads spend blocked, waiting for locks or waiting for IO does not appear there.\n";
	}
	if (ds.inputFormat == "folded stacks")
		cout << "- With folded stacks input, kernel functions are recognized heuristically by name; using perf script "
				"output as input gives an exact kernel/user-space split.\n";
	cout << "\n";
}

// Summary of findings (section 6, before the notes): lists in one place the problems from the previous sections that need fixing and optimizing; idle waits and explanatory content are left out
void Analyzer::printSummary() const
{
	cout << "## 6. Summary of findings\n\n";
	vector<const Finding*> todo = prioritized();
	vector<const Finding*> refs; // summary rules, for reference only
	for (auto& f : findings)
		if (f.effort == "—")
			refs.push_back(&f);

	// Impact: share of samples for CPU hotspots; wait time and share for off-CPU (plus the estimate for all switches with -C N)
	auto impact = [&](const Finding& f)
	{
		if (!opt.offcpu)
			return pctStr(f.weight, W);
		string x = numStr(f.weight / 1e6, 2) + " s (" + pctStr(f.weight, W) + ")";
		if (opt.switchPeriod > 1)
			x += ", about " + numStr(f.weight * opt.switchPeriod / 1e6, 1) + " s over all switches";
		return x;
	};
	auto cell = [](string t)
	{
		// A | in a table cell would be taken as a separator
		for (size_t p = 0; (p = t.find('|', p)) != string::npos; p += 2)
			t.replace(p, 1, "\\|");
		return t.empty() ? string("—") : t;
	};

	// CPU hotspots: application functions with high self time that no rule covers; confirm them manually with the flame graph
	vector<pair<int, string>> manual; // function id -> main thread
	if (!opt.offcpu && W > 0)
	{
		double minW = W * max(5.0, opt.minPct) / 100;
		vector<int> ids;
		for (int id = 0; id < (int)N; id++)
			if (selfW[id] >= minW && kindOf(id) == "application" && !isEntry(id) && !threadW.count(nm(id)))
				ids.push_back(id);
		sort(ids.begin(), ids.end(), [&](int a, int b) { return selfW[a] > selfW[b]; });
		for (int id : ids)
		{
			string name = pretty(nm(id), 60);
			bool covered = false;
			for (auto& f : findings)
			{
				if (f.where.find(name) != string::npos || f.title.find(name) != string::npos)
					covered = true;
				for (auto& d : f.details)
					if (d.find(name) != string::npos)
						covered = true;
			}
			if (covered)
				continue;
			map<string, double> th;
			for (const auto& st : ds.stacks)
				if (st.f.size() > 1 && st.f.back() == id)
					th[nm(st.f[0])] += st.w;
			string top;
			double tw = 0;
			for (auto& p : th)
				if (p.second > tw)
				{
					tw = p.second;
					top = p.first;
				}
			manual.push_back(make_pair(id, top));
			if (manual.size() >= 3)
				break;
		}
	}

	// Conclusion
	ostringstream c;
	if (opt.offcpu)
	{
		if (todo.empty())
			c << "No wait problems that need fixing were found: the waits are mainly idle threads waiting for events or timed sleeps, which is normal.";
		else
			c << "Found " << todo.size() << " kinds of \"blocked with work\" waits that need fixing (threads want to work but are waiting); handle them in the priority order of the table below.";
	}
	else
	{
		if (todo.empty() && manual.empty())
			c << "No hotspot problems that need optimizing were found.";
		else if (todo.empty())
			c << "The rules matched no problem that can be fixed directly in code; " << manual.size() << " application functions have high usage and need to be confirmed with the flame graph.";
		else
			c << "Found " << todo.size() << " problems that need optimizing; handle them in the priority order of the table below"
			  << (manual.empty() ? "" : "; another " + to_string(manual.size()) + " application functions have high usage and need manual confirmation") << ".";
		double cpuSec = cpuSeconds();
		if (cpuSec >= 0 && opt.duration > 0 && cpuSec / opt.duration < 0.2 && !(todo.empty() && manual.empty()))
			c << " The average CPU usage of the process is only about " << numStr(100.0 * cpuSec / opt.duration, 1)
			  << "% of one core, so optimizing gives a limited absolute gain in overall CPU; to investigate high load or stalls, capture while the problem happens.";
	}
	if (!dataIssues.empty())
		c << " Another " << dataIssues.size() << " data problems affect how far the analysis can be trusted; fix them first, then capture and analyze again.";
	cout << "**Conclusion**: " << c.str() << "\n\n";

	if (!todo.empty())
	{
		cout << (opt.offcpu ? "### Wait problems to fix\n\n" : "### Problems to optimize\n\n");
		cout << "| Priority | Problem | " << (opt.offcpu ? "Wait time" : "Share") << " | Main location | Fix | Effort |\n"
			 << "| --- | --- | --- | --- | --- | --- |\n";
		int r = 0;
		for (auto* f : todo)
			cout << "| " << ++r << " | " << cell(f->title) << " | " << impact(*f) << " | " << cell(f->where) << " | "
				 << cell(f->action.empty() ? f->advice : f->action) << " | " << f->effort << " |\n";
		cout << "\nFor detailed data and full advice, see \"5. Rule check results\".\n\n";
	}

	if (!manual.empty())
	{
		cout << "### Hotspots to confirm manually\n\nApplication functions not covered by the rules but with a self time of at least " << numStr(max(5.0, opt.minPct))
			 << "%; check with the CPU Flame Graph whether they can be optimized:\n\n";
		for (auto& m : manual)
			cout << "- " << pretty(nm(m.first)) << ": self " << pctStr(selfW[m.first], W)
				 << (m.second.empty() ? "" : " (thread " + m.second + ")") << "\n";
		cout << "\n";
	}

	if (!dataIssues.empty())
	{
		cout << "### Data problems that affect the analysis\n\n";
		for (auto& d : dataIssues)
			cout << "- " << d << "\n";
		cout << "\n";
	}

	if (!refs.empty())
	{
		cout << "### Reference\n\n";
		for (auto* f : refs)
			cout << "- " << f->title << " (" << impact(*f) << "): " << f->action << "\n";
		cout << "\n";
	}
}

bool Analyzer::writeAddrList(const string& path) const
{
	ofstream out(path);
	if (!out)
		return false;
	struct Row
	{
		string file;
		string addr;
		double self, incl;
	};
	vector<Row> rows;
	for (const auto& p : ds.addrDso)
	{
		int id = ds.names.find(p.first);
		if (id < 0)
			continue;
		size_t pos = p.first.rfind("+0x");
		rows.push_back({p.second, p.first.substr(pos + 1), selfW[id], inclW[id]});
	}
	sort(rows.begin(), rows.end(),
		[](const Row& a, const Row& b)
		{
			if (a.self != b.self)
				return a.self > b.self;
			return a.incl > b.incl;
		});
	out << "# perf_analyzer address list  total samples " << numStr(W) << "\n";
	out << "# file path\tlink address\tself samples\tcumulative samples\n";
	for (const auto& r : rows)
		out << r.file << '\t' << r.addr << '\t' << numStr(r.self) << '\t' << numStr(r.incl) << '\n';
	cerr << "Address list written: " << path << " (" << rows.size() << " addresses)\n";
	return true;
}

// Child processes (--children): child processes forked by the captured process, with launches and samples summed by command chain
void Analyzer::printChildren() const
{
	if (!opt.children || ds.children.empty())
		return;
	vector<pair<string, const ChildStat*>> v;
	double launches = 0, w = 0;
	for (auto& c : ds.children)
	{
		v.emplace_back(c.first, &c.second);
		launches += c.second.launches;
		w += c.second.w;
	}
	sort(v.begin(), v.end(), [](auto& a, auto& b)
		 { return a.second->w != b.second->w ? a.second->w > b.second->w : a.second->launches > b.second->launches; });
	const string unit = opt.offcpu ? "wait time" : "samples";
	cout << "### Child processes (external commands started by system / popen etc.)\n\n";
	cout << "During the capture the captured process started " << (long long)launches << " child processes, taking " << pctStr(w, W) << " of all " << unit
		 << ". The call stacks of the child processes (mostly the dynamic linker loading the program and the shell parsing the command) are merged; in the flame graph they show as "
			"\"thread that started it → child process: command chain → exec program\".\n\n";
	cout << "| Command chain | Launches | Share | Started by thread |\n| --- | --- | --- | --- |\n";
	for (auto& c : v)
	{
		string parents;
		vector<pair<string, double>> pv(c.second->parents.begin(), c.second->parents.end());
		sort(pv.begin(), pv.end(), [](auto& a, auto& b) { return a.second > b.second; });
		for (auto& p : pv)
			parents += (parents.empty() ? "" : ", ") + p.first + " (" + to_string((long long)p.second) + " times)";
		string name = c.first.substr(c.first.find(": ") + 2);
		cout << "| " << name << " | " << (long long)c.second->launches << " | " << pctStr(c.second->w, W) << " | " << parents
			 << " |\n";
	}
	cout << "\n";
	if (!opt.offcpu && W > 0 && w / W >= 0.2)
		cout << "Child processes take a large share: every fork + exec copies page tables and loads dynamic libraries, which is very expensive on the board. "
				"Frequently run commands such as cp / cat / rm can be replaced by direct C calls (open/read/write, rename, unlink, etc.).\n\n";
}

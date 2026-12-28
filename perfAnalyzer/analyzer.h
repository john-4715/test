// analyzer.h - statistical analysis and report output
#pragma once

#include <functional>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "dataset.h"
#include "options.h"

// One rule check result
struct Finding
{
	std::string title;
	double weight = 0; // samples involved
	std::vector<std::string> details;
	std::string advice;
	std::string effort; // effort to change
	std::string action; // one-line fix (used by the summary of findings)
	std::string where;	// main location: application function or thread (used by the summary of findings)
};

class Analyzer
{
  public:
	Analyzer(Dataset& d, const Options& o) : ds(d), opt(o), N(ds.names.size()) {}

	void run();

	// Write the address list: file path, link address, self samples, cumulative samples (--addr-list)
	bool writeAddrList(const std::string& path) const;

  private:
	Dataset& ds;
	const Options& opt;
	size_t N;
	double W = 0;
	mutable double collSkippedW = 0; // kernel IO thread waits caused by the capture tool writing to disk (not counted in the rule checks)
	bool collectorIo() const { return opt.collectorKb > 0 && opt.diskWriteKb > 0 && opt.collectorKb >= 0.5 * opt.diskWriteKb; }

	std::vector<double> selfW, inclW;
	std::map<std::string, double> threadW;
	double kernelLeafW = 0, syscallW = 0;
	std::map<std::string, double> syscallWrapperW; // user-space system call wrapper function -> samples
	std::vector<Finding> findings;
	std::string kernelArch; // kernel architecture inferred from kernel function names
	std::set<int> entryIds; // thread entry wrapper functions (application functions at the bottom of most thread stacks)
	bool isEntry(int id) const { return entryIds.count(id) > 0; }
	void detectEntryFrames();

	const std::string& nm(int id) const;
	bool isApp(const Stack& s, size_t i) const;

	// ---- Aggregation ----
	void aggregate();

	// Samples containing any of the target functions (each sample counted once)
	double inclOf(const std::set<std::string>& targets, const std::string& thread = "") const;

	// Nearest application callers of the target functions
	std::vector<std::pair<std::string, double>> appCallers(const std::set<std::string>& targets, size_t n = 5) const;

	// Share of the target functions in each thread
	std::vector<std::pair<std::string, double>> byThread(const std::set<std::string>& targets) const;

	// ---- Output ----
	void printHeader() const;

	void printQuality();
	std::vector<std::string> dataIssues; // data problems that affect how far the conclusions can be trusted and need fixing (one line each, used by the summary of findings)

	void printOverview() const;

	void printThreads() const;
	void printOffcpuThreads(const std::function<std::string(const std::string&)>& topFuncs) const;

	// Child process statistics (--children)
	void printChildren() const;

	// Walk down the child with the largest cumulative share and print the main call path of the thread
	void printHotPath(const std::string& thread, double threadWeight) const;

	void printTopLists() const;

	bool isKernelId(int id) const;

	std::string kindOf(int id) const;

	// ---- Rule checks ----
	void addCallerDetails(Finding& f, const std::set<std::string>& targets) const;

	bool over(double w) const;

	void detect();

	// ---- off-CPU: lock and synchronization waits (mutex / rwlock / condition variable / semaphore, told apart by the user-space pthread function) ----
	struct LockSite
	{
		std::string kind, site;
		double w = 0;
		std::map<std::string, double> threads;
	};
	std::map<std::string, double> lockKindW; // type -> wait time (us)
	std::vector<LockSite> lockSites;		 // mutex / rwlock by call site, sorted by wait time, descending
	double futexW = 0;						 // time with a futex wait in the kernel stack
	void collectLockWaits();
	void printLockWaits() const;
	// Wait reason of one off-CPU call stack (by kernel stack and user-space pthread function); blocking = the thread has work to do but is waiting
	std::string waitReason(const Stack& s, bool* blocking = nullptr) const;
	int innermostUser(const Stack& s) const; // index of the user-space frame closest to the sample point, 0 if none
	void printWaitReasons() const;
	void detectOffCpu();
	Finding waitFinding(const std::string& reason, const std::string& title) const;

	void printFindings() const;
	// Problems that can be fixed in code, sorted by "share / effort" (for the problem table of the summary of findings)
	std::vector<const Finding*> prioritized() const;

	void printCaveats() const;

	// Section 6: summary of findings, lists only the problems to fix and optimize (section 7 is notes)
	void printSummary() const;
	double cpuSeconds() const; // CPU time (s), -1 if it cannot be computed
};

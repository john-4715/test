// dataset.h - data model: function name string pool, call stacks, data set
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

// Function name string pool: maps strings to integer ids to reduce memory and comparison cost
class Interner
{
  public:
	int id(const std::string& s);
	const std::string& str(int i) const { return v[i]; }
	size_t size() const { return v.size(); }
	// Find an existing id, returns -1 when it does not exist
	int find(const std::string& s) const;

  private:
	std::unordered_map<std::string, int> m;
	std::vector<std::string> v;
};

// One call stack sample
struct Stack
{
	std::vector<int> f;	 // From root to leaf: f[0] is the thread name, the last one is the function where the sample was taken
	std::vector<char> k; // Whether the matching frame is a kernel frame
	double w = 0;		 // Number of samples
};

// One parsed stack frame
struct Frame
{
	std::string name;
	bool kernel = false;
	uint64_t ip = 0; // Runtime address
	std::string dso; // Path of the file it belongs to (the content in parentheses in perf script)
};

// ELF symbol resolution statistics (for the data quality check in the report)
struct ElfStats
{
	bool enabled = false;
	size_t mappings = 0;				 // Number of executable memory mappings read
	size_t resolved = 0;				 // Number of stack frames whose function name was resolved by perf_analyzer
	size_t failed = 0;					 // Number of stack frames where resolution was tried but failed
	std::vector<std::string> onlyDynsym; // Files with only the dynamic symbol table (stripped)
	std::vector<std::string> unreadable; // Files that cannot be opened or are not ELF
	size_t addrFrames = 0;				 // Number of stack frames written as addresses in --addr mode
	size_t mapsFixed = 0;				 // Number of stack frames whose library was [unknown] and was found through --maps (perf record timed out reading maps)
};

// Child processes started by the captured processes (--children), summarized by command chain (e.g. "sh -> cp")
struct ChildStat
{
	double launches = 0;				   // Number of launches (number of forked processes)
	double w = 0;						   // Number of samples
	std::map<std::string, double> parents; // Thread that launched it -> count
};

// Complete parsed data set
struct Dataset
{
	Interner names;
	std::vector<Stack> stacks;
	double totalSamples = 0;
	double periodSum = 0; // Sum of periods (in ns for cpu-clock)
	std::string event;	  // Sampling event name
	bool periodIsNs = false;
	double anomalyStripped = 0; // Number of samples whose anomalous root frames were removed
	std::string inputFormat;
	ElfStats elf;
	std::unordered_map<std::string, std::string> addrDso; // Address frame name -> full file path on the board
	bool childrenTracked = false;					   // --children and the input has FORK events
	std::map<std::string, ChildStat> children;		   // Command chain -> statistics
	// --watch: only count the processes in the Target Process list
	bool watchOn = false;
	std::vector<std::string> watchNames; // Process names in the list
	double watchSkipped = 0;			 // Number of samples (off-CPU: switches with a call stack) of other processes, not counted
	double watchIdle = 0;				 // Number of samples of swapper (pid 0, CPU idle), not counted
	double watchSeen = 0;				 // Number of all samples (counted + not counted)
	size_t watchNoPid = 0;				 // The sample header has no process ID (perf script without -F +pid), these samples cannot be filtered

	// Write folded stacks (can be passed directly to flamegraph.pl)
	void writeFolded(const std::string& path, bool markKernel) const;
};

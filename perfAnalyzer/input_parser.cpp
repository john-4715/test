// input_parser.cpp
#include "input_parser.h"
#include "elf_symbolizer.h"
#include "string_utils.h"
#include "symbol_rules.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

using namespace std;

bool InputParser::isTimestampTok(const string& t)
{
	if (t.size() < 2 || t.back() != ':')
		return false;
	bool dot = false;
	for (size_t i = 0; i + 1 < t.size(); i++)
	{
		if (t[i] == '.')
			dot = true;
		else if (!isdigit((unsigned char)t[i]))
			return false;
	}
	return dot;
}

bool InputParser::isPidTok(const string& t)
{
	if (t.empty())
		return false;
	for (char c : t)
		if (!isdigit((unsigned char)c) && c != '/')
			return false;
	return isdigit((unsigned char)t[0]);
}

Frame InputParser::parseFrameLine(const string& line)
{
	string t = trim(line);
	size_t sp = t.find_first_of(" \t");
	uint64_t ip = 0;
	try
	{
		ip = stoull(t.substr(0, sp), nullptr, 16);
	}
	catch (...)
	{
	}
	string rest = sp == string::npos ? "" : trim(t.substr(sp + 1));
	string dso;
	if (!rest.empty() && rest.back() == ')')
	{
		size_t p = rest.rfind(" (");
		if (p != string::npos)
		{
			dso = rest.substr(p + 2, rest.size() - p - 3);
			rest = trim(rest.substr(0, p));
		}
		else if (rest[0] == '(')
		{
			dso = rest.substr(1, rest.size() - 2);
			rest.clear();
		}
	}
	size_t plus = rest.rfind("+0x");
	if (plus != string::npos && plus > 0)
		rest = rest.substr(0, plus);
	rest = stripVersion(rest);

	bool kernel = contains(dso, "kernel.kallsyms") || startsWith(dso, "[kernel") || endsWith(dso, ".ko") ||
				  (startsWith(dso, "[") && endsWith(dso, ".ko]"));
	string name = rest;
	if (name.empty() || name == "[unknown]")
	{
		if (!dso.empty() && dso != "[unknown]")
		{
			string b = baseName(dso);
			if (!b.empty() && b[0] == '[')
				name = b;
			else
				name = "[" + b + "]";
		}
		else
		{
			name = "[unknown]";
		}
	}
	Frame fr;
	fr.name = name;
	fr.kernel = kernel;
	fr.ip = ip;
	fr.dso = dso;
	return fr;
}

InputParser::InputParser(const Options& opt, Symbolizer* sym) : opt_(opt), sym_(sym)
{
	// --maps-threads: the first column of each line of each file is the thread ID
	string files = opt.mapsThreads;
	size_t p = 0;
	while (p <= files.size() && !files.empty())
	{
		size_t c = files.find(',', p);
		string f = files.substr(p, c == string::npos ? string::npos : c - p);
		ifstream in(f);
		string line;
		while (getline(in, line))
		{
			int tid = atoi(line.c_str());
			if (tid > 0)
				mapsTids_.insert(tid);
		}
		if (c == string::npos)
			break;
		p = c + 1;
	}
}

void InputParser::addStack(Dataset& ds, const string& comm, vector<Frame>& leafFirst, double w) const
{
	if (!opt_.comm.empty() && comm != opt_.comm)
		return;
	Stack st;
	st.w = w;
	st.f.push_back(ds.names.id(comm.empty() ? "[unknown-comm]" : comm));
	st.k.push_back(0);
	for (auto it = leafFirst.rbegin(); it != leafFirst.rend(); ++it)
	{
		st.f.push_back(ds.names.id(it->name));
		st.k.push_back(it->kernel ? 1 : 0);
	}
	if (!opt_.keepRootAnomalies)
	{
		bool stripped = false;
		while (st.f.size() > 2 && isRootAnomaly(ds.names.str(st.f[1])))
		{
			st.f.erase(st.f.begin() + 1);
			st.k.erase(st.k.begin() + 1);
			stripped = true;
		}
		if (stripped)
			ds.anomalyStripped += w;
	}
	ds.totalSamples += w;
	ds.stacks.push_back(std::move(st));
}

// Thread ID and time (s) in the line start "comm [pid/]tid [cpu] time:"; returns false when the line is not in this format
static bool headTidTime(const vector<string>& tok, int ts, int& tid, double& t)
{
	if (ts < 1)
		return false;
	int p = ts - 1;
	if (p >= 1 && tok[p].size() > 2 && tok[p][0] == '[')
		p--;
	const string& id = tok[p];
	size_t slash = id.find('/');
	string s = slash == string::npos ? id : id.substr(slash + 1);
	if (s.empty() || s.find_first_not_of("0123456789") != string::npos)
		return false;
	tid = atoi(s.c_str());
	t = atof(tok[ts].c_str());
	return true;
}

// --watch: a system-wide capture only counts the processes in the Target Process list (PerfMonitor's raw/watch.txt, see watchSnapshot in BnCollect.cpp)
//   L name: process name in the list; W pid: a process in the list and its child processes; K pid: kernel thread
// Processes started during the capture are judged by the parent process of PERF_RECORD_FORK, processes restarted by SSWatchdog by the process name after exec
class WatchFilter
{
  public:
	bool load(const string& file)
	{
		ifstream f(file);
		string l;
		while (getline(f, l))
		{
			istringstream is(l);
			string k, v;
			if (!(is >> k >> v))
				continue;
			if (k == "L")
			{
				if (find(names_.begin(), names_.end(), v) == names_.end())
					names_.push_back(v);
			}
			else if (k == "W" || k == "K")
				pids_.insert(atoi(v.c_str()));
		}
		pids_.insert(2); // kthreadd
		return !names_.empty();
	}
	const vector<string>& names() const { return names_; }

	// "... PERF_RECORD_FORK(pid:tid):(ppid:ptid)": parent process of the new process (the records perf synthesizes for existing threads at start have it too)
	void fork(const string& l)
	{
		size_t p = l.find("PERF_RECORD_FORK(");
		int cp = 0, ct = 0, pp = 0, pt = 0;
		if (p != string::npos && sscanf(l.c_str() + p, "PERF_RECORD_FORK(%d:%d):(%d:%d)", &cp, &ct, &pp, &pt) == 4 &&
			cp != pp)
		{
			parent_[cp] = pp;
			memo_.erase(cp);
		}
	}
	// "... PERF_RECORD_COMM[ exec]: name:pid/tid": process name (name of the main thread)
	void comm(const string& l)
	{
		size_t c = l.find(": ", l.find("PERF_RECORD_COMM"));
		if (c == string::npos)
			return;
		string t = trim(l.substr(c + 2));
		size_t colon = t.rfind(':'), sl = t.find('/', colon == string::npos ? 0 : colon);
		if (colon == string::npos || sl == string::npos)
			return;
		int pid = atoi(t.substr(colon + 1, sl - colon - 1).c_str()), tid = atoi(t.substr(sl + 1).c_str());
		if (pid == tid)
		{
			comm_[pid] = t.substr(0, colon);
			memo_.erase(pid);
		}
	}
	// Whether a process is counted: processes in the list (first 15 characters of the name, as in comm), their descendants, and kernel threads (pid 0 idle samples are counted separately by the caller, not included)
	bool keep(int pid, int depth = 0)
	{
		if (pids_.count(pid) || (pid <= 0 && depth == 0))
			return true;
		if (pid <= 1) // init and its parent 0 do not count: being started by init / SSWatchdog does not mean it is in the list
			return false;
		auto m = memo_.find(pid);
		if (m != memo_.end())
			return m->second;
		bool k = false;
		auto c = comm_.find(pid);
		if (c != comm_.end())
			for (auto& n : names_)
				if (n.substr(0, 15) == c->second)
					k = true;
		auto p = parent_.find(pid);
		if (!k && p != parent_.end() && depth < 64)
			k = keep(p->second, depth + 1);
		memo_[pid] = k;
		return k;
	}

  private:
	vector<string> names_;
	set<int> pids_;
	unordered_map<int, int> parent_;
	unordered_map<int, string> comm_;
	unordered_map<int, bool> memo_;
};

bool InputParser::parsePerfScript(istream& in, Dataset& ds) const
{
	WatchFilter watch;
	if (!opt_.watchFile.empty() && watch.load(opt_.watchFile))
	{
		ds.watchOn = true;
		ds.watchNames = watch.names();
	}
	string line, comm;
	vector<Frame> frames;
	bool inSample = false;
	int curPid = -1;
	double period = 0;

	// Off-CPU mode: a context switch sample (call stack recorded at switch out) has the same time as the PERF_RECORD_SWITCH OUT of the same switch;
	// the time until the next IN record of that thread is how long it was off the CPU this time; switches without a sample (-c N) are not counted
	const double PAIR_SEC = 0.002;
	struct Pending
	{
		string comm;
		vector<Frame> frames;
		double t = -1;
	};
	unordered_map<int, Pending> sampleOf;   // Thread -> sample not yet matched to a switch record
	unordered_map<int, Pending> outOf;      // Thread -> switched-out sample with a call stack (t = switch out time)
	unordered_map<int, double> outAt;       // Thread -> switch out time (also recorded for switches without a call stack)
	int curTid = -1;
	double curT = 0, lastT = 0;

	// --children: child processes forked by the captured processes (sh, cp, etc. started by system/popen).
	// Their call stacks are mostly the dynamic linker loading the program and say little, so they are merged into "launching thread;child process: command chain;exec command"
	struct Child
	{
		string parent;			  // Name of the launching thread (the original thread when nested)
		vector<string> chain;	  // Programs exec'd in order
		map<string, double> phase; // Phase (exec'd program / after fork before exec) -> samples
	};
	vector<Child> kids;
	unordered_map<int, int> kidOfPid;	 // Process ID -> index in kids (points to the newest one when the process ID is reused)
	unordered_map<int, int> pidOfTid;	 // Thread ID -> process ID (from FORK/COMM events)
	unordered_map<int, string> commOfTid; // Thread ID -> thread name
	auto kidOf = [&](int tid, int pid) -> Child*
	{
		if (pid < 0)
		{
			auto p = pidOfTid.find(tid);
			pid = p != pidOfTid.end() ? p->second : tid;
		}
		auto k = kidOfPid.find(pid);
		return k == kidOfPid.end() ? nullptr : &kids[k->second];
	};
	// "name:pid/tid" (end of a COMM event)
	auto parseNamePidTid = [](const string& t, string& name, int& pid, int& tid)
	{
		size_t c = t.rfind(':'), sl = t.rfind('/');
		if (c == string::npos || sl == string::npos || sl < c)
			return false;
		name = t.substr(0, c);
		pid = atoi(t.substr(c + 1, sl - c - 1).c_str());
		tid = atoi(t.substr(sl + 1).c_str());
		return true;
	};
	auto taskRecord = [&](const string& l)
	{
		size_t p = l.find("PERF_RECORD_FORK(");
		if (p != string::npos)
		{
			int cp = 0, ct = 0, pp = 0, pt = 0;
			if (sscanf(l.c_str() + p, "PERF_RECORD_FORK(%d:%d):(%d:%d)", &cp, &ct, &pp, &pt) != 4)
				return;
			ds.childrenTracked = true;
			pidOfTid[ct] = cp;
			// FORK records synthesized by perf for existing threads at start have time 0: not a child process started during the capture (a system-wide capture has one per process)
			vector<string> tk = splitWs(l.substr(0, p));
			int tsi = -1, ftid = 0;
			double ft = 0;
			for (int i = 0; i < (int)tk.size(); i++)
				if (isTimestampTok(tk[i]))
				{
					tsi = i;
					break;
				}
			if (headTidTime(tk, tsi, ftid, ft) && ft == 0 && cp != pp)
				return;   // The process name comes from the following (synthesized) COMM record
			if (cp != pp && (pp == 2 || (ds.watchOn && !watch.keep(pp))))
				return;   // Kernel threads created by kthreadd are not commands; --watch: commands started by other processes are not counted
			if (cp == pp)
			{ // New thread
				auto c = commOfTid.find(pt);
				if (c != commOfTid.end())
					commOfTid[ct] = c->second;
				return;
			}
			Child k;
			if (Child* par = kidOf(pt, pp))
			{ // The child process forks again: keep the original thread and the existing command chain
				k.parent = par->parent;
				k.chain = par->chain;
			}
			else
			{
				auto c = commOfTid.find(pt);
				if (c != commOfTid.end())
					k.parent = c->second;
				else
				{ // The line starts with the parent thread name
					size_t e = l.find_first_not_of(" \t");
					vector<string> tok = splitWs(l.substr(e == string::npos ? 0 : e));
					k.parent = tok.empty() ? "[unknown-comm]" : tok[0];
				}
			}
			kidOfPid[cp] = (int)kids.size();
			kids.push_back(std::move(k));
			return;
		}
		p = l.find("PERF_RECORD_COMM");
		if (p == string::npos)
			return;
		size_t c = l.find(": ", p);
		if (c == string::npos)
			return;
		string name;
		int pid = 0, tid = 0;
		if (!parseNamePidTid(trim(l.substr(c + 2)), name, pid, tid))
			return;
		pidOfTid[tid] = pid;
		commOfTid[tid] = name;
		if (l.compare(p, 21, "PERF_RECORD_COMM exec") == 0)
			if (Child* k = kidOf(tid, pid))
				k->chain.push_back(name);
	};

	auto flush = [&]()
	{
		if (inSample && opt_.offcpu)
		{
			auto o = outAt.find(curTid);
			if (o != outAt.end() && !outOf.count(curTid) && fabs(curT - o->second) <= PAIR_SEC)
				outOf[curTid] = Pending{ comm, frames, o->second };   // The switch record comes before the sample
			else
				sampleOf[curTid] = Pending{ comm, frames, curT };
		}
		else if (inSample)
		{
			Child* k = opt_.children ? kidOf(curTid, curPid) : nullptr;
			if (k)
				k->phase[k->chain.empty() ? "fork (before exec)" : "exec " + k->chain.back()] += 1.0;
			else
				addStack(ds, comm, frames, 1.0);
			ds.periodSum += period;
		}
		frames.clear();
		inSample = false;
		period = 0;
	};
	auto switchRecord = [&](const string& l)
	{
		vector<string> tok = splitWs(l);
		int ts = -1;
		for (int i = 0; i < (int)tok.size(); i++)
			if (isTimestampTok(tok[i]))
			{
				ts = i;
				break;
			}
		int tid = -1;
		double t = 0;
		if (!headTidTime(tok, ts, tid, t) || tid == 0)
			return;
		if (t > lastT)
			lastT = t;
		bool out = l.find(" OUT") != string::npos;
		if (out)
		{
			outAt[tid] = t;
			outOf.erase(tid);
			auto s = sampleOf.find(tid);
			if (s != sampleOf.end() && fabs(t - s->second.t) <= PAIR_SEC)
				outOf[tid] = Pending{ s->second.comm, std::move(s->second.frames), t };
			sampleOf.erase(tid);
			return;
		}
		auto o = outOf.find(tid);
		if (o != outOf.end())
		{
			addStack(ds, o->second.comm, o->second.frames, (t - o->second.t) * 1e6);
			outOf.erase(o);
		}
		outAt.erase(tid);
	};
	while (getline(in, line))
	{
		if (!line.empty() && line.back() == '\r')
			line.pop_back();
		if (trim(line).empty())
		{
			flush();
			continue;
		}
		if (line[0] == '#')
			continue;
		if (line[0] == ' ' || line[0] == '\t')
		{
			if (inSample)
			{
				Frame fr = parseFrameLine(line);
				// Library is [unknown]: perf record timed out reading the target process maps, there are no mapping records for the shared libraries.
				// Find the library containing the address in the --maps mappings (only for threads of the target process, see --maps-threads)
				if (sym_ && !fr.kernel && fr.ip && (fr.dso.empty() || fr.dso == "[unknown]") && !opt_.mapsFile.empty() &&
					(mapsTids_.empty() || mapsTids_.count(curTid)))
				{
					string file = sym_->fileAt(fr.ip);
					if (!file.empty())
					{
						fr.dso = file;
						if (fr.name == "[unknown]")
							fr.name = "[" + baseName(file) + "]";
						ds.elf.mapsFixed++;
					}
				}
				// User space frame whose function name perf did not resolve: resolve it with the ELF symbol table
				if (sym_ && !fr.kernel && !fr.dso.empty() && fr.dso[0] == '/' && isUnresolved(fr.name) &&
					!startsWith(baseName(fr.dso), "perf-"))
				{ // /tmp/perf-N.map is a JIT symbol file, not an ELF
					string resolved;
					uint64_t vaddr = 0;
					if (sym_->resolve(fr.ip, fr.dso, curPid, resolved))
					{
						fr.name = resolved;
					}
					else if (opt_.addrMode && sym_->toVaddr(fr.ip, fr.dso, curPid, vaddr))
					{
						// Address mode: file name+0xlink address, can later be converted to a function name with --resolve-addrs or addr2line
						ostringstream os;
						os << baseName(fr.dso) << "+0x" << hex << vaddr;
						fr.name = os.str();
						ds.addrDso.emplace(fr.name, fr.dso);
						ds.elf.addrFrames++;
					}
				}
				frames.push_back(std::move(fr));
			}
			continue;
		}
		// Non-sample events (MMAP from --show-mmap-events, and COMM/FORK/EXIT etc.)
		if (line.find("PERF_RECORD_") != string::npos)
		{
			flush();
			if (ds.watchOn && line.find("PERF_RECORD_FORK") != string::npos)
				watch.fork(line);
			else if (ds.watchOn && line.find("PERF_RECORD_COMM") != string::npos)
				watch.comm(line);
			if (opt_.offcpu && line.find("PERF_RECORD_SWITCH") != string::npos)
				switchRecord(line);
			else if (opt_.children && (line.find("PERF_RECORD_FORK") != string::npos ||
									   line.find("PERF_RECORD_COMM") != string::npos))
				taskRecord(line);
			else if (sym_)
				sym_->parseMmapLine(line);
			continue;
		}
		// Sample header: comm pid[/tid] [cpu] time: [period] event:
		flush();
		vector<string> tok = splitWs(line);
		int ts = -1;
		for (int i = 0; i < (int)tok.size(); i++)
			if (isTimestampTok(tok[i]))
			{
				ts = i;
				break;
			}
		if (ts < 1)
			continue;
		int pidIdx = ts - 1;
		if (pidIdx >= 0 && tok[pidIdx].size() > 2 && tok[pidIdx][0] == '[')
			pidIdx--;
		if (pidIdx < 0 || !isPidTok(tok[pidIdx]))
			continue;
		{
			// "pid/tid" gives the pid; with only tid the pid is unknown
			const string& pt = tok[pidIdx];
			size_t slash = pt.find('/');
			curPid = slash == string::npos ? -1 : atoi(pt.substr(0, slash).c_str());
			curTid = atoi(slash == string::npos ? pt.c_str() : pt.substr(slash + 1).c_str());
			curT = atof(tok[ts].c_str());
			if (curT > lastT)
				lastT = curT;
		}
		if (ds.watchOn)
		{
			ds.watchSeen += 1;
			if (curPid < 0)
				ds.watchNoPid++;
			else if (curPid == 0)
			{
				ds.watchIdle += 1; // swapper: CPU idle (idle task), not a process, not counted
				continue;
			}
			else if (!watch.keep(curPid))
			{
				ds.watchSkipped += 1; // Samples of other processes: not counted (frame lines are skipped because inSample is false)
				continue;
			}
		}
		comm.clear();
		for (int i = 0; i < pidIdx; i++)
		{
			if (i)
				comm += ' ';
			comm += tok[i];
		}
		if (opt_.children && !kidOf(curTid, curPid))
			commOfTid[curTid] = comm;
		int ev = ts + 1;
		if (ev < (int)tok.size() && isNumTok(tok[ev]))
		{
			period = stod(tok[ev]);
			ev++;
		}
		if (ev < (int)tok.size() && ds.event.empty())
		{
			string e = tok[ev];
			if (!e.empty() && e.back() == ':')
				e.pop_back();
			ds.event = e;
		}
		inSample = true;
	}
	flush();
	// Child processes: one "parent thread;child process: command chain;phase" per process, identical command chains merge naturally in the folded stacks
	for (auto& k : kids)
	{
		string chain;
		for (auto& c : k.chain)
			chain += (chain.empty() ? "" : " -> ") + c;
		string label = "child process: " + (chain.empty() ? string("(no exec)") : chain);
		ChildStat& cs = ds.children[label];
		cs.launches += 1;
		cs.parents[k.parent] += 1;
		for (auto& ph : k.phase)
		{
			vector<Frame> fr(2);
			fr[0].name = ph.first;
			fr[1].name = label;
			cs.w += ph.second;
			addStack(ds, k.parent, fr, ph.second);
		}
	}
	if (opt_.offcpu)
	{
		// Threads not back on the CPU when the capture ends: count up to the last record
		for (auto& o : outOf)
			addStack(ds, o.second.comm, o.second.frames, (lastT - o.second.t) * 1e6);
		ds.event = "context-switches (off-CPU time, us)";
	}
	if (contains(ds.event, "cpu-clock") || contains(ds.event, "task-clock"))
		ds.periodIsNs = true;
	ds.inputFormat = "perf script";
	return !ds.stacks.empty();
}

bool InputParser::parseFolded(istream& in, Dataset& ds) const
{
	struct Raw
	{
		vector<Frame> leafFirst;
		string comm;
		double cnt;
	};
	vector<Raw> raws;
	string line;
	while (getline(in, line))
	{
		if (!line.empty() && line.back() == '\r')
			line.pop_back();
		line = trim(line);
		if (line.empty() || line[0] == '#')
			continue;
		size_t sp = line.find_last_of(' ');
		if (sp == string::npos)
			continue;
		double cnt = 0;
		try
		{
			cnt = stod(line.substr(sp + 1));
		}
		catch (...)
		{
			continue;
		}
		string path = line.substr(0, sp);
		vector<string> parts;
		size_t start = 0;
		while (true)
		{
			size_t p = path.find(';', start);
			parts.push_back(path.substr(start, p == string::npos ? string::npos : p - start));
			if (p == string::npos)
				break;
			start = p + 1;
		}
		if (parts.empty())
			continue;
		Raw r;
		r.comm = parts[0];
		r.cnt = cnt;
		for (size_t i = parts.size(); i-- > 1;)
		{
			string n = parts[i];
			bool k = false;
			if (endsWith(n, "_[k]"))
			{
				n = n.substr(0, n.size() - 4);
				k = true;
			}
			else if (endsWith(n, "_[j]") || endsWith(n, "_[i]") || endsWith(n, "_[w]"))
				n = n.substr(0, n.size() - 4);
			else
				k = looksLikeKernel(n);
			Frame fr;
			fr.name = stripVersion(n);
			fr.kernel = k;
			r.leafFirst.push_back(std::move(fr));
		}
		raws.push_back(std::move(r));
	}
	if (raws.empty())
		return false;

	// Detect the count unit automatically: newer stackcollapse versions add up the period (ns for cpu-clock)
	double mn = 1e300;
	for (auto& r : raws)
		if (r.cnt > 0)
			mn = min(mn, r.cnt);
	double unit = 1;
	if (mn >= 100000)
	{
		bool allMultiple = true;
		for (auto& r : raws)
		{
			double q = r.cnt / mn;
			if (fabs(q - llround(q)) > 0.01)
			{
				allMultiple = false;
				break;
			}
		}
		if (allMultiple)
			unit = mn;
	}
	for (auto& r : raws)
	{
		addStack(ds, r.comm, r.leafFirst, r.cnt / unit);
		if (unit > 1)
			ds.periodSum += r.cnt;
	}
	if (unit > 1)
	{
		ds.periodIsNs = true;
		ds.event = "cpu-clock (inferred from the count unit, " + numStr(unit) + " ns per sample)";
	}
	ds.inputFormat = "folded stacks";
	return !ds.stacks.empty();
}

string InputParser::detectFormat(istream& in)
{
	string line;
	int folded = 0, script = 0, checked = 0;
	while (checked < 200 && getline(in, line))
	{
		if (trim(line).empty() || line[0] == '#')
			continue;
		checked++;
		if (line[0] == ' ' || line[0] == '\t')
			script++;
		else
		{
			string t = trim(line);
			size_t sp = t.find_last_of(' ');
			if (sp != string::npos && t.find(';') != string::npos && isNumTok(t.substr(sp + 1)))
				folded++;
		}
	}
	in.clear();
	in.seekg(0);
	return (folded > script) ? "folded" : "script";
}

bool InputParser::parse(istream& in, const string& format, Dataset& ds) const
{
	return format == "folded" ? parseFolded(in, ds) : parsePerfScript(in, ds);
}

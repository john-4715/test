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
	// --maps-threads：每个文件每行第一列是线程号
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

// 行首 "comm [pid/]tid [cpu] time:" 中的线程号和时间（秒）；不是这种格式时返回 false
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

// --watch：全量采集只统计 Target Process 列表中的进程（PerfMonitor 的 raw/watch.txt，见 BnCollect.cpp watchSnapshot）
//   L 名字：列表中的进程名；W pid：列表中的进程及其子进程；K pid：内核线程
// 采集中启动的进程由 PERF_RECORD_FORK 的父进程判断，被 SSWatchdog 重新启动的进程由 exec 后的进程名判断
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

	// "... PERF_RECORD_FORK(pid:tid):(ppid:ptid)"：新进程的父进程（perf 开始时为已有的线程合成的记录也有）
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
	// "... PERF_RECORD_COMM[ exec]: name:pid/tid"：进程名（主线程的名字）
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
	// 进程是否计入：列表中的进程（名字前 15 个字符，与 comm 一样）及其子孙进程、内核线程（idle 的 pid 0 样本在调用处单独计数、不计入）
	bool keep(int pid, int depth = 0)
	{
		if (pids_.count(pid) || (pid <= 0 && depth == 0))
			return true;
		if (pid <= 1) // init 和它的父进程 0 不算：被 init / SSWatchdog 启动不说明在列表中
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

	// off-CPU 模式：上下文切换样本（切出时记录调用栈）和同一次切换的 PERF_RECORD_SWITCH OUT 时间相同，
	// 到该线程下一条 IN 记录为止就是这次离开 CPU 的时长；没有样本的切换（-c N）不计入
	const double PAIR_SEC = 0.002;
	struct Pending
	{
		string comm;
		vector<Frame> frames;
		double t = -1;
	};
	unordered_map<int, Pending> sampleOf;   // 线程 -> 还没对上切换记录的样本
	unordered_map<int, Pending> outOf;      // 线程 -> 已切出、带调用栈的样本（t = 切出时间）
	unordered_map<int, double> outAt;       // 线程 -> 切出时间（没有调用栈的切换也记录）
	int curTid = -1;
	double curT = 0, lastT = 0;

	// --children：被采集进程 fork 出的子进程（system/popen 启动的 sh、cp 等）。
	// 子进程的调用栈多是动态链接器加载程序，意义不大，按“启动它的线程;child process: 命令链;exec 命令”合并
	struct Child
	{
		string parent;			  // 启动它的线程名（嵌套时为最初的那个线程）
		vector<string> chain;	  // 依次 exec 的程序名
		map<string, double> phase; // 阶段（exec 的程序 / fork 后 exec 前）-> 样本数
	};
	vector<Child> kids;
	unordered_map<int, int> kidOfPid;	 // 进程号 -> kids 下标（进程号复用时指向最新的）
	unordered_map<int, int> pidOfTid;	 // 线程号 -> 进程号（FORK/COMM 事件得到）
	unordered_map<int, string> commOfTid; // 线程号 -> 线程名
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
	// "name:pid/tid"（COMM 事件末尾）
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
			// perf 开始时为已有的线程合成的 FORK 记录时间为 0：不是采集中启动的子进程（全量采集时每个进程都有一条）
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
				return;   // 进程名由随后的（合成的）COMM 记录给出
			if (cp != pp && (pp == 2 || (ds.watchOn && !watch.keep(pp))))
				return;   // kthreadd 创建的内核线程不是命令；--watch：其他进程启动的命令不统计
			if (cp == pp)
			{ // 新线程
				auto c = commOfTid.find(pt);
				if (c != commOfTid.end())
					commOfTid[ct] = c->second;
				return;
			}
			Child k;
			if (Child* par = kidOf(pt, pp))
			{ // 子进程再 fork：沿用最初的线程和已有的命令链
				k.parent = par->parent;
				k.chain = par->chain;
			}
			else
			{
				auto c = commOfTid.find(pt);
				if (c != commOfTid.end())
					k.parent = c->second;
				else
				{ // 行首是父线程名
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
				outOf[curTid] = Pending{ comm, frames, o->second };   // 切换记录在样本之前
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
				// 库为 [unknown]：perf record 读取目标进程 maps 超时，没有共享库的映射记录。
				// 按地址在 --maps 的映射中找到所在的库（只用于目标进程的线程，见 --maps-threads）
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
				// perf 未解析出函数名的用户态帧：用 ELF 符号表解析
				if (sym_ && !fr.kernel && !fr.dso.empty() && fr.dso[0] == '/' && isUnresolved(fr.name) &&
					!startsWith(baseName(fr.dso), "perf-"))
				{ // /tmp/perf-N.map 是 JIT 符号文件，不是 ELF
					string resolved;
					uint64_t vaddr = 0;
					if (sym_->resolve(fr.ip, fr.dso, curPid, resolved))
					{
						fr.name = resolved;
					}
					else if (opt_.addrMode && sym_->toVaddr(fr.ip, fr.dso, curPid, vaddr))
					{
						// 地址模式：文件名+0x链接地址，之后可用 --resolve-addrs 或 addr2line 换算成函数名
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
		// 非样本事件（--show-mmap-events 输出的 MMAP，以及 COMM/FORK/EXIT 等）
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
		// 样本头：comm pid[/tid] [cpu] time: [period] event:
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
			// "pid/tid" 可得到 pid；只有 tid 时 pid 未知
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
				ds.watchIdle += 1; // swapper：CPU 空闲（idle 任务），不是进程，不计入
				continue;
			}
			else if (!watch.keep(curPid))
			{
				ds.watchSkipped += 1; // 其他进程的样本：不计入（帧行因 inSample 为 false 被跳过）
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
	// 子进程：每个进程一条“父线程;child process: 命令链;阶段”，同样的命令链在折叠栈中自然合并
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
		// 采集结束时还没回到 CPU 的线程：算到最后一条记录为止
		for (auto& o : outOf)
			addStack(ds, o.second.comm, o.second.frames, (lastT - o.second.t) * 1e6);
		ds.event = "context-switches（off-CPU 时间，微秒）";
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

	// 自动识别计数单位：stackcollapse 新版本会累加 period（cpu-clock 为纳秒）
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
		ds.event = "cpu-clock（由计数单位推断，每样本 " + numStr(unit) + " ns）";
	}
	ds.inputFormat = "折叠栈";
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

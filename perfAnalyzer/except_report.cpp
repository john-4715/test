// except_report.cpp - exception log (ExceptLog.txt) analysis, see except_report.h

#include "except_report.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <sys/stat.h>

#include "elf_symbolizer.h"
#include "options.h"
#include "string_utils.h"

using namespace std;

namespace
{

const char* RECORD_DELIM = "********************************************************************";

struct Frame
{
	int idx = -1;
	uint64_t ip = 0;
	bool hasIp = false;
	bool signalMark = false; // <signal handler called>
	string gdbFunc;			 // function name given by gdb (?? means unknown)
	string gdbLib;			 // library after "from"
	// resolution results
	string func;  // function name finally shown
	string where; // library name+0x file offset
	string lib;	  // full path of the file it is in
	string symName; // function name resolved from the symbol table
	bool symfsName = false;
	bool symMismatch = false; // the symbol table of this library is not the same version as the program on the board
};

struct ScanAddr
{
	uint64_t ip = 0;
	string lib;
	uint64_t off = 0;
	string mark;
	string func;
};

struct MapEnt
{
	uint64_t start = 0, end = 0, pgoff = 0;
	string perms, path;
};

// one thread of gdb "thread apply all backtrace"
struct Thread
{
	string header; // "Thread 3 (Thread 0xb4dff460 (LWP 912) "name"):"
	long lwp = -1;
	string name;
	vector<Frame> frames;
};

struct Record
{
	int no = 0; // index in the file (starting at 1)
	string proc, recorded, firmware, source;
	bool previous = false;
	int signo = -1;
	string sigDesc, codeDesc;
	long pid = -1, tid = -1, ppid = -1;
	string thread;
	vector<pair<string, uint64_t>> regs;
	vector<string> mapLines;
	vector<MapEnt> maps;
	vector<Thread> threads; // gdb backtrace: SSWatchdog uses thread apply all backtrace, so every thread of the process is present
	bool hasBacktrace = false;
	bool haveCode = false;
	int siCode = 0;		 // siginfo->si_code (written as unsigned in the log, converted back to signed here)
	int siErrno = 0;
	long senderPid = -1; // siginfo->si_pid / Sender (the new watchdog records the sender of signals sent by kill/tgkill/sigqueue)
	long senderUid = -1;
	string sender;
	bool gdbFailed = false;	 // "ERROR: unable to run gdb"
	bool threadStack = false; // Stack Data is the crashing thread's own stack (new watchdog)
	bool haveStack = false; // Stack Data: SP and the range of [stack] (SSWatchdog only takes the main thread's [stack])
	uint64_t stackSP = 0, stackMin = 0, stackMax = 0;
	vector<pair<uint64_t, uint64_t>> stackWords; // memory content of Stack Data: address, 32-bit value
	string exe;									 // executable in Map Data (the first mapping with a path)
	string cxxException;
	vector<ScanAddr> scan;
	set<string> mismatchLibs; // libraries whose symbol table version does not match
	set<string> verifiedLibs; // libraries whose symbol table was checked against the gdb results and matches
	// analysis results
	vector<Frame> bt; // backtrace of the crashing thread
	size_t crashFrom = 0; // first frame in bt after <signal handler called>
	int crashThread = -1; // index of the crashing thread in threads
	string pcFunc, pcWhere, lrFunc, lrWhere; // function and location resolved from registers pc, lr
	vector<ScanAddr> hostScan; // without a gdb backtrace: code addresses found in Stack Data (heuristic)
	string codeText;		   // meaning of si_code
	string faultText;		   // description of fault_address (which mapping it falls in, read/write/execute)
	string kind;		  // cause category (for grouping)
	string reason, advice;
	string location, locWhere; // fault location: function name, library+offset
	string chain;			   // call chain outward from the fault location
	time_t when = 0;
	bool inWindow = false;
};

string hex(uint64_t v)
{
	char b[32];
	snprintf(b, sizeof(b), "0x%llx", (unsigned long long)v);
	return b;
}

bool parseHex(const string& s, uint64_t& v)
{
	string t = trim(s);
	if (startsWith(t, "0x") || startsWith(t, "0X"))
		t = t.substr(2);
	if (t.empty() || t.find_first_not_of("0123456789abcdefABCDEF") != string::npos)
		return false;
	v = stoull(t, nullptr, 16);
	return true;
}

time_t parseTime(const string& s)
{
	struct tm tmv;
	memset(&tmv, 0, sizeof(tmv));
	const char* e = strptime(trim(s).c_str(), "%Y-%m-%d %H:%M:%S", &tmv);
	if (!e)
		return 0;
	tmv.tm_isdst = -1;
	return mktime(&tmv);
}

string afterColon(const string& line)
{
	size_t c = line.find(':');
	return c == string::npos ? "" : trim(line.substr(c + 1));
}

// Markdown table cell: remove | and newlines
string cell(const string& s)
{
	string r;
	for (char c : s)
		r += (c == '|') ? '/' : (c == '\n' ? ' ' : c);
	return r;
}

// "func(args) const" -> "func"; used for rule matching
string bareName(string f)
{
	f = stripVersion(trim(f));
	if (startsWith(f, "<") || f == "??")
		return f;
	int depth = 0;
	for (size_t i = 0; i < f.size(); i++)
	{
		if (f[i] == '<')
			depth++;
		else if (f[i] == '>')
			depth--;
		else if (f[i] == '(' && depth == 0 && i > 0 && !startsWith(f.substr(0, i), "operator"))
			return f.substr(0, i);
	}
	return f;
}

// strip the argument list " (a=1, b=2)" or " ()" at the end of a gdb frame text
string stripArgs(string s)
{
	s = trim(s);
	if (s.empty() || s.back() != ')')
		return s;
	int depth = 0;
	for (size_t i = s.size(); i-- > 0;)
	{
		if (s[i] == ')')
			depth++;
		else if (s[i] == '(' && --depth == 0)
		{
			if (i > 0 && s[i - 1] == ' ')
				return trim(s.substr(0, i));
			return s; // parentheses of the function signature itself (gdb gave only the signature, no argument list)
		}
	}
	return s;
}

// one gdb frame: "#5  0xf709bb88 in fgets () from /lib/.../libc.so.6", "#7  <signal handler called>",
// "#0  func (a=1) at file.c:12"
bool parseFrame(const string& line, Frame& f)
{
	string t = trim(line);
	if (t.size() < 2 || t[0] != '#' || !isdigit((unsigned char)t[1]))
		return false;
	size_t sp = t.find_first_of(" \t");
	if (sp == string::npos)
		return false;
	f.idx = atoi(t.c_str() + 1);
	string rest = trim(t.substr(sp));
	if (startsWith(rest, "<signal handler called>"))
	{
		f.signalMark = true;
		f.gdbFunc = "<signal handler called>";
		return true;
	}
	if (startsWith(rest, "0x"))
	{
		size_t e = rest.find(' ');
		uint64_t ip;
		if (parseHex(rest.substr(0, e), ip))
		{
			f.ip = ip;
			f.hasIp = true;
		}
		rest = e == string::npos ? "" : trim(rest.substr(e));
		if (startsWith(rest, "in "))
			rest = trim(rest.substr(3));
	}
	size_t from = rest.rfind(" from ");
	if (from != string::npos)
	{
		f.gdbLib = trim(rest.substr(from + 6));
		rest = rest.substr(0, from);
	}
	size_t at = rest.rfind(" at ");
	if (at != string::npos && rest.find(':', at) != string::npos)
		rest = rest.substr(0, at);
	f.gdbFunc = stripArgs(rest);
	if (f.gdbFunc.empty())
		f.gdbFunc = "??";
	return true;
}

// stack scan line:"#09 0xf6c1259c  /lib/arm-linux-gnueabihf/libdbus-1.so.3.19.11 + 0x1959c   <== throw/abort site"
bool parseScan(const string& line, ScanAddr& a)
{
	string t = trim(line);
	if (t.size() < 4 || t[0] != '#' || !isdigit((unsigned char)t[1]))
		return false;
	istringstream is(t);
	string idx, ip, lib, plus, off;
	if (!(is >> idx >> ip >> lib >> plus >> off) || plus != "+")
		return false;
	if (!parseHex(ip, a.ip) || !parseHex(off, a.off))
		return false;
	a.lib = lib;
	string rest;
	getline(is, rest);
	rest = trim(rest);
	if (startsWith(rest, "<=="))
		a.mark = trim(rest.substr(3));
	return true;
}

// gdb output: thread header "Thread 2 (Thread 0xb4dff460 (LWP 912) "name"):" or "Thread 1 (process 2957):", followed by frames
void parseBacktrace(const vector<string>& lines, Record& r)
{
	for (const auto& t : lines)
	{
		if (startsWith(t, "Thread ") && contains(t, "("))
		{
			Thread th;
			th.header = t;
			size_t p = t.find("(LWP ");
			if (p != string::npos)
				th.lwp = atol(t.c_str() + p + 5);
			else if ((p = t.find("(process ")) != string::npos)
				th.lwp = atol(t.c_str() + p + 9);
			size_t q1 = t.find('"'), q2 = t.rfind('"');
			if (q1 != string::npos && q2 > q1)
				th.name = t.substr(q1 + 1, q2 - q1 - 1);
			r.threads.push_back(th);
			continue;
		}
		Frame f;
		if (!parseFrame(t, f))
			continue;
		if (r.threads.empty())
			r.threads.emplace_back();
		r.threads.back().frames.push_back(f);
	}
}

vector<Record> parseLog(istream& in)
{
	vector<Record> recs;
	Record cur;
	bool have = false;
	string section;
	vector<string> btLines; // Backtrace section (continuation lines already joined)
	size_t btPrevLen = 0;
	auto flush = [&]() {
		if (!btLines.empty())
			parseBacktrace(btLines, cur); // gdb did not finish (no Backtrace end when popen fails)
		btLines.clear();
		if (have && (cur.signo >= 0 || !cur.proc.empty() || cur.hasBacktrace))
		{
			cur.no = (int)recs.size() + 1;
			recs.push_back(cur);
		}
		cur = Record();
		have = false;
		section.clear();
	};
	string line;
	while (getline(in, line))
	{
		if (!line.empty() && line.back() == '\r')
			line.pop_back();
		string t = trim(line);
		if (t == RECORD_DELIM)
		{
			flush();
			have = true;
			continue;
		}
		if (startsWith(t, "Exception Information for process:"))
		{
			// files without delimiter lines (a single ex_*.txt) can be parsed too
			if (have && (cur.signo >= 0 || !cur.proc.empty()))
				flush();
			have = true;
			cur.proc = afterColon(t);
			continue;
		}
		if (t == "Previous Exception Information")
		{
			have = true;
			cur.previous = true;
			continue;
		}
		if (!have && startsWith(t, "Termination handler called with signal:"))
			have = true;
		if (!have)
			continue;

		// section headers
		if (t == "Signal Data" || t == "Register Context" || t == "Stack Data" || t == "Map Data" ||
			t == "Context Data" || t == "Exception / Abort Location")
		{
			section = t;
			continue;
		}
		if (t == "Backtrace")
		{
			section = t;
			cur.hasBacktrace = true;
			btLines.clear();
			btPrevLen = 0;
			continue;
		}
		if (t == "Backtrace end")
		{
			parseBacktrace(btLines, cur);
			btLines.clear();
			section.clear();
			continue;
		}

		if (section.empty())
		{
			if (startsWith(t, "Recorded at:"))
				cur.recorded = afterColon(t), cur.when = parseTime(cur.recorded);
			else if (startsWith(t, "Firmware Version:"))
				cur.firmware = afterColon(t);
			else if (startsWith(t, "Source:"))
				cur.source = afterColon(t);
			else if (startsWith(t, "Termination handler called with signal:"))
			{
				cur.signo = atoi(afterColon(t).c_str());
				section = "sigdesc";
			}
			else if (startsWith(t, "Process ID:"))
				cur.pid = atol(afterColon(t).c_str());
			else if (startsWith(t, "Thread ID:"))
				cur.tid = atol(afterColon(t).c_str());
			else if (startsWith(t, "Thread Name:"))
				cur.thread = afterColon(t);
			else if (startsWith(t, "Parent Process ID:"))
				cur.ppid = atol(afterColon(t).c_str());
			continue;
		}
		if (section == "sigdesc")
		{
			if (!t.empty() && !startsWith(t, "Process ID:"))
				cur.sigDesc = t;
			section.clear();
			if (startsWith(t, "Process ID:"))
				cur.pid = atol(afterColon(t).c_str());
			continue;
		}
		if (section == "Signal Data")
		{
			// The text comes from getSignalCodeString(), which branches on si_code without looking at the signal,
			// so the text for SIGSEGV/SIGBUS/SIGFPE is often wrong; the si_code value is authoritative (signalCodeText)
			if (startsWith(t, "siginfo->si_code:"))
			{
				cur.siCode = (int)(int32_t)(uint32_t)stoull("0" + afterColon(t));
				cur.haveCode = true;
			}
			else if (startsWith(t, "siginfo->si_errno:"))
				cur.siErrno = atoi(afterColon(t).c_str());
			else if (startsWith(t, "siginfo->si_pid:"))
				cur.senderPid = atol(afterColon(t).c_str());
			else if (startsWith(t, "siginfo->si_uid:"))
				cur.senderUid = atol(afterColon(t).c_str());
			else if (startsWith(t, "Sender:"))
				cur.sender = afterColon(t);
			else if (!t.empty() && cur.codeDesc.empty() && !startsWith(t, "siginfo->"))
				cur.codeDesc = t;
			continue;
		}
		if (section == "Stack Data")
		{
			uint64_t v;
			if (startsWith(t, "Stack Pointer:") && parseHex(afterColon(t), v))
				cur.stackSP = v, cur.haveStack = true;
			else if (startsWith(t, "Stack MIN:") && parseHex(afterColon(t), v))
				cur.stackMin = v;
			else if (startsWith(t, "Stack MAX:") && parseHex(afterColon(t), v))
				cur.stackMax = v;
			else if (startsWith(t, "Stack of thread"))
				cur.threadStack = true;
			else if (startsWith(t, "0x") && cur.stackWords.size() < 16384)
			{
				// "0xFF8536D8: 00000000 F70923C4 00000000 00000000  .....#.........."
				size_t c = t.find(':');
				uint64_t addr;
				if (c == string::npos || !parseHex(t.substr(0, c), addr))
					continue;
				istringstream is(t.substr(c + 1));
				string w;
				for (int k = 0; k < 4 && is >> w; k++)
				{
					uint64_t val;
					if (w.size() != 8 || !parseHex(w, val))
						break;
					cur.stackWords.emplace_back(addr + 4 * k, val);
				}
			}
			continue;
		}
		if (section == "Register Context")
		{
			size_t c = t.find(':');
			uint64_t v;
			if (c != string::npos && parseHex(t.substr(c + 1), v))
				cur.regs.emplace_back(trim(t.substr(0, c)), v);
			continue;
		}
		if (section == "Map Data")
		{
			if (t.empty())
				continue;
			istringstream is(t);
			string range, perms, off, dev, inode, path;
			if (!(is >> range >> perms >> off >> dev >> inode))
				continue;
			getline(is, path);
			size_t dash = range.find('-');
			MapEnt m;
			if (dash == string::npos || !parseHex(range.substr(0, dash), m.start) ||
				!parseHex(range.substr(dash + 1), m.end) || !parseHex(off, m.pgoff))
				continue;
			m.perms = perms;
			m.path = trim(path);
			if (cur.exe.empty() && startsWith(m.path, "/"))
				cur.exe = m.path;
			cur.maps.push_back(m);
			cur.mapLines.push_back(t);
			continue;
		}
		if (section == "Backtrace")
		{
			// SSWatchdog reads the gdb output with fgets into a 128-byte buffer and writes each chunk as a line: long frames
			// (C++ function signatures) are split into several lines; a line of exactly 127 characters is followed by its continuation
			if (t == "ERROR: unable to run gdb")
			{
				cur.gdbFailed = true;
				continue;
			}
			bool cont = btPrevLen == 127 && !(t.size() > 1 && t[0] == '#' && isdigit((unsigned char)t[1])) &&
						!startsWith(t, "Thread ");
			btPrevLen = line.size();
			if (cont && !btLines.empty())
				btLines.back() += line;
			else
				btLines.push_back(t);
			continue;
		}
		if (section == "Exception / Abort Location")
		{
			if (startsWith(t, "Uncaught C++ exception:"))
				cur.cxxException = trim(t.substr(strlen("Uncaught C++ exception:")));
			ScanAddr a;
			if (parseScan(t, a))
				cur.scan.push_back(a);
			continue;
		}
	}
	flush();
	return recs;
}

const char* signalName(int s)
{
	switch (s)
	{
	case 1: return "SIGHUP";
	case 2: return "SIGINT";
	case 3: return "SIGQUIT";
	case 4: return "SIGILL";
	case 5: return "SIGTRAP";
	case 6: return "SIGABRT";
	case 7: return "SIGBUS";
	case 8: return "SIGFPE";
	case 9: return "SIGKILL";
	case 10: return "SIGUSR1";
	case 11: return "SIGSEGV";
	case 12: return "SIGUSR2";
	case 13: return "SIGPIPE";
	case 14: return "SIGALRM";
	case 15: return "SIGTERM";
	case 24: return "SIGXCPU";
	case 25: return "SIGXFSZ";
	case 31: return "SIGSYS";
	default: return "";
	}
}

string signalText(int s)
{
	if (s < 0)
		return "?";
	string n = signalName(s);
	return n.empty() ? to_string(s) : n;
}

// glibc, the C++ runtime, the watchdog and other libraries that are not application code: the fault location skips them
bool systemLib(const string& path)
{
	string b = baseName(path);
	static const char* pre[] = {"libc-", "libc.so", "libpthread", "libstdc++", "libgcc_s", "ld-", "libm-", "libm.so",
								"librt", "libdl", "libWatchdog", "libSSWatchdog", "[vdso]", "[vectors]", "linux-vdso"};
	for (const char* p : pre)
		if (startsWith(b, p))
			return true;
	return false;
}

class Resolver
{
  public:
	Resolver(const string& symfs, const Record& r) : sym_(symfs), enabled_(!symfs.empty()), rec_(r)
	{
		for (const auto& l : r.mapLines)
			sym_.addMapsLine(l, (int)r.pid);
	}

	const MapEnt* mapOf(uint64_t ip) const
	{
		const MapEnt* best = nullptr;
		for (const auto& m : rec_.maps)
			if (ip >= m.start && ip < m.end && (!best || m.perms.find('x') != string::npos))
				best = &m;
		return best;
	}

	// resolve one address; ret true means it is a return address (look up ip-1 so it does not fall into the next function)
	void resolve(uint64_t ip, bool ret, string& lib, string& where, string& func, uint64_t* funcOff = nullptr)
	{
		lib.clear();
		where.clear();
		func.clear();
		const MapEnt* m = mapOf(ip);
		if (!m)
			return;
		lib = m->path;
		if (!m->path.empty())
			where = baseName(m->path) + "+" + hex(ip - m->start + m->pgoff);
		if (!enabled_ || m->path.empty() || m->path[0] != '/')
			return;
		uint64_t q = ret && ip > 0 ? ip - 1 : ip, vaddr = 0, off = 0;
		string name;
		if (sym_.toVaddr(q, m->path, (int)rec_.pid, vaddr) && sym_.lookupFile(m->path, vaddr, name, off))
		{
			func = name;
			if (funcOff)
				*funcOff = off;
		}
	}

	vector<string> unreadable() const { return sym_.filesUnreadable(); }

  private:
	Symbolizer sym_;
	bool enabled_;
	const Record& rec_;
};

// crashing thread: the one with <signal handler called>, otherwise the first
// crashing thread: the thread whose LWP equals the Thread ID of the record (SSWatchdog runs the signal handler in the crashing thread),
// next the thread with <signal handler called>, otherwise the first
void pickThread(Record& r)
{
	r.crashThread = -1;
	for (size_t i = 0; i < r.threads.size() && r.crashThread < 0; i++)
		if (r.tid >= 0 && r.threads[i].lwp == r.tid)
			r.crashThread = (int)i;
	for (size_t i = 0; i < r.threads.size() && r.crashThread < 0; i++)
		for (const auto& f : r.threads[i].frames)
			if (f.signalMark)
			{
				r.crashThread = (int)i;
				break;
			}
	if (r.crashThread < 0 && !r.threads.empty())
		r.crashThread = 0;
	if (r.crashThread >= 0)
		r.bt = r.threads[r.crashThread].frames;
	r.crashFrom = 0;
	for (size_t i = 0; i < r.bt.size(); i++)
		if (r.bt[i].signalMark)
		{
			r.crashFrom = i + 1;
			break;
		}
}

// whether two function names refer to the same function: ignore arguments, glibc internal alias prefixes (__GI_, __libc_, _IO_) and leading underscores
bool sameFunc(const string& a, const string& b)
{
	auto norm = [](string n) {
		n = bareName(n);
		for (const char* p : {"__GI_", "__libc_", "__new_", "_IO_"})
			if (startsWith(n, p))
				n = n.substr(strlen(p));
		size_t i = n.find_first_not_of('_');
		return i == string::npos ? n : n.substr(i);
	};
	string x = norm(a), y = norm(b);
	return x == y || (!x.empty() && !y.empty() && (contains(x, y) || contains(y, x)));
}

bool findReg(const Record& r, const vector<string>& names, uint64_t& v)
{
	for (const auto& n : names)
		for (const auto& kv : r.regs)
			if (kv.first == n)
			{
				v = kv.second;
				return true;
			}
	return false;
}

// resolve the frames of one thread (library, location, symbol table function name)
void resolveFrames(vector<Frame>& frames, Resolver& res)
{
	for (size_t i = 0; i < frames.size(); i++)
	{
		Frame& f = frames[i];
		if (f.signalMark)
			continue;
		if (f.hasIp)
		{
			// the innermost frame and the frame right after the signal handler are the PC at the fault, the rest are return addresses
			bool ret = !(i == 0 || (i > 0 && frames[i - 1].signalMark));
			res.resolve(f.ip, ret, f.lib, f.where, f.symName);
		}
		if (f.lib.empty())
			f.lib = f.gdbLib;
	}
}

void chooseNames(vector<Frame>& frames, const set<string>& mismatch)
{
	for (auto& f : frames)
	{
		if (f.signalMark)
		{
			f.func = f.gdbFunc;
			continue;
		}
		f.symMismatch = mismatch.count(f.lib) > 0;
		if (!f.symName.empty() && !f.symMismatch)
		{
			f.func = f.symName;
			f.symfsName = true;
		}
		else
			f.func = f.gdbFunc;
	}
}

void resolveRecord(Record& r, const string& symfs, set<string>& unreadable, set<string>& mismatchAll)
{
	pickThread(r);
	Resolver res(symfs, r);
	for (auto& th : r.threads)
		resolveFrames(th.frames, res);
	resolveFrames(r.bt, res);
	// Version check: for frames that gdb resolved on the board with the dynamic symbol table (trusted), the name from the
	// symbol table must be the same; a difference means the symbol table and this library on the board are not from the same
	// build, and all symbol table results for that library are dropped. Frames of all threads take part in the check
	map<string, int> agree, disagree;
	for (const auto& th : r.threads)
		for (const auto& f : th.frames)
		{
			if (f.signalMark || f.symName.empty() || f.gdbFunc.empty() || f.gdbFunc == "??")
				continue;
			(sameFunc(f.symName, f.gdbFunc) ? agree : disagree)[f.lib]++;
		}
	for (const auto& kv : agree)
		if (!disagree.count(kv.first))
			r.verifiedLibs.insert(kv.first);
	for (const auto& kv : disagree)
	{
		r.mismatchLibs.insert(kv.first);
		mismatchAll.insert(kv.first);
	}
	for (auto& th : r.threads)
		chooseNames(th.frames, r.mismatchLibs);
	chooseNames(r.bt, r.mismatchLibs);

	auto usable = [&](const string& lib, string& func) {
		if (r.mismatchLibs.count(lib))
			func.clear();
	};
	string lib;
	for (auto& a : r.scan)
	{
		string where;
		res.resolve(a.ip, true, lib, where, a.func);
		usable(a.lib, a.func);
	}
	// registers: pc is the faulting instruction, lr is the return address (of a leaf function)
	uint64_t v;
	if (findReg(r, {"arm_pc", "pc"}, v))
	{
		res.resolve(v, false, lib, r.pcWhere, r.pcFunc);
		usable(lib, r.pcFunc);
		if (!startsWith(lib, "/"))
			r.pcWhere = lib.empty() ? "not mapped" : lib, r.pcFunc.clear();
	}
	if (findReg(r, {"arm_lr", "lr", "x30"}, v))
	{
		res.resolve(v, true, lib, r.lrWhere, r.lrFunc);
		usable(lib, r.lrFunc);
		if (!startsWith(lib, "/"))
			r.lrWhere = "not a code address", r.lrFunc.clear();
	}
	// With no gdb backtrace and no watchdog scan (it only scans for SIGABRT), scan Stack Data ourselves:
	// values that fall in an executable mapping and resolve to a function are taken as return addresses (heuristic)
	size_t crashFrames = r.bt.size() > r.crashFrom ? r.bt.size() - r.crashFrom : 0;
	if (crashFrames < 3 && r.scan.empty())
	{
		string last;
		for (const auto& w : r.stackWords)
		{
			if (r.hostScan.size() >= 16)
				break;
			const MapEnt* m = res.mapOf(w.second & ~1ULL);
			if (!m || m->perms.find('x') == string::npos || !startsWith(m->path, "/"))
				continue;
			ScanAddr a;
			a.ip = w.second;
			string where;
			uint64_t foff = 0;
			res.resolve(w.second, true, a.lib, where, a.func, &foff);
			usable(a.lib, a.func);
			if (a.func.empty() && symfs.empty() == false)
				continue; // symbol table present but no function found: most likely data, not a return address
			// executable mappings also contain .rodata: values after the last function (_fini) or far from a function entry are data
			string bn = bareName(a.func);
			if (bn == "_fini" || bn == "_init" || foff > 0x8000)
				continue;
			a.off = (w.second & ~1ULL) - m->start + m->pgoff;
			a.mark = hex(w.first); // location on the stack
			string key = a.func.empty() ? where : a.func;
			if (key == last)
				continue;
			last = key;
			r.hostScan.push_back(a);
		}
	}
	for (const auto& u : res.unreadable())
		unreadable.insert(u);
}

string regValue(const Record& r, const vector<string>& names, bool& found)
{
	for (const auto& n : names)
		for (const auto& kv : r.regs)
			if (kv.first == n)
			{
				found = true;
				return hex(kv.second);
			}
	found = false;
	return "";
}

string frameName(const Frame& f)
{
	if (!f.func.empty() && f.func != "??")
		return pretty(f.func, 90);
	return "?";
}

// meaning of si_code (the text written by SSWatchdog is not reliable, see parseLog)
string signalCodeText(int signo, int code)
{
	switch (code)
	{
	case 0: return "SI_USER: sent by kill() (another process or this process)";
	case 0x80: return "SI_KERNEL: sent by the kernel";
	case -1: return "SI_QUEUE: sent by sigqueue()";
	case -2: return "SI_TIMER: POSIX timer expired";
	case -3: return "SI_MESGQ: message queue";
	case -4: return "SI_ASYNCIO: asynchronous IO completed";
	case -6: return "SI_TKILL: sent by tkill()/tgkill() (raise(), abort(), pthread_kill() of this process, or another process)";
	default: break;
	}
	static const map<int, vector<const char*>> codes = {
		{11, {"SEGV_MAPERR: address not mapped", "SEGV_ACCERR: address mapped but no access permission"}},
		{7, {"BUS_ADRALN: misaligned address", "BUS_ADRERR: physical address does not exist", "BUS_OBJERR: object-specific hardware error (e.g. the mapped file was truncated)"}},
		{8, {"FPE_INTDIV: integer divide by zero", "FPE_INTOVF: integer overflow", "FPE_FLTDIV: floating-point divide by zero", "FPE_FLTOVF: floating-point overflow",
			 "FPE_FLTUND: floating-point underflow", "FPE_FLTRES: floating-point inexact result", "FPE_FLTINV: invalid floating-point operation", "FPE_FLTSUB: subscript out of range"}},
		{4, {"ILL_ILLOPC: illegal opcode", "ILL_ILLOPN: illegal operand", "ILL_ILLADR: illegal addressing mode", "ILL_ILLTRP: illegal trap",
			 "ILL_PRVOPC: privileged opcode", "ILL_PRVREG: privileged register", "ILL_COPROC: coprocessor error", "ILL_BADSTK: internal stack error"}},
		{5, {"TRAP_BRKPT: breakpoint", "TRAP_TRACE: trace trap"}},
	};
	auto it = codes.find(signo);
	if (it != codes.end() && code >= 1 && code <= (int)it->second.size())
		return it->second[code - 1];
	return "si_code " + to_string(code);
}

// where fault_address falls: a mapping in Map Data, below the main thread stack [stack], a thread stack guard page (---p anonymous mapping).
// ARM: trap_no 0xe is a data/prefetch abort, error_code is the FSR, bit 11 (WnR) set means write
// short name of si_code ("SI_TKILL: ..." -> "SI_TKILL")
string codeName(const string& text)
{
	size_t p = text.find(": ");
	return p == string::npos ? text : text.substr(0, p);
}

string faultAnalysis(const Record& r, uint64_t fa, string& cat)
{
	uint64_t pc = 0, trap = 0, err = 0;
	bool havePc = findReg(r, {"arm_pc", "pc"}, pc);
	bool haveTrap = findReg(r, {"trap_no"}, trap) && findReg(r, {"error_code"}, err);
	string access = "Access";
	if (havePc && (pc & ~1ULL) == (fa & ~1ULL))
		access = "Execute";
	else if (haveTrap && trap == 0xe)
		access = (err & 0x800) ? "Write" : "Read";

	const MapEnt* m = nullptr;
	for (const auto& e : r.maps)
		if (fa >= e.start && fa < e.end)
			m = &e;
	string where;
	if (fa < 0x1000)
	{
		cat = "null";
		where = "near a null pointer (address < 0x1000, not mapped)";
	}
	else if (!m)
	{
		// main thread stack: the unmapped area right below [stack]
		const MapEnt* stack = nullptr;
		for (const auto& e : r.maps)
			if (e.path == "[stack]")
				stack = &e;
		if (stack && fa < stack->start && stack->start - fa <= 1024 * 1024)
		{
			cat = "stack";
			where = to_string((stack->start - fa) / 1024) + " KB below the main thread stack [stack] (starting at " +
					hex(stack->start) + "), not mapped: the stack is exhausted";
		}
		else
		{
			cat = "unmapped";
			where = "not in any mapping (wild pointer, memory freed and then munmapped, or far out of bounds)";
		}
	}
	else if (m->perms.compare(0, 3, "---") == 0 && (m->path.empty()))
	{
		cat = "guard";
		where = "thread stack guard page (" + hex(m->start) + "-" + hex(m->end) + ", ---p): the thread stack is exhausted";
	}
	else
	{
		string name = m->path.empty() ? "anonymous mapping" : m->path;
		where = name + " (" + m->perms + ", " + hex(m->start) + "-" + hex(m->end) + ")";
		if (access == "Write" && m->perms.size() > 1 && m->perms[1] != 'w')
		{
			cat = "rowrite";
			where += ", the mapping is read-only: write to read-only memory (string literal, const data or code segment)";
		}
		else if (access == "Execute" && m->perms.size() > 2 && m->perms[2] != 'x')
		{
			cat = "noexec";
			where += ", the mapping is not executable: jumped into a data area";
		}
		else
			cat = "mapped";
	}
	return access + " address " + hex(fa) + ": " + where;
}

// cause and fault location
void diagnose(Record& r)
{
	if (r.haveCode)
		r.codeText = signalCodeText(r.signo, r.siCode);
	vector<string> names;
	for (size_t i = r.crashFrom; i < r.bt.size(); i++)
	{
		names.push_back(bareName(r.bt[i].func));
		if (r.bt[i].gdbFunc != r.bt[i].func)
			names.push_back(bareName(r.bt[i].gdbFunc));
	}
	// without a gdb backtrace, determine the cause from the functions found by the stack scan (the watchdog's or of Stack Data) (heuristic)
	const vector<ScanAddr>& heur = r.scan.empty() ? r.hostScan : r.scan;
	if (r.bt.size() <= r.crashFrom)
		for (const auto& a : heur)
			if (!a.func.empty())
				names.push_back(bareName(a.func));
	auto has = [&](const string& n) { return find(names.begin(), names.end(), n) != names.end(); };
	auto hasSub = [&](const string& s) {
		for (const auto& n : names)
			if (contains(n, s))
				return true;
		return false;
	};

	// fault location: the first application code frame in the crash backtrace
	const Frame* loc = nullptr;
	size_t locIdx = 0;
	for (size_t i = r.crashFrom; i < r.bt.size(); i++)
	{
		const Frame& f = r.bt[i];
		if (f.signalMark || (!f.hasIp && f.func == "??"))
			continue;
		if (!f.lib.empty() && systemLib(f.lib))
			continue;
		loc = &f;
		locIdx = i;
		break;
	}
	if (loc)
	{
		r.location = loc->func.empty() || loc->func == "??" ? "?" : pretty(bareName(loc->func), 100);
		r.locWhere = loc->where;
		if (r.location == "?")
		{
			// static function (no symbol on the board and no usable symbol table): describe the location by its caller
			for (size_t i = locIdx + 1; i < r.bt.size(); i++)
				if (frameName(r.bt[i]) != "?" && !r.bt[i].signalMark)
				{
					r.location = "function called by " + bareName(frameName(r.bt[i]));
					break;
				}
		}
		vector<string> ch;
		for (size_t i = locIdx; i < r.bt.size() && ch.size() < 4; i++)
		{
			const Frame& f = r.bt[i];
			if (f.signalMark || systemLib(f.lib) || bareName(f.func) == "__libc_start_main")
				continue;
			string n = frameName(f);
			if (n == "?" && !f.where.empty())
				n = f.where;
			n = bareName(n);
			if (ch.empty() || ch.back() != n)
				ch.push_back(n);
		}
		for (size_t i = 0; i < ch.size(); i++)
			r.chain += (i ? " ← " : "") + ch[i];
	}
	else
	{
		// no gdb backtrace (gdb could not run): use in order the application code at pc, at lr, the throw/abort site
		// marked by the watchdog stack scan (only for SIGABRT), then the addresses we found by scanning Stack Data
		uint64_t pc = 0, lr = 0;
		findReg(r, {"arm_pc", "pc"}, pc);
		findReg(r, {"arm_lr", "lr", "x30"}, lr);
		auto libOf = [&](uint64_t ip) -> string {
			for (const auto& m : r.maps)
				if (ip >= m.start && ip < m.end)
					return m.path;
			return "";
		};
		string pcLib = pc ? libOf(pc & ~1ULL) : "", lrLib = lr ? libOf(lr & ~1ULL) : "";
		if (!r.pcWhere.empty() && startsWith(pcLib, "/") && !systemLib(pcLib))
		{
			r.location = r.pcFunc.empty() ? "?" : pretty(bareName(r.pcFunc), 100);
			r.locWhere = r.pcWhere + ", located by pc";
		}
		else if (!r.lrWhere.empty() && startsWith(lrLib, "/") && !systemLib(lrLib))
		{
			r.location = r.lrFunc.empty() ? "?" : pretty(bareName(r.lrFunc), 100);
			r.locWhere = r.lrWhere + ", located by lr, pc is in a system library" + (r.pcFunc.empty() ? string() : " (" + bareName(r.pcFunc) + ")");
		}
		else
		{
			const ScanAddr* hit = nullptr;
			for (const auto& a : r.scan)
				if (contains(a.mark, "throw/abort site"))
				{
					hit = &a;
					break;
				}
			for (const auto& a : r.scan)
				if (!hit && !systemLib(a.lib))
					hit = &a;
			const char* how = "watchdog stack scan, heuristic";
			if (!hit)
			{
				how = "stack data scan, heuristic";
				for (const auto& a : r.hostScan)
					if (!systemLib(a.lib))
					{
						hit = &a;
						break;
					}
			}
			if (hit)
			{
				r.location = hit->func.empty() ? "?" : pretty(bareName(hit->func), 100);
				r.locWhere = baseName(hit->lib) + "+" + hex(hit->off) + ", " + how;
			}
		}
	}
	if (r.bt.size() <= r.crashFrom)
	{
		// in the stack scan, the first application function outside a glibc check function (__sprintf_chk, __assert_fail...) is its caller,
		// which is more reliable than "the first application code address" (stale return addresses left on the stack are mostly closer to SP)
		for (size_t i = 0; i < heur.size(); i++)
		{
			string bn = bareName(heur[i].func);
			bool check = (startsWith(bn, "__") && endsWith(bn, "_chk") && bn != "__chk_fail") || bn == "__assert_fail" ||
						 bn == "__cxa_throw" || bn == "malloc_printerr";
			if (!check)
				continue;
			for (size_t j = i + 1; j < heur.size(); j++)
				if (!systemLib(heur[j].lib))
				{
					r.location = heur[j].func.empty() ? "?" : pretty(bareName(heur[j].func), 100);
					r.locWhere = baseName(heur[j].lib) + "+" + hex(heur[j].off) + ", caller of " + bn + " in the stack scan (heuristic)";
					break;
				}
		}
	}
	string at = r.location.empty() || r.location == "?" ? "" : " (" + bareName(r.location) + ")";

	string chk;
	for (const auto& n : names)
		if (startsWith(n, "__") && endsWith(n, "_chk") && n != "__chk_fail" && n != "__stack_chk_fail")
		{
			chk = n.substr(2, n.size() - 6);
			break;
		}

	if (!r.cxxException.empty())
	{
		r.kind = "Uncaught C++ exception";
		r.reason = "Uncaught C++ exception " + r.cxxException + ", std::terminate() called abort() to end the process";
		r.advice = "Catch the exception at the fault location" + at + " or in its callers, or check the condition that throws it (e.g. std::out_of_range, std::bad_alloc)";
	}
	else if (has("__stack_chk_fail"))
	{
		r.kind = "Stack protector";
		r.reason = "The stack protector found stack data overwritten before the function returned (stack smashing detected): out-of-bounds write to an array on the stack";
		r.advice = "Check the write lengths of arrays and structs on the stack at the fault location" + at + " (strcpy/sprintf/memcpy/loop indexes)";
	}
	else if (has("__fortify_fail") || has("__chk_fail") || has("__fortify_fail_abort"))
	{
		r.kind = "Buffer overflow (FORTIFY)";
		string fn = chk.empty() ? "a string/memory function" : chk + "()";
		r.reason = "The glibc _FORTIFY_SOURCE check found that " + fn + " would write more than the destination buffer holds, and called abort()";
		if (chk == "sprintf" || chk == "vsprintf")
			r.reason += ": the formatted string is longer than the destination buffer";
		else if (chk == "snprintf" || chk == "vsnprintf")
			r.reason += ": the length argument passed to snprintf is larger than the real size of the buffer";
		r.advice = "Check the destination buffer size of " + fn + " at the fault location" + at + " and the maximum length of what is written; " +
				   (chk == "sprintf" || chk == "vsprintf" || chk == "strcpy" || chk == "strcat"
						? "use functions with a length such as snprintf/strncpy (length sizeof(destination buffer)), or enlarge the buffer"
						: "make sure the length argument is not larger than sizeof(destination buffer)");
	}
	else if (has("malloc_printerr") || ((has("__libc_message") || r.signo == 6) &&
										(hasSub("_int_free") || hasSub("_int_malloc") || hasSub("_int_realloc") ||
										 has("free") || has("malloc") || has("realloc") || has("cfree"))))
	{
		r.kind = "Heap corruption";
		r.reason = "glibc detected heap corruption in malloc/free (double free, out-of-bounds write or use after free) and called abort()";
		r.advice = "Check memory frees and buffer overruns near the fault location" + at + "; the place where corruption is detected is often not where it "
				   "happened, reproduce it on the host with AddressSanitizer or valgrind";
	}
	else if (has("__assert_fail") || has("__assert_fail_base"))
	{
		r.kind = "assert failed";
		r.reason = "assert failed, abort() called";
		r.advice = "Look at the assert condition at the fault location" + at;
	}
	else if (has("std::terminate") || has("__cxa_throw") || hasSub("__verbose_terminate_handler") ||
			 hasSub("__terminate"))
	{
		r.kind = "Uncaught C++ exception";
		r.reason = "A thrown C++ exception was not caught, std::terminate() called abort() to end the process";
		r.advice = "Catch the exception at the fault location" + at + " or in its callers";
	}
	else if (has("__cxa_pure_virtual"))
	{
		r.kind = "Pure virtual call";
		r.reason = "A pure virtual function was called: the object was already destroyed, or a virtual function was called in a constructor/destructor";
		r.advice = "Check the lifetime of the objects used at the fault location" + at;
	}
	else
	{
		uint64_t fa = 0;
		bool haveFa = findReg(r, {"fault_address", "fault_addr"}, fa);
		string cat;
		if (haveFa && (r.signo == 11 || r.signo == 7))
			r.faultText = faultAnalysis(r, fa, cat);
		switch (r.signo)
		{
		case 11:
			if (cat == "null")
			{
				r.kind = "Null pointer access";
				r.reason = r.faultText + ": null pointer (or null pointer plus a small offset, i.e. a struct member accessed through a null pointer)";
				r.advice = "Check when the pointers used at the fault location" + at + " can be NULL";
			}
			else if (cat == "stack" || cat == "guard")
			{
				r.kind = "Stack overflow";
				r.reason = r.faultText + " (infinite recursion, or local arrays on the stack too large)";
				r.advice = "Check recursive calls and large local arrays near the fault location" + at + "; if the thread stack is too small, increase it with pthread_attr_setstacksize";
			}
			else if (cat == "rowrite")
			{
				r.kind = "Write to read-only memory";
				r.reason = r.faultText;
				r.advice = "Check whether the fault location" + at + " modifies a string literal (char* p = \"...\") or const data";
			}
			else if (cat == "noexec" || startsWith(r.faultText, "Execute "))
			{
				r.kind = "Jump to invalid address";
				r.reason = r.faultText + ": function pointer, vtable or return address on the stack corrupted";
				r.advice = "Check whether the function pointers or objects called at the fault location" + at + " are valid (destroyed objects, wild pointers), and whether stack buffers overflow";
			}
			else
			{
				r.kind = "Invalid memory access";
				r.reason = (r.faultText.empty() ? string("Access to an invalid memory address") : r.faultText) +
						   ": wild pointer, freed memory or array out of bounds";
				r.advice = "Check the pointers and indexes used at the fault location" + at;
			}
			break;
		case 7:
			r.kind = "Bus error";
			if (r.haveCode && r.siCode == 1)
				r.reason = "Bus error: misaligned address (" + r.faultText + ")";
			else if (r.haveCode && r.siCode == 3)
				r.reason = "Bus error: the accessed mapped file was truncated or the underlying storage failed (" + r.faultText + ")";
			else
				r.reason = "Bus error: misaligned address, or access to a truncated mapped file" + (r.faultText.empty() ? string() : " (" + r.faultText + ")");
			r.advice = "Check pointer type casts (misaligned access) and mmapped files at the fault location" + at;
			break;
		case 8:
			r.kind = "Arithmetic exception";
			r.reason = "Arithmetic exception (SIGFPE): " + (r.haveCode ? r.codeText : string("integer divide by zero or overflow"));
			r.advice = "Check the divisions and where the divisors come from at the fault location" + at;
			break;
		case 4:
			r.kind = "Illegal instruction";
			r.reason = "An illegal instruction was executed (SIGILL): a corrupted function pointer or stack jumped into a data area; or the program used an instruction the CPU does not support";
			r.advice = "Check the function pointers called and the stack buffers at the fault location" + at;
			break;
		case 6:
			r.kind = "abort()";
			r.reason = "The process called abort()" + (r.location.empty() ? string() : ", caller " + bareName(r.location));
			r.advice = "Find out why the fault location" + at + " calls abort()";
			break;
		case 14:
			r.kind = "Unhandled SIGALRM";
			r.reason = "An alarm()/setitimer() timer expired, the process does not handle SIGALRM, and the watchdog signal handler treated it as a termination signal";
			r.advice = "Check who in the process calls alarm()/setitimer() (or the sleep implementation); install a SIGALRM handler or use another timing method";
			break;
		case 10:
		case 12:
			r.kind = "Unhandled SIGUSR";
			r.reason = "Received " + signalText(r.signo) + ", which the process does not handle" + (r.haveCode ? " (" + codeName(r.codeText) + ")" : string());
			r.advice = "Check who sends " + signalText(r.signo) + " to the process, and whether the process should install a handler";
			break;
		case 1:
		case 2:
		case 3:
		case 15:
			r.kind = "Terminated";
			// SSWatchdog does not record SIGTERM sent by kill() (si_code 0, normal shutdown/restart); a recorded SIGTERM comes from tgkill etc.
			r.reason = "Received " + signalText(r.signo) + (r.haveCode ? " (" + codeName(r.codeText) + ")" : string()) +
					   ": termination signal sent by another process or by this process";
			if (r.signo == 15 && r.haveCode && r.siCode != 0)
				r.reason += "; the watchdog does not record SIGTERM sent by kill() (normal shutdown), so this one was not sent by kill()";
			if (r.senderPid >= 0)
			{
				string who = (r.sender.empty() || r.sender == "(exited)" ? string("an exited process") : r.sender) + " (PID " +
							 to_string(r.senderPid) + ")";
				r.reason += r.senderPid == r.pid ? "; the process sent it to itself" : "; the sender is " + who;
				r.advice = r.senderPid == r.pid ? "Find out who in the process calls raise()/kill(getpid())"
												: "Find out why " + who + " stopped the process (watchdog restarting an unresponsive process, upgrade, shutdown)";
			}
			else
				r.advice = "Use the system log (ServLog) to find out who was stopping the process at that time (watchdog restarting an unresponsive process, upgrade, shutdown)";
			break;
		case 31:
			r.kind = "Bad system call";
			r.reason = "SIGSYS: a nonexistent or forbidden system call was made";
			r.advice = "Check the system calls used at the fault location" + at;
			break;
		default:
			r.kind = "Signal " + signalText(r.signo);
			r.reason = "Received signal " + signalText(r.signo) + (r.sigDesc.empty() ? string() : " (" + r.sigDesc + ")");
			r.advice = "Look at the fault location" + at;
			break;
		}
	}
}

string fmtTime(time_t t)
{
	if (!t)
		return "";
	char b[32];
	struct tm tmv;
	localtime_r(&t, &tmv);
	strftime(b, sizeof(b), "%Y-%m-%d %H:%M:%S", &tmv);
	return b;
}

// process name: the name given by ex_<name>.txt (after a process monitored by the watchdog exits, ex_<PID>.txt is renamed to the process name);
// with only a PID (CGI and other unmonitored processes) use the executable name from Map Data, failing that the thread name
string procText(const Record& r)
{
	if (!r.proc.empty() && !isNumTok(r.proc))
		return r.proc;
	if (!r.exe.empty())
		return baseName(r.exe);
	if (!r.thread.empty())
		return r.thread;
	return r.proc.empty() ? "?" : r.proc;
}

bool isWatchdog(const Record& r)
{
	return r.proc == "SSWatchdog" || baseName(r.exe) == "SSWatchdog";
}

void printDetail(ostream& o, const Record& r, int seq, size_t maxScan)
{
	o << "### " << seq << ". " << procText(r);
	if (r.pid >= 0)
		o << " (PID " << r.pid << ")";
	o << " · " << (r.recorded.empty() ? "time unknown" : r.recorded) << " · " << signalText(r.signo);
	if (r.inWindow)
		o << " · during the capture";
	o << "\n\n";
	o << "- **Cause**: " << r.reason << "\n";
	if (!r.location.empty())
		o << "- **Fault location**: " << r.location << (r.locWhere.empty() ? "" : " (" + r.locWhere + ")") << "\n";
	if (!r.chain.empty() && contains(r.chain, "←"))
		o << "- **Call chain**: " << r.chain << "\n";
	o << "- **Advice**: " << r.advice << "\n";
	if (isWatchdog(r))
		o << "- **This is a record of the watchdog process SSWatchdog itself**: its signal handler restarts the system within 10 seconds after recording\n";
	o << "- Thread: " << (r.thread.empty() ? "?" : r.thread);
	if (r.tid >= 0)
		o << " (TID " << r.tid << (r.pid >= 0 && r.tid != r.pid ? ", not the main thread" : "") << ")";
	if (r.ppid >= 0)
		o << ", parent process " << r.ppid;
	if (!r.firmware.empty())
		o << ", firmware " << r.firmware;
	o << "\n";
	o << "- Signal: " << r.signo << " " << signalName(r.signo);
	if (!r.sigDesc.empty())
		o << " (" << r.sigDesc << ")";
	if (!r.codeText.empty())
		o << ", " << r.codeText;
	else if (!r.codeDesc.empty() && r.codeDesc != "Unknown signal and code")
		o << ", " << r.codeDesc;
	if (r.siErrno)
		o << ", si_errno " << r.siErrno;
	if (r.senderPid >= 0)
		o << ", sender " << (r.sender.empty() ? "?" : r.sender) << " (PID " << r.senderPid
		  << (r.senderUid >= 0 ? ", UID " + to_string(r.senderUid) : string()) << ")";
	o << "\n";
	if (!r.faultText.empty())
		o << "- Fault address: " << r.faultText << "\n";
	bool f1, f2;
	string pc = regValue(r, {"arm_pc", "pc"}, f1), lr = regValue(r, {"arm_lr", "lr", "x30"}, f2);
	auto regText = [](const string& v, const string& func, const string& where) {
		string t = v;
		if (!func.empty() || !where.empty())
			t += " (" + (func.empty() ? string("?") : bareName(pretty(func, 80))) + (where.empty() ? "" : ", " + where) + ")";
		return t;
	};
	if (f1 || f2)
	{
		o << "- Registers: ";
		if (f1)
			o << "pc " << regText(pc, r.pcFunc, r.pcWhere);
		if (f2)
			o << (f1 ? "; " : "") << "lr " << regText(lr, r.lrFunc, r.lrWhere);
		o << "\n";
	}
	if (!r.source.empty())
		o << "- Source: " << r.source << "\n";
	if (!r.mismatchLibs.empty())
	{
		o << "- **Symbol table version mismatch**: ";
		size_t n = 0;
		for (const auto& l : r.mismatchLibs)
			o << (n++ ? ", " : "") << baseName(l);
		o << ": the symbol table results do not match the function names gdb resolved on the board, so they are not from the same build; "
			 "for these libraries only the gdb results are shown and ?? cannot be resolved; upload the symbol table exported when firmware "
		  << (r.firmware.empty() ? "" : r.firmware + " ") << "was built and process again\n";
	}
	o << "\n";

	if (!r.bt.empty())
	{
		if (r.crashFrom > 0)
			o << "Backtrace (gdb; #0–#" << r.crashFrom - 1
			  << " are the watchdog signal handler that records the exception, omitted; function names resolved from the symbol table where gdb shows ?? or a different name are marked *):\n\n";
		else
			o << "Backtrace (gdb; function names resolved from the symbol table where gdb shows ?? or a different name are marked *):\n\n";
		o << "| # | Function | Location (library + file offset) | Note |\n| --- | --- | --- | --- |\n";
		for (size_t i = r.crashFrom; i < r.bt.size(); i++)
		{
			const Frame& f = r.bt[i];
			string note;
			string name = frameName(f);
			if (f.symfsName && bareName(f.func) != bareName(f.gdbFunc))
				name += " *";
			if (!r.locWhere.empty() && f.where == r.locWhere)
				note = "fault location";
			else if (!f.lib.empty() && systemLib(f.lib))
				note = "system library";
			if (f.symMismatch)
				note += string(note.empty() ? "" : "; ") + "symbol table version mismatch";
			else if (f.symfsName && !r.mismatchLibs.empty() && !r.verifiedLibs.count(f.lib))
				note += string(note.empty() ? "" : "; ") + "function name not verified";
			string where = f.where.empty() ? (f.lib.empty() ? "" : baseName(f.lib)) : f.where;
			o << "| " << f.idx << " | " << cell(name) << " | " << cell(where) << " | " << note << " |\n";
		}
		o << "\n";
	}
	else if (r.gdbFailed)
		o << "No gdb backtrace (the watchdog could not start gdb); the fault location is inferred from the registers and stack data.\n\n";
	else if (r.hasBacktrace)
		o << "No gdb backtrace (gdb could not run on the board, or attaching to the process failed); the fault location is inferred from the registers and stack data.\n\n";
	else
		o << "The record has no Backtrace section (the watchdog could not start gdb); the fault location is inferred from the registers and stack data.\n\n";
	// stack scan: only useful when there is no gdb backtrace or it is too short
	size_t crashFrames = r.bt.size() > r.crashFrom ? r.bt.size() - r.crashFrom : 0;
	if (!r.hostScan.empty())
	{
		o << "Values in Stack Data that point to code (from SP upward, heuristic: may include stale data left by functions that already returned; "
			 "there are no gdb function names to check the symbol table against, so the symbol table must be from the same build as the firmware):\n\n";
		o << "| # | Function | Location (library + file offset) | Address on the stack |\n| --- | --- | --- | --- |\n";
		for (size_t i = 0; i < r.hostScan.size() && i < maxScan; i++)
		{
			const auto& a = r.hostScan[i];
			o << "| " << i << " | " << cell(a.func.empty() ? "?" : pretty(a.func, 90)) << " | "
			  << cell(baseName(a.lib) + "+" + hex(a.off)) << " | " << a.mark << " |\n";
		}
		o << "\n";
	}
	else if (crashFrames < 3 && r.scan.empty() && r.haveStack && r.stackWords.empty())
		o << "No stack data: the old watchdog only dumps the main thread's [stack], so this is empty when the crash happened in another thread.\n\n";
	if (!r.scan.empty() && crashFrames < 3)
	{
		o << "Return addresses found on the stack (heuristic scan, may include stale data left by functions that already returned, for reference only):\n\n";
		o << "| # | Function | Location (library + file offset) | Note |\n| --- | --- | --- | --- |\n";
		for (size_t i = 0; i < r.scan.size() && i < maxScan; i++)
		{
			const auto& a = r.scan[i];
			o << "| " << i << " | " << cell(a.func.empty() ? "?" : pretty(a.func, 90)) << " | "
			  << cell(baseName(a.lib) + "+" + hex(a.off)) << " | " << cell(a.mark) << " |\n";
		}
		o << "\n";
	}
	else if (!r.scan.empty())
		o << "(The record also has " << r.scan.size() << " return addresses from the stack scan; they are heuristic results and are not listed when the gdb backtrace is complete)\n\n";

	// other threads (gdb thread apply all backtrace): where each thread was at the crash, to judge whether other threads are involved
	if (r.threads.size() > 1)
	{
		o << "Other threads (" << r.threads.size() - 1 << ", where they were at the crash):\n\n";
		o << "| LWP | Thread | Innermost | First application function |\n| --- | --- | --- | --- |\n";
		size_t n = 0;
		for (size_t i = 0; i < r.threads.size(); i++)
		{
			if ((int)i == r.crashThread)
				continue;
			if (++n > 40)
			{
				o << "| ... | " << r.threads.size() - 1 - 40 << " more threads | | |\n";
				break;
			}
			const Thread& th = r.threads[i];
			string top, biz;
			for (const auto& f : th.frames)
			{
				string nm = frameName(f);
				if (nm == "?" && !f.where.empty())
					nm = f.where;
				if (top.empty())
					top = bareName(nm);
				if (biz.empty() && !f.lib.empty() && !systemLib(f.lib) && nm != "?")
					biz = bareName(nm);
			}
			o << "| " << (th.lwp >= 0 ? to_string(th.lwp) : "?") << " | " << cell(th.name) << " | " << cell(top) << " | "
			  << cell(biz) << " |\n";
		}
		o << "\n";
	}
}

} // namespace

int exceptReport(const Options& opt)
{
	ifstream in(opt.exceptLog);
	if (!in)
	{
		cerr << "Cannot open the exception log: " << opt.exceptLog << "\n";
		return 1;
	}
	vector<Record> recs = parseLog(in);
	struct stat st;
	long long fsize = stat(opt.exceptLog.c_str(), &st) == 0 ? (long long)st.st_size : 0;

	string symfs = opt.symfs;
	bool haveSyms = false;
	if (!symfs.empty())
	{
		struct stat ds;
		haveSyms = stat(symfs.c_str(), &ds) == 0 && S_ISDIR(ds.st_mode);
		// an empty directory (passed by perf-web when no symbol table was uploaded) means no symbol table
		if (haveSyms)
		{
			string probe = symfs + "/usr";
			struct stat ps;
			haveSyms = stat(probe.c_str(), &ps) == 0;
		}
	}
	time_t since = opt.exceptSince.empty() ? 0 : parseTime(opt.exceptSince);
	time_t until = opt.exceptUntil.empty() ? 0 : parseTime(opt.exceptUntil);

	set<string> unreadable, mismatch;
	for (auto& r : recs)
	{
		resolveRecord(r, haveSyms ? symfs : "", unreadable, mismatch);
		diagnose(r);
		r.inWindow = since && r.when && r.when >= since && (!until || r.when <= until + 60);
	}

	// newest first
	vector<Record*> order;
	for (auto& r : recs)
		order.push_back(&r);
	stable_sort(order.begin(), order.end(), [](const Record* a, const Record* b) {
		if (a->when != b->when)
			return a->when > b->when;
		return a->no > b->no;
	});

	ostream& o = cout;
	o << "# Exception Report\n\n";
	o << "| Item | Content |\n| --- | --- |\n";
	o << "| File | " << cell(baseName(opt.exceptLog)) << " (" << (fsize + 1023) / 1024 << " KB), the controller's "
	  << "/data/System/SysLogs/ExceptLog.txt and the ex_*.txt not yet merged |\n";
	set<string> procs, fws;
	time_t first = 0, last = 0;
	int inWin = 0;
	for (const auto& r : recs)
	{
		procs.insert(procText(r));
		if (!r.firmware.empty())
			fws.insert(r.firmware);
		if (r.when)
		{
			if (!first || r.when < first)
				first = r.when;
			if (r.when > last)
				last = r.when;
		}
		inWin += r.inWindow;
	}
	o << "| Exception records | " << recs.size();
	if (!recs.empty())
		o << ", " << procs.size() << " processes";
	if (first)
		o << ", " << fmtTime(first) << (last != first ? " ~ " + fmtTime(last) : string());
	o << " |\n";
	if (since)
	{
		o << "| During the capture | " << fmtTime(since) << (until ? " ~ " + fmtTime(until) : string()) << ": ";
		o << (inWin ? to_string(inWin) + " exceptions (marked ★ in the summary table)" : string("no exceptions")) << " |\n";
	}
	if (!fws.empty())
	{
		string s;
		for (const auto& f : fws)
			s += (s.empty() ? "" : ", ") + f;
		o << "| Firmware version | " << cell(s) << " |\n";
	}
	o << "| Symbol table | ";
	if (haveSyms && !mismatch.empty())
	{
		o << "**Does not match the firmware version**: ";
		size_t n = 0;
		for (const auto& l : mismatch)
			o << (n++ ? ", " : "") << cell(baseName(l));
		o << ": the symbol table results do not match the function names gdb resolved on the board, so only the gdb results are used for these libraries (static functions are shown as ?). "
			 "Upload the symbol table exported from the same build as the firmware above and process again";
	}
	else if (haveSyms)
		o << "Used (functions that gdb shows as ?? are resolved from the symbol table, and checked against the function names resolved by gdb)";
	else
		o << "Not uploaded: only the exported function names resolved by gdb on the board are available, static functions are shown as ?";
	o << " |\n\n";

	if (recs.empty())
	{
		o << "No exception records.\n";
		return 0;
	}

	o << "## 1. Summary\n\n";
	o << "| # | Time | Process | Signal | Cause | Fault location |\n| --- | --- | --- | --- | --- | --- |\n";
	int seq = 0;
	map<const Record*, int> seqOf;
	for (const Record* r : order)
	{
		seqOf[r] = ++seq;
		string loc = r->location.empty() ? "?" : bareName(r->location);
		if (!r->locWhere.empty())
			loc += " (" + r->locWhere + ")";
		o << "| " << seq << " | " << (r->inWindow ? "★ " : "") << cell(r->recorded) << " | " << cell(procText(*r)) << " | "
		  << signalText(r->signo) << " | " << cell(r->kind) << " | " << cell(loc) << " |\n";
	}
	o << "\n";

	int sec = 2;
	if (recs.size() > 1)
	{
		// merge exceptions with the same process, cause and location
		struct Group
		{
			string proc, kind, loc;
			int count = 0;
			time_t last = 0;
			int lastSeq = 0;
		};
		map<string, Group> groups;
		for (const Record* r : order)
		{
			string loc = r->location.empty() ? "?" : bareName(r->location);
			string key = procText(*r) + "|" + r->kind + "|" + loc;
			Group& g = groups[key];
			if (!g.count)
			{
				g.proc = procText(*r);
				g.kind = r->kind;
				g.loc = loc;
				g.last = r->when;
				g.lastSeq = seqOf[r];
			}
			g.count++;
		}
		vector<Group> gv;
		for (auto& kv : groups)
			gv.push_back(kv.second);
		sort(gv.begin(), gv.end(), [](const Group& a, const Group& b) {
			if (a.count != b.count)
				return a.count > b.count;
			return a.last > b.last;
		});
		o << "## 2. Identical exceptions\n\n";
		o << "Exceptions with the same process, cause and fault location are merged into one row, sorted by count.\n\n";
		o << "| Process | Cause | Fault location | Count | Latest |\n| --- | --- | --- | --- | --- |\n";
		for (const auto& g : gv)
			o << "| " << cell(g.proc) << " | " << cell(g.kind) << " | " << cell(g.loc) << " | " << g.count << " | "
			  << fmtTime(g.last) << " (#" << g.lastSeq << ") |\n";
		o << "\n";
		sec = 3;
	}

	const char* secName[] = {"", "1", "2", "3"};
	o << "## " << secName[sec] << ". Exception details\n\n";
	int maxDetail = opt.exceptMax > 0 ? opt.exceptMax : 20;
	int shown = 0, skipped = 0;
	for (const Record* r : order)
	{
		if (shown >= maxDetail && !r->inWindow)
		{
			skipped++;
			continue;
		}
		printDetail(o, *r, seqOf[r], 16);
		shown++;
	}
	if (skipped)
		o << skipped << " older exceptions are not listed in detail (adjust with --except-max), see the summary table above.\n\n";

	if (haveSyms && !unreadable.empty())
	{
		o << "These files are not in the symbol table, so their functions cannot be resolved: ";
		size_t n = 0;
		for (const auto& u : unreadable)
		{
			if (n++ >= 10)
			{
				o << " and others, " << unreadable.size() << " in total";
				break;
			}
			o << (n > 1 ? ", " : "") << u;
		}
		o << "\n";
	}
	return 0;
}

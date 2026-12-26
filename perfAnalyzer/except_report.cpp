// except_report.cpp - 异常日志（ExceptLog.txt）分析，见 except_report.h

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
	string gdbFunc;			 // gdb 给出的函数名（?? 表示未知）
	string gdbLib;			 // from 后面的库
	// 解析结果
	string func;  // 最终显示的函数名
	string where; // 库名+0x文件偏移
	string lib;	  // 所在文件完整路径
	string symName; // 符号表解析出的函数名
	bool symfsName = false;
	bool symMismatch = false; // 该库的符号表与板子上的程序不是同一版本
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

// gdb "thread apply all backtrace" 中的一个线程
struct Thread
{
	string header; // "Thread 3 (Thread 0xb4dff460 (LWP 912) "name"):"
	long lwp = -1;
	string name;
	vector<Frame> frames;
};

struct Record
{
	int no = 0; // 文件中的序号（从 1 开始）
	string proc, recorded, firmware, source;
	bool previous = false;
	int signo = -1;
	string sigDesc, codeDesc;
	long pid = -1, tid = -1, ppid = -1;
	string thread;
	vector<pair<string, uint64_t>> regs;
	vector<string> mapLines;
	vector<MapEnt> maps;
	vector<Thread> threads; // gdb 调用栈：SSWatchdog 用 thread apply all backtrace，进程的每个线程都有
	bool hasBacktrace = false;
	bool haveCode = false;
	int siCode = 0;		 // siginfo->si_code（日志中按无符号数写出，这里还原成有符号）
	int siErrno = 0;
	long senderPid = -1; // siginfo->si_pid / Sender（新版看门狗对 kill/tgkill/sigqueue 发送的信号记录发送者）
	long senderUid = -1;
	string sender;
	bool gdbFailed = false;	 // "ERROR: unable to run gdb"
	bool threadStack = false; // Stack Data 是崩溃线程自己的栈（新版看门狗）
	bool haveStack = false; // Stack Data：SP 和 [stack] 的范围（SSWatchdog 只取主线程的 [stack]）
	uint64_t stackSP = 0, stackMin = 0, stackMax = 0;
	vector<pair<uint64_t, uint64_t>> stackWords; // Stack Data 的内存内容：地址、32 位值
	string exe;									 // Map Data 中的可执行文件（第一条有路径的映射）
	string cxxException;
	vector<ScanAddr> scan;
	set<string> mismatchLibs; // 符号表版本不符的库
	set<string> verifiedLibs; // 符号表与 gdb 结果核对一致的库
	// 分析结果
	vector<Frame> bt; // 崩溃线程的调用栈
	size_t crashFrom = 0; // bt 中 <signal handler called> 之后的第一帧
	int crashThread = -1; // threads 中崩溃线程的下标
	string pcFunc, pcWhere, lrFunc, lrWhere; // 寄存器 pc、lr 解析出的函数和位置
	vector<ScanAddr> hostScan; // 没有 gdb 调用栈时，从 Stack Data 中找出的代码地址（启发式）
	string codeText;		   // si_code 的含义
	string faultText;		   // fault_address 的说明（落在哪个映射、读/写/执行）
	string kind;		  // 原因分类（用于汇总）
	string reason, advice;
	string location, locWhere; // 出错位置：函数名、库+偏移
	string chain;			   // 出错位置往外的调用链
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

// Markdown 表格单元格：去掉 | 和换行
string cell(const string& s)
{
	string r;
	for (char c : s)
		r += (c == '|') ? '/' : (c == '\n' ? ' ' : c);
	return r;
}

// "func(args) const" -> "func"；用于规则匹配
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

// 去掉 gdb 帧文本末尾的参数列表 " (a=1, b=2)" 或 " ()"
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
			return s; // 函数签名本身的括号（gdb 只给了签名、没有参数列表）
		}
	}
	return s;
}

// gdb 一帧："#5  0xf709bb88 in fgets () from /lib/.../libc.so.6"、"#7  <signal handler called>"、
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

// 栈扫描行："#09 0xf6c1259c  /lib/arm-linux-gnueabihf/libdbus-1.so.3.19.11 + 0x1959c   <== throw/abort site"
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

// gdb 的输出：线程标题 "Thread 2 (Thread 0xb4dff460 (LWP 912) "name"):" 或 "Thread 1 (process 2957):"，后面是帧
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
	vector<string> btLines; // Backtrace 小节（续行已拼接）
	size_t btPrevLen = 0;
	auto flush = [&]() {
		if (!btLines.empty())
			parseBacktrace(btLines, cur); // gdb 没有运行完（popen 失败时没有 Backtrace end）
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
			// 没有分隔行的文件（单个 ex_*.txt）也能解析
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

		// 小节标题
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
			// 文字说明由 getSignalCodeString() 给出，它按 si_code 分支、没有区分信号，
			// SIGSEGV/SIGBUS/SIGFPE 的说明常常是错的；以 si_code 数值为准（signalCodeText）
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
			// SSWatchdog 用 128 字节的缓冲区 fgets 读 gdb 的输出、每块写成一行：长的帧（C++ 函数签名）
			// 被拆成多行，正好 127 个字符的行后面是它的续行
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

// glibc、C++ 运行库、看门狗等不属于业务代码的库：出错位置跳过它们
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

	// 解析一个地址；ret 为 true 表示是返回地址（查函数时用 ip-1，避免落到下一个函数）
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

// 崩溃线程：有 <signal handler called> 的那个，否则第一个
// 崩溃线程：LWP 等于记录中的 Thread ID 的线程（SSWatchdog 在崩溃线程中运行信号处理函数），
// 其次是有 <signal handler called> 的线程，否则第一个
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

// 两个函数名是否指同一个函数：忽略参数、glibc 内部别名前缀（__GI_、__libc_、_IO_）和开头的下划线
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

// 解析一个线程的帧（库、位置、符号表函数名）
void resolveFrames(vector<Frame>& frames, Resolver& res)
{
	for (size_t i = 0; i < frames.size(); i++)
	{
		Frame& f = frames[i];
		if (f.signalMark)
			continue;
		if (f.hasIp)
		{
			// 最内层一帧和紧跟在信号处理之后的一帧是出错时的 PC，其余是返回地址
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
	// 版本核对：gdb 在板子上用动态符号表解析出了名字（可信）的帧，符号表解析的名字应与之相同；
	// 不同说明符号表与板子上的这个库不是同一次编译，该库的符号表结果全部不用。所有线程的帧都参与核对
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
	// 寄存器：pc 是出错的指令，lr 是（叶子函数的）返回地址
	uint64_t v;
	if (findReg(r, {"arm_pc", "pc"}, v))
	{
		res.resolve(v, false, lib, r.pcWhere, r.pcFunc);
		usable(lib, r.pcFunc);
		if (!startsWith(lib, "/"))
			r.pcWhere = lib.empty() ? "没有映射" : lib, r.pcFunc.clear();
	}
	if (findReg(r, {"arm_lr", "lr", "x30"}, v))
	{
		res.resolve(v, true, lib, r.lrWhere, r.lrFunc);
		usable(lib, r.lrFunc);
		if (!startsWith(lib, "/"))
			r.lrWhere = "不是代码地址", r.lrFunc.clear();
	}
	// 没有 gdb 调用栈、看门狗也没有扫描（只有 SIGABRT 才扫描）时，自己扫描 Stack Data：
	// 值落在可执行映射里、并能解析到函数的当作返回地址（启发式）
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
				continue; // 有符号表但解析不到函数：多半是数据，不是返回地址
			// 可执行映射里还有 .rodata：落在最后一个函数（_fini）之后或离函数入口很远的是数据
			string bn = bareName(a.func);
			if (bn == "_fini" || bn == "_init" || foff > 0x8000)
				continue;
			a.off = (w.second & ~1ULL) - m->start + m->pgoff;
			a.mark = hex(w.first); // 栈上的位置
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

// si_code 的含义（SSWatchdog 写出的文字说明不可靠，见 parseLog）
string signalCodeText(int signo, int code)
{
	switch (code)
	{
	case 0: return "SI_USER：由 kill() 发送（其他进程或本进程）";
	case 0x80: return "SI_KERNEL：由内核发送";
	case -1: return "SI_QUEUE：由 sigqueue() 发送";
	case -2: return "SI_TIMER：POSIX 定时器到期";
	case -3: return "SI_MESGQ：消息队列";
	case -4: return "SI_ASYNCIO：异步 IO 完成";
	case -6: return "SI_TKILL：由 tkill()/tgkill() 发送（本进程的 raise()、abort()、pthread_kill()，或其他进程）";
	default: break;
	}
	static const map<int, vector<const char*>> codes = {
		{11, {"SEGV_MAPERR：地址没有映射", "SEGV_ACCERR：地址有映射但没有访问权限"}},
		{7, {"BUS_ADRALN：地址未对齐", "BUS_ADRERR：物理地址不存在", "BUS_OBJERR：对象相关的硬件错误（如映射的文件被截断）"}},
		{8, {"FPE_INTDIV：整数除以零", "FPE_INTOVF：整数溢出", "FPE_FLTDIV：浮点除以零", "FPE_FLTOVF：浮点上溢",
			 "FPE_FLTUND：浮点下溢", "FPE_FLTRES：浮点结果不精确", "FPE_FLTINV：无效的浮点运算", "FPE_FLTSUB：下标越界"}},
		{4, {"ILL_ILLOPC：非法操作码", "ILL_ILLOPN：非法操作数", "ILL_ILLADR：非法寻址方式", "ILL_ILLTRP：非法陷阱",
			 "ILL_PRVOPC：特权操作码", "ILL_PRVREG：特权寄存器", "ILL_COPROC：协处理器错误", "ILL_BADSTK：内部栈错误"}},
		{5, {"TRAP_BRKPT：断点", "TRAP_TRACE：单步跟踪"}},
	};
	auto it = codes.find(signo);
	if (it != codes.end() && code >= 1 && code <= (int)it->second.size())
		return it->second[code - 1];
	return "si_code " + to_string(code);
}

// fault_address 落在哪里：Map Data 中的映射、主线程栈 [stack] 下方、线程栈保护页（---p 匿名映射）。
// ARM：trap_no 0xe 是数据/指令中止，error_code 是 FSR，bit 11（WnR）为 1 表示写
// si_code 的简称（"SI_TKILL：..." -> "SI_TKILL"）
string codeName(const string& text)
{
	size_t p = text.find("：");
	return p == string::npos ? text : text.substr(0, p);
}

string faultAnalysis(const Record& r, uint64_t fa, string& cat)
{
	uint64_t pc = 0, trap = 0, err = 0;
	bool havePc = findReg(r, {"arm_pc", "pc"}, pc);
	bool haveTrap = findReg(r, {"trap_no"}, trap) && findReg(r, {"error_code"}, err);
	string access = "访问";
	if (havePc && (pc & ~1ULL) == (fa & ~1ULL))
		access = "执行";
	else if (haveTrap && trap == 0xe)
		access = (err & 0x800) ? "写" : "读";

	const MapEnt* m = nullptr;
	for (const auto& e : r.maps)
		if (fa >= e.start && fa < e.end)
			m = &e;
	string where;
	if (fa < 0x1000)
	{
		cat = "null";
		where = "空指针附近（地址 < 0x1000，没有映射）";
	}
	else if (!m)
	{
		// 主线程栈：[stack] 下方紧挨着的未映射区
		const MapEnt* stack = nullptr;
		for (const auto& e : r.maps)
			if (e.path == "[stack]")
				stack = &e;
		if (stack && fa < stack->start && stack->start - fa <= 1024 * 1024)
		{
			cat = "stack";
			where = "主线程栈 [stack]（" + hex(stack->start) + " 起）下方 " + to_string((stack->start - fa) / 1024) +
					" KB，没有映射：栈用完了";
		}
		else
		{
			cat = "unmapped";
			where = "没有任何映射（野指针、已释放后被 munmap 的内存，或越界很远）";
		}
	}
	else if (m->perms.compare(0, 3, "---") == 0 && (m->path.empty()))
	{
		cat = "guard";
		where = "线程栈的保护页（" + hex(m->start) + "-" + hex(m->end) + "，---p）：线程栈用完了";
	}
	else
	{
		string name = m->path.empty() ? "匿名映射" : m->path;
		where = name + "（" + m->perms + "，" + hex(m->start) + "-" + hex(m->end) + "）";
		if (access == "写" && m->perms.size() > 1 && m->perms[1] != 'w')
		{
			cat = "rowrite";
			where += "，该映射只读：写只读内存（字符串常量、const 数据或代码段）";
		}
		else if (access == "执行" && m->perms.size() > 2 && m->perms[2] != 'x')
		{
			cat = "noexec";
			where += "，该映射不可执行：跳到了数据区";
		}
		else
			cat = "mapped";
	}
	return access + "地址 " + hex(fa) + "：" + where;
}

// 原因判断和出错位置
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
	// 没有 gdb 调用栈时，用栈扫描（看门狗的或 Stack Data 的）找到的函数判断原因（启发式）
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

	// 出错位置：崩溃栈中第一个业务代码帧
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
			// 静态函数（板子上没有它的符号，符号表又不可用）：用调用它的函数说明位置
			for (size_t i = locIdx + 1; i < r.bt.size(); i++)
				if (frameName(r.bt[i]) != "?" && !r.bt[i].signalMark)
				{
					r.location = bareName(frameName(r.bt[i])) + " 调用的函数";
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
		// 没有 gdb 调用栈（gdb 没能运行）：依次用 pc、lr 所在的业务代码，看门狗栈扫描标出的
		// throw/abort site（只有 SIGABRT 才扫描），再是从 Stack Data 自己扫描到的地址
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
			r.locWhere = r.pcWhere + "，由 pc 定位";
		}
		else if (!r.lrWhere.empty() && startsWith(lrLib, "/") && !systemLib(lrLib))
		{
			r.location = r.lrFunc.empty() ? "?" : pretty(bareName(r.lrFunc), 100);
			r.locWhere = r.lrWhere + "，由 lr 定位，pc 在系统库" + (r.pcFunc.empty() ? string() : " " + bareName(r.pcFunc)) + " 中";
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
			const char* how = "看门狗栈扫描，启发式";
			if (!hit)
			{
				how = "栈数据扫描，启发式";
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
				r.locWhere = baseName(hit->lib) + "+" + hex(hit->off) + "，" + how;
			}
		}
	}
	if (r.bt.size() <= r.crashFrom)
	{
		// 栈扫描中 glibc 检查函数（__sprintf_chk、__assert_fail……）外面的第一个业务函数就是调用它的地方，
		// 比“第一个业务代码地址”可靠（栈上残留的旧返回地址多在更靠近 SP 的位置）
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
					r.locWhere = baseName(heur[j].lib) + "+" + hex(heur[j].off) + "，栈扫描中 " + bn + " 的调用者（启发式）";
					break;
				}
		}
	}
	string at = r.location.empty() || r.location == "?" ? "" : "（" + bareName(r.location) + "）";

	string chk;
	for (const auto& n : names)
		if (startsWith(n, "__") && endsWith(n, "_chk") && n != "__chk_fail" && n != "__stack_chk_fail")
		{
			chk = n.substr(2, n.size() - 6);
			break;
		}

	if (!r.cxxException.empty())
	{
		r.kind = "未捕获的 C++ 异常";
		r.reason = "未捕获的 C++ 异常 " + r.cxxException + "，std::terminate() 调用 abort() 结束进程";
		r.advice = "在出错位置" + at + "或其调用者中捕获该异常，或检查抛出它的条件（如 std::out_of_range、std::bad_alloc）";
	}
	else if (has("__stack_chk_fail"))
	{
		r.kind = "栈溢出保护";
		r.reason = "栈保护检测到函数返回前栈上数据被改写（stack smashing detected）：栈上数组越界写";
		r.advice = "检查出错位置" + at + "中栈上数组、结构体的写入长度（strcpy/sprintf/memcpy/循环下标）";
	}
	else if (has("__fortify_fail") || has("__chk_fail") || has("__fortify_fail_abort"))
	{
		r.kind = "缓冲区溢出（FORTIFY）";
		string fn = chk.empty() ? "字符串/内存函数" : chk + "()";
		r.reason = "glibc 的 _FORTIFY_SOURCE 检查发现 " + fn + " 要写入的长度超过了目标缓冲区，主动调用 abort()";
		if (chk == "sprintf" || chk == "vsprintf")
			r.reason += "：格式化后的字符串比目标缓冲区长";
		else if (chk == "snprintf" || chk == "vsnprintf")
			r.reason += "：传给 snprintf 的长度参数大于缓冲区的实际大小";
		r.advice = "检查出错位置" + at + "中 " + fn + " 的目标缓冲区大小和写入内容的最大长度；" +
				   (chk == "sprintf" || chk == "vsprintf" || chk == "strcpy" || chk == "strcat"
						? "改用 snprintf/strncpy 等带长度的函数（长度用 sizeof(目标缓冲区)），或加大缓冲区"
						: "确认长度参数不超过 sizeof(目标缓冲区)");
	}
	else if (has("malloc_printerr") || ((has("__libc_message") || r.signo == 6) &&
										(hasSub("_int_free") || hasSub("_int_malloc") || hasSub("_int_realloc") ||
										 has("free") || has("malloc") || has("realloc") || has("cfree"))))
	{
		r.kind = "堆内存损坏";
		r.reason = "glibc 在 malloc/free 中检测到堆内存被破坏（重复释放、越界写或释放后继续使用），主动调用 abort()";
		r.advice = "检查出错位置" + at + "附近的内存释放和缓冲区越界；检测到损坏的地方往往不是破坏它的地方，可在主机上用 "
				   "AddressSanitizer 或 valgrind 复现";
	}
	else if (has("__assert_fail") || has("__assert_fail_base"))
	{
		r.kind = "assert 失败";
		r.reason = "assert 断言失败，调用 abort()";
		r.advice = "查看出错位置" + at + "中的 assert 条件";
	}
	else if (has("std::terminate") || has("__cxa_throw") || hasSub("__verbose_terminate_handler") ||
			 hasSub("__terminate"))
	{
		r.kind = "未捕获的 C++ 异常";
		r.reason = "抛出的 C++ 异常没有被捕获，std::terminate() 调用 abort() 结束进程";
		r.advice = "在出错位置" + at + "或其调用者中捕获异常";
	}
	else if (has("__cxa_pure_virtual"))
	{
		r.kind = "纯虚函数调用";
		r.reason = "调用了纯虚函数：对象已经析构，或在构造/析构函数中调用了虚函数";
		r.advice = "检查出错位置" + at + "使用的对象的生命周期";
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
				r.kind = "空指针访问";
				r.reason = r.faultText + "：空指针（或空指针加一个小偏移，即通过空指针访问结构体成员）";
				r.advice = "检查出错位置" + at + "中使用的指针在什么情况下为 NULL";
			}
			else if (cat == "stack" || cat == "guard")
			{
				r.kind = "栈溢出";
				r.reason = r.faultText + "（无限递归，或栈上的局部数组太大）";
				r.advice = "检查出错位置" + at + "附近的递归调用和大的局部数组；线程栈太小时加大 pthread_attr_setstacksize";
			}
			else if (cat == "rowrite")
			{
				r.kind = "写只读内存";
				r.reason = r.faultText;
				r.advice = "检查出错位置" + at + "是否修改了字符串常量（char* p = \"...\"）或 const 数据";
			}
			else if (cat == "noexec" || (r.faultText.compare(0, 6, "执行") == 0))
			{
				r.kind = "跳转到无效地址";
				r.reason = r.faultText + "：函数指针、虚函数表或栈上的返回地址被破坏";
				r.advice = "检查出错位置" + at + "调用的函数指针或对象是否有效（已析构的对象、野指针），以及栈上缓冲区是否越界";
			}
			else
			{
				r.kind = "无效内存访问";
				r.reason = (r.faultText.empty() ? string("访问无效的内存地址") : r.faultText) +
						   "：野指针、已释放的内存或数组越界";
				r.advice = "检查出错位置" + at + "中使用的指针和下标";
			}
			break;
		case 7:
			r.kind = "总线错误";
			if (r.haveCode && r.siCode == 1)
				r.reason = "总线错误：地址未对齐（" + r.faultText + "）";
			else if (r.haveCode && r.siCode == 3)
				r.reason = "总线错误：访问的映射文件已被截断或底层存储出错（" + r.faultText + "）";
			else
				r.reason = "总线错误：地址未对齐，或访问了已被截断的映射文件" + (r.faultText.empty() ? string() : "（" + r.faultText + "）");
			r.advice = "检查出错位置" + at + "中的指针类型转换（未对齐访问）和 mmap 的文件";
			break;
		case 8:
			r.kind = "算术异常";
			r.reason = "算术异常（SIGFPE）：" + (r.haveCode ? r.codeText : string("整数除以零或溢出"));
			r.advice = "检查出错位置" + at + "中的除法和除数的来源";
			break;
		case 4:
			r.kind = "非法指令";
			r.reason = "执行了非法指令（SIGILL）：函数指针或栈被破坏，跳到了数据区；或程序用了 CPU 不支持的指令";
			r.advice = "检查出错位置" + at + "调用的函数指针和栈上缓冲区";
			break;
		case 6:
			r.kind = "abort()";
			r.reason = "进程调用了 abort()" + (r.location.empty() ? string() : "，调用者 " + bareName(r.location));
			r.advice = "查看出错位置" + at + "为什么调用 abort()";
			break;
		case 14:
			r.kind = "SIGALRM 未处理";
			r.reason = "alarm()/setitimer() 的定时器到期，进程没有处理 SIGALRM，看门狗的信号处理函数把它当成终止信号";
			r.advice = "检查进程中谁调用了 alarm()/setitimer()（或 sleep 的实现），给 SIGALRM 安装处理函数或改用其他定时方式";
			break;
		case 10:
		case 12:
			r.kind = "SIGUSR 未处理";
			r.reason = "收到 " + signalText(r.signo) + "，进程没有处理它" + (r.haveCode ? "（" + codeName(r.codeText) + "）" : string());
			r.advice = "检查谁向该进程发送 " + signalText(r.signo) + "，以及进程是否应该安装处理函数";
			break;
		case 1:
		case 2:
		case 3:
		case 15:
			r.kind = "被终止";
			// SSWatchdog 不记录 kill() 发送的 SIGTERM（si_code 0，正常关机/重启），记录下来的 SIGTERM 来自 tgkill 等
			r.reason = "收到 " + signalText(r.signo) + (r.haveCode ? "（" + codeName(r.codeText) + "）" : string()) +
					   "：由其他进程或本进程发送的终止信号";
			if (r.signo == 15 && r.haveCode && r.siCode != 0)
				r.reason += "；看门狗不记录 kill() 发送的 SIGTERM（正常关机），这一次不是 kill() 发出的";
			if (r.senderPid >= 0)
			{
				string who = (r.sender.empty() || r.sender == "(exited)" ? string("已退出的进程") : r.sender) + "（PID " +
							 to_string(r.senderPid) + "）";
				r.reason += r.senderPid == r.pid ? "；是进程自己发给自己的" : "；发送者是 " + who;
				r.advice = r.senderPid == r.pid ? "查看进程中谁调用了 raise()/kill(getpid())"
												: "查看 " + who + " 为什么停止该进程（看门狗重启无响应的进程、升级、关机）";
			}
			else
				r.advice = "结合系统日志（ServLog）查看这时谁在停止该进程（看门狗重启无响应的进程、升级、关机）";
			break;
		case 31:
			r.kind = "非法系统调用";
			r.reason = "SIGSYS：调用了不存在或被禁止的系统调用";
			r.advice = "检查出错位置" + at + "使用的系统调用";
			break;
		default:
			r.kind = "信号 " + signalText(r.signo);
			r.reason = "收到信号 " + signalText(r.signo) + (r.sigDesc.empty() ? string() : "（" + r.sigDesc + "）");
			r.advice = "查看出错位置" + at;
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

// 进程名：ex_<名字>.txt（看门狗监控的进程退出后，ex_<PID>.txt 被改名为进程名）给出的名字；
// 只有 PID 时（CGI 等不受监控的进程）用 Map Data 中的可执行文件名，再不行用线程名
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
		o << "（PID " << r.pid << "）";
	o << " · " << (r.recorded.empty() ? "时间未知" : r.recorded) << " · " << signalText(r.signo);
	if (r.inWindow)
		o << " · 采集期间";
	o << "\n\n";
	o << "- **原因**：" << r.reason << "\n";
	if (!r.location.empty())
		o << "- **出错位置**：" << r.location << (r.locWhere.empty() ? "" : "（" + r.locWhere + "）") << "\n";
	if (!r.chain.empty() && contains(r.chain, "←"))
		o << "- **调用链**：" << r.chain << "\n";
	o << "- **建议**：" << r.advice << "\n";
	if (isWatchdog(r))
		o << "- **这是看门狗进程 SSWatchdog 自己的记录**：它的信号处理函数记录后在 10 秒内重启系统\n";
	o << "- 线程：" << (r.thread.empty() ? "?" : r.thread);
	if (r.tid >= 0)
		o << "（TID " << r.tid << (r.pid >= 0 && r.tid != r.pid ? "，不是主线程" : "") << "）";
	if (r.ppid >= 0)
		o << "，父进程 " << r.ppid;
	if (!r.firmware.empty())
		o << "，固件 " << r.firmware;
	o << "\n";
	o << "- 信号：" << r.signo << " " << signalName(r.signo);
	if (!r.sigDesc.empty())
		o << "（" << r.sigDesc << "）";
	if (!r.codeText.empty())
		o << "，" << r.codeText;
	else if (!r.codeDesc.empty() && r.codeDesc != "Unknown signal and code")
		o << "，" << r.codeDesc;
	if (r.siErrno)
		o << "，si_errno " << r.siErrno;
	if (r.senderPid >= 0)
		o << "，发送者 " << (r.sender.empty() ? "?" : r.sender) << "（PID " << r.senderPid
		  << (r.senderUid >= 0 ? "，UID " + to_string(r.senderUid) : string()) << "）";
	o << "\n";
	if (!r.faultText.empty())
		o << "- 出错地址：" << r.faultText << "\n";
	bool f1, f2;
	string pc = regValue(r, {"arm_pc", "pc"}, f1), lr = regValue(r, {"arm_lr", "lr", "x30"}, f2);
	auto regText = [](const string& v, const string& func, const string& where) {
		string t = v;
		if (!func.empty() || !where.empty())
			t += "（" + (func.empty() ? string("?") : bareName(pretty(func, 80))) + (where.empty() ? "" : "，" + where) + "）";
		return t;
	};
	if (f1 || f2)
	{
		o << "- 寄存器：";
		if (f1)
			o << "pc " << regText(pc, r.pcFunc, r.pcWhere);
		if (f2)
			o << (f1 ? "；" : "") << "lr " << regText(lr, r.lrFunc, r.lrWhere);
		o << "\n";
	}
	if (!r.source.empty())
		o << "- 来源：" << r.source << "\n";
	if (!r.mismatchLibs.empty())
	{
		o << "- **符号表版本不符**：";
		size_t n = 0;
		for (const auto& l : r.mismatchLibs)
			o << (n++ ? "、" : "") << baseName(l);
		o << " 的符号表解析结果与 gdb 在板子上解析的函数名不一致，不是同一次编译，这些库只显示 gdb 的结果，"
			 "?? 无法解析；上传固件 "
		  << (r.firmware.empty() ? "" : r.firmware + " ") << "编译时导出的符号表后重新处理\n";
	}
	o << "\n";

	if (!r.bt.empty())
	{
		if (r.crashFrom > 0)
			o << "调用栈（gdb；#0–#" << r.crashFrom - 1
			  << " 是看门狗记录异常的信号处理函数，已省略；gdb 显示为 ?? 或与之不同、由符号表解析出的函数名标 *）：\n\n";
		else
			o << "调用栈（gdb；gdb 显示为 ?? 或与之不同、由符号表解析出的函数名标 *）：\n\n";
		o << "| # | 函数 | 位置（库 + 文件偏移） | 说明 |\n| --- | --- | --- | --- |\n";
		for (size_t i = r.crashFrom; i < r.bt.size(); i++)
		{
			const Frame& f = r.bt[i];
			string note;
			string name = frameName(f);
			if (f.symfsName && bareName(f.func) != bareName(f.gdbFunc))
				name += " *";
			if (!r.locWhere.empty() && f.where == r.locWhere)
				note = "出错位置";
			else if (!f.lib.empty() && systemLib(f.lib))
				note = "系统库";
			if (f.symMismatch)
				note += string(note.empty() ? "" : "；") + "符号表版本不符";
			else if (f.symfsName && !r.mismatchLibs.empty() && !r.verifiedLibs.count(f.lib))
				note += string(note.empty() ? "" : "；") + "函数名未能核对";
			string where = f.where.empty() ? (f.lib.empty() ? "" : baseName(f.lib)) : f.where;
			o << "| " << f.idx << " | " << cell(name) << " | " << cell(where) << " | " << note << " |\n";
		}
		o << "\n";
	}
	else if (r.gdbFailed)
		o << "没有 gdb 调用栈（看门狗无法启动 gdb），出错位置由寄存器和栈数据推断。\n\n";
	else if (r.hasBacktrace)
		o << "没有 gdb 调用栈（gdb 没能在板子上运行，或附加进程失败），出错位置由寄存器和栈数据推断。\n\n";
	else
		o << "记录中没有 Backtrace 小节（看门狗没能启动 gdb），出错位置由寄存器和栈数据推断。\n\n";
	// 栈扫描：没有 gdb 调用栈或调用栈太短时才有参考价值
	size_t crashFrames = r.bt.size() > r.crashFrom ? r.bt.size() - r.crashFrom : 0;
	if (!r.hostScan.empty())
	{
		o << "Stack Data 中指向代码的值（从 SP 往上，启发式：可能混有已返回函数留下的旧数据；没有 gdb 的函数名可与符号表核对，"
			 "符号表须与固件同一次编译）：\n\n";
		o << "| # | 函数 | 位置（库 + 文件偏移） | 栈上的地址 |\n| --- | --- | --- | --- |\n";
		for (size_t i = 0; i < r.hostScan.size() && i < maxScan; i++)
		{
			const auto& a = r.hostScan[i];
			o << "| " << i << " | " << cell(a.func.empty() ? "?" : pretty(a.func, 90)) << " | "
			  << cell(baseName(a.lib) + "+" + hex(a.off)) << " | " << a.mark << " |\n";
		}
		o << "\n";
	}
	else if (crashFrames < 3 && r.scan.empty() && r.haveStack && r.stackWords.empty())
		o << "没有栈数据：旧版看门狗只转储主线程的 [stack]，崩溃发生在其他线程时这里是空的。\n\n";
	if (!r.scan.empty() && crashFrames < 3)
	{
		o << "栈上找到的返回地址（启发式扫描，可能混有已返回函数留下的旧数据，仅供参考）：\n\n";
		o << "| # | 函数 | 位置（库 + 文件偏移） | 说明 |\n| --- | --- | --- | --- |\n";
		for (size_t i = 0; i < r.scan.size() && i < maxScan; i++)
		{
			const auto& a = r.scan[i];
			o << "| " << i << " | " << cell(a.func.empty() ? "?" : pretty(a.func, 90)) << " | "
			  << cell(baseName(a.lib) + "+" + hex(a.off)) << " | " << cell(a.mark) << " |\n";
		}
		o << "\n";
	}
	else if (!r.scan.empty())
		o << "（记录中另有 " << r.scan.size() << " 个栈扫描得到的返回地址，是启发式结果，gdb 调用栈完整时不再列出）\n\n";

	// 其他线程（gdb thread apply all backtrace）：崩溃时各线程停在哪里，用于判断是否与其他线程有关
	if (r.threads.size() > 1)
	{
		o << "其他线程（" << r.threads.size() - 1 << " 个，崩溃时停在哪里）：\n\n";
		o << "| LWP | 线程 | 最内层 | 第一个业务函数 |\n| --- | --- | --- | --- |\n";
		size_t n = 0;
		for (size_t i = 0; i < r.threads.size(); i++)
		{
			if ((int)i == r.crashThread)
				continue;
			if (++n > 40)
			{
				o << "| … | 另有 " << r.threads.size() - 1 - 40 << " 个线程 | | |\n";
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
		cerr << "无法打开异常日志: " << opt.exceptLog << "\n";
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
		// 空目录（perf-web 没有上传符号表时传的）等于没有符号表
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

	// 新的在前
	vector<Record*> order;
	for (auto& r : recs)
		order.push_back(&r);
	stable_sort(order.begin(), order.end(), [](const Record* a, const Record* b) {
		if (a->when != b->when)
			return a->when > b->when;
		return a->no > b->no;
	});

	ostream& o = cout;
	o << "# 异常报告\n\n";
	o << "| 项目 | 内容 |\n| --- | --- |\n";
	o << "| 文件 | " << cell(baseName(opt.exceptLog)) << "（" << (fsize + 1023) / 1024 << " KB），控制器的 "
	  << "/data/System/SysLogs/ExceptLog.txt 及尚未合并的 ex_*.txt |\n";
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
	o << "| 异常记录 | " << recs.size() << " 条";
	if (!recs.empty())
		o << "，" << procs.size() << " 个进程";
	if (first)
		o << "，" << fmtTime(first) << (last != first ? " ～ " + fmtTime(last) : string());
	o << " |\n";
	if (since)
	{
		o << "| 采集期间 | " << fmtTime(since) << (until ? " ～ " + fmtTime(until) : string()) << "：";
		o << (inWin ? to_string(inWin) + " 条异常（结论表中标 ★）" : string("没有异常")) << " |\n";
	}
	if (!fws.empty())
	{
		string s;
		for (const auto& f : fws)
			s += (s.empty() ? "" : "、") + f;
		o << "| 固件版本 | " << cell(s) << " |\n";
	}
	o << "| 符号表 | ";
	if (haveSyms && !mismatch.empty())
	{
		o << "**与固件版本不符**：";
		size_t n = 0;
		for (const auto& l : mismatch)
			o << (n++ ? "、" : "") << cell(baseName(l));
		o << " 的符号表解析结果与 gdb 在板子上解析的函数名不一致，这些库只用 gdb 的结果（静态函数显示为 ?）。"
			 "请上传与上面的固件同一次编译导出的符号表后重新处理";
	}
	else if (haveSyms)
		o << "已使用（gdb 显示为 ?? 的函数由符号表解析，并已与 gdb 解析出的函数名核对一致）";
	else
		o << "未上传：只有 gdb 在板子上解析出的导出函数名，静态函数显示为 ?";
	o << " |\n\n";

	if (recs.empty())
	{
		o << "没有异常记录。\n";
		return 0;
	}

	o << "## 一、结论\n\n";
	o << "| # | 时间 | 进程 | 信号 | 原因 | 出错位置 |\n| --- | --- | --- | --- | --- | --- |\n";
	int seq = 0;
	map<const Record*, int> seqOf;
	for (const Record* r : order)
	{
		seqOf[r] = ++seq;
		string loc = r->location.empty() ? "?" : bareName(r->location);
		if (!r->locWhere.empty())
			loc += "（" + r->locWhere + "）";
		o << "| " << seq << " | " << (r->inWindow ? "★ " : "") << cell(r->recorded) << " | " << cell(procText(*r)) << " | "
		  << signalText(r->signo) << " | " << cell(r->kind) << " | " << cell(loc) << " |\n";
	}
	o << "\n";

	int sec = 2;
	if (recs.size() > 1)
	{
		// 相同进程、原因和位置的异常合并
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
		o << "## 二、相同异常汇总\n\n";
		o << "进程、原因和出错位置都相同的异常合并为一行，按次数排序。\n\n";
		o << "| 进程 | 原因 | 出错位置 | 次数 | 最近一次 |\n| --- | --- | --- | --- | --- |\n";
		for (const auto& g : gv)
			o << "| " << cell(g.proc) << " | " << cell(g.kind) << " | " << cell(g.loc) << " | " << g.count << " | "
			  << fmtTime(g.last) << "（#" << g.lastSeq << "） |\n";
		o << "\n";
		sec = 3;
	}

	const char* secName[] = {"", "一", "二", "三"};
	o << "## " << secName[sec] << "、异常详情\n\n";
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
		o << "另有 " << skipped << " 条较早的异常未列出详情（--except-max 调整），见上面的结论表。\n\n";

	if (haveSyms && !unreadable.empty())
	{
		o << "符号表中找不到以下文件，其中的函数无法解析：";
		size_t n = 0;
		for (const auto& u : unreadable)
		{
			if (n++ >= 10)
			{
				o << " 等 " << unreadable.size() << " 个";
				break;
			}
			o << (n > 1 ? "、" : "") << u;
		}
		o << "\n";
	}
	return 0;
}

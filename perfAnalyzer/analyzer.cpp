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

// 分析结果汇总的“主要位置”：占比最大的业务函数；占比最大的线程（两者分别统计，不一定是同一组样本）。
// 回溯中断时调用者是“（调用者未知…）”这样的占位名，只写线程
static string whereOf(const string& caller, const string& thread)
{
	bool known = !caller.empty() && !startsWith(caller, "（");
	string t = thread.empty() ? "" : "线程 " + thread;
	if (!known)
		return t;
	return pretty(caller, 60) + (t.empty() ? "" : "；" + t);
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
		// 系统调用判断：
		//   1. 栈中有系统调用入口函数（el0_svc、vector_swi、sys_xxx 等）
		//   2. 否则，从用户态进入内核、且内核部分不是中断/缺页等异常路径，也视为系统调用
		//      （32 位 ARM 内核的调用栈里通常看不到入口函数）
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
			string wrapper = "[未知]";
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

// 线程入口包装函数：在至少 3 个线程中，作为最底层业务函数出现在该线程 25% 以上的样本里
void Analyzer::detectEntryFrames()
{
	map<int, map<string, double>> firstApp; // 函数 -> 线程 -> 样本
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
			string caller = "（调用者未知，回溯在库或栈底中断）";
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
	cout << (opt.offcpu ? "# off-CPU 等待分析报告\n\n" : "# perf 采样数据分析报告\n\n");
	if (!opt.platform.empty())
		cout << "- 平台：" << opt.platform << "\n";
	if (!opt.symfs.empty())
		cout << "- 符号目录：" << opt.symfs << "\n";
	cout << "- 输入文件：" << opt.input << "（" << ds.inputFormat << "）\n";
	if (!ds.event.empty())
		cout << "- 采样事件：" << ds.event << "\n";
	if (opt.offcpu)
		cout << "- off-CPU 模式：每个调用栈按线程这次离开 CPU 到再回到 CPU 的时长计权重（微秒），下文的“样本数”“占比”"
				"都指等待时间，不是 CPU 时间；只统计带调用栈的切换（-C N 时每 N 次切换 1 次）。"
				"空闲线程等待事件（select/poll/nanosleep/条件变量）也会占很大比例，重点看锁、IO、缺页等不该等的位置\n";
	if (!opt.comm.empty())
		cout << "- 只分析线程：" << opt.comm << "\n";
	cout << "\n";
}

void Analyzer::printQuality()
{
	cout << "## 一、数据质量检查\n\n";
	vector<string> issues;
	dataIssues.clear();

	if (opt.offcpu)
		; // 权重是微秒，不是样本个数
	else if (W < 300)
	{
		issues.push_back("样本数只有 " + numStr(W) +
						 " 个，统计意义很弱，小于 2% 的项基本可视为噪声。建议提高采样频率（-F "
						 "199）、延长采集时间，并在业务繁忙时采集。");
		dataIssues.push_back("样本数只有 " + numStr(W) + " 个，统计意义很弱：提高采样频率、延长采集时间，并在业务繁忙时采集");
	}
	else if (W < 1000)
	{
		issues.push_back("样本数 " + numStr(W) + " 个，偏少，结论只能作为方向参考，建议采集到几千个样本以上。");
		dataIssues.push_back("样本数 " + numStr(W) + " 个，偏少，结论只能作为方向参考：采集到几千个样本以上");
	}

	if (ds.watchOn && ds.watchNoPid > 0)
	{
		issues.push_back("有 " + numStr((double)ds.watchNoPid) + " 个样本没有进程号（perf script 没有加 -F +pid），无法按 Target Process "
						 "列表过滤，这些样本都计入了。用 gen_flame.sh 生成时会自动加上。");
		dataIssues.push_back("部分样本没有进程号，无法按 Target Process 列表过滤：perf script 加 -F +pid");
	}

	// 未解析帧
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
		os << "采样点只显示库名、没有函数名的比例为 " << pctStr(unresolvedLeaf, W) << "，主要是：";
		vector<pair<string, double>> v(unresolvedBy.begin(), unresolvedBy.end());
		sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
		for (size_t i = 0; i < v.size() && i < 4; i++)
			os << (i ? "、" : "") << v[i].first << "（" << pctStr(v[i].second, W) << "）";
		os << "。只显示库名说明 --symfs 中缺少该文件、文件是 strip 过的，或路径与板子上不一致；"
			  "库内部的 static 函数在 strip 过的库里本来就无法还原。";
		issues.push_back(os.str());
		dataIssues.push_back(pctStr(unresolvedLeaf, W) + " 的采样点没有函数名（主要是 " + v[0].first +
							 "）：在 --symfs 中补齐未 strip、与板子同版本的文件");
	}

	// libc 版本不匹配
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
			list += (list.empty() ? "" : "、") + h;
		issues.push_back("出现了 " + list + " 等通常不可能成为热点的 libc 函数（合计 " + pctStr(suspicious, W) +
						 "），很可能是 symfs 中的 libc 与板子上的版本不一致，函数名被\"对错号\"。"
						 "请直接使用从板子上拷贝的 libc，或核对两者的 Build ID。");
		dataIssues.push_back("疑似 symfs 中的 libc 与板子上的版本不一致（" + pctStr(suspicious, W) +
							 "），函数名可能对错：使用从板子上拷贝的 libc，或核对 Build ID");
	}

	// 栈底异常帧
	if (W > 0 && ds.anomalyStripped / W > 0.3)
		issues.push_back(
			pctStr(ds.anomalyStripped, W) +
			" 的调用栈底部是 [perf-N.map]/[JIT]/[unknown] 帧，"
			"这是帧指针回溯越过栈底、落到可执行匿名内存（如可执行线程栈）造成的，已在分析中去除，不影响上层热点判断。");

	// 回溯断裂：用户态只有一层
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
						 " 的样本用户态只有一层栈帧，调用者丢失。常见原因是采样点位于没有帧指针的库函数中"
						 "（如 libc 的 qsort 回调、memcpy），或程序未用 -marm -mapcs-frame（ARM32）/ "
						 "-fno-omit-frame-pointer 编译。");
	if (W > 0 && shallow / W > 0.25)
		dataIssues.push_back(pctStr(shallow, W) + " 的样本调用栈断裂、调用者丢失：程序用 -fno-omit-frame-pointer"
												 "（ARM32 用 -marm -mapcs-frame）编译");

	// 不合理调用链无法自动判定，给出提示
	// ELF 符号解析情况
	const ElfStats& es = ds.elf;
	if (es.enabled && (es.resolved > 0 || es.failed > 0))
	{
		ostringstream os;
		os << "ELF 符号解析：perf 未能解析的用户态栈帧中，本工具解析成功 " << es.resolved << " 帧、失败 " << es.failed
		   << " 帧（内存映射 " << es.mappings << " 条）。";
		if (es.mapsFixed > 0)
			os << "其中 " << es.mapsFixed << " 帧 perf 不知道所在的库（采集时 perf record 读取目标进程的 maps 超时，"
			   << "没有共享库的映射记录），已按采集开始时保存的 maps.txt 找到所在的库再解析。";
		if (!es.onlyDynsym.empty())
		{
			os << "以下文件只有动态符号表（已被完全 strip），内部函数无法解析，部署时改用 strip --strip-debug "
				  "可保留函数名：";
			for (size_t i = 0; i < es.onlyDynsym.size() && i < 6; i++)
				os << (i ? "、" : "") << es.onlyDynsym[i];
			if (es.onlyDynsym.size() > 6)
				os << " 等 " << es.onlyDynsym.size() << " 个";
			os << "。";
			dataIssues.push_back(to_string(es.onlyDynsym.size()) + " 个文件被完全 strip（如 " + es.onlyDynsym[0] +
								 "），内部函数无法解析：部署时改用 strip --strip-debug");
		}
		if (!es.unreadable.empty())
		{
			os << "以下文件无法打开（路径不存在或 --symfs 设置不对）：";
			for (size_t i = 0; i < es.unreadable.size() && i < 4; i++)
				os << (i ? "、" : "") << es.unreadable[i];
			if (es.unreadable.size() > 4)
				os << " 等 " << es.unreadable.size() << " 个";
			os << "。";
			dataIssues.push_back(to_string(es.unreadable.size()) + " 个文件在符号目录中找不到（如 " + es.unreadable[0] +
								 "）：检查 --symfs 设置");
		}
		issues.push_back(os.str());
	}
	if (es.addrFrames > 0)
		dataIssues.push_back(to_string(es.addrFrames) + " 个栈帧只有地址、没有函数名：用 --resolve-addrs 配合 --symfs 换算");
	if (es.addrFrames > 0)
		issues.push_back(
			"地址模式：" + to_string(es.addrFrames) +
			" 个栈帧以\"文件名+0x链接地址\"显示，同一函数内的不同地址会分开统计。" +
			(opt.addrList.empty()
					? string("可用 --addr-list 导出地址清单，在主机上用 --resolve-addrs 配合 --symfs 换算成函数名。")
					: "地址清单已导出到 " + opt.addrList +
						  "，拷到主机后用 --resolve-addrs 配合 --symfs 换算成函数名。"));
	if (es.enabled && es.mappings == 0 && W > 0 && unresolvedLeaf / W > 0.2)
		dataIssues.push_back("输入中没有内存映射信息，用户态地址无法解析：用 perf script --show-mmap-events 重新生成，"
							 "或用 --maps 指定采集时的 /proc/<PID>/maps");
	if (es.enabled && es.mappings == 0 && W > 0 && unresolvedLeaf / W > 0.2)
		issues.push_back("输入中没有内存映射信息，无法用 ELF 符号表解析用户态地址。请用 perf script --show-mmap-events "
						 "重新生成输入，"
						 "或用 --maps 指定采集时保存的 /proc/<PID>/maps。");

	issues.push_back("工具无法自动判断业务调用链是否合理：如果看到明显不符合业务逻辑的调用关系，"
					 "说明解析用的程序与板子上运行的版本不一致，请用 md5sum 核对后再分析。");

	for (auto& s : issues)
		cout << "- " << s << "\n";
	cout << "\n";
}

double Analyzer::cpuSeconds() const
{
	if (opt.offcpu)
		return -1; // 权重是等待时间，没有 CPU 时间
	if (ds.periodIsNs && ds.periodSum > 0)
		return ds.periodSum / 1e9;
	if (opt.freq > 0)
		return W / opt.freq;
	return -1;
}

void Analyzer::printOverview() const
{
	cout << "## 二、整体概况\n\n";
	cout << "| 指标 | 数值 |\n| --- | --- |\n";
	if (opt.offcpu)
		cout << "| off-CPU 时间（带调用栈的切换） | " << numStr(W / 1e6, 1) << " 秒 |\n";
	else
		cout << "| 样本数 | " << numStr(W) << " |\n";
	double cpuSec = cpuSeconds();
	if (cpuSec >= 0)
		cout << "| CPU 时间 | 约 " << numStr(cpuSec, 2) << " 秒 |\n";
	if (cpuSec >= 0 && opt.duration > 0)
		cout << "| 平均 CPU 占用 | 单核约 " << numStr(100.0 * cpuSec / opt.duration, 1) << "%（采集 "
			 << numStr(opt.duration) << " 秒） |\n";
	if (!kernelArch.empty())
		cout << "| 内核架构（推断） | "
			 << (kernelArch == "arm64"	  ? "64 位 ARM（aarch64）"
					: kernelArch == "arm" ? "32 位 ARM"
										  : "x86_64")
			 << " |\n";
	if (!opt.offcpu) // off-CPU 时采样点都在内核的调度函数里
	{
		cout << "| 采样点在内核中 | " << pctStr(kernelLeafW, W) << " |\n";
		cout << "| 处于系统调用中 | " << pctStr(syscallW, W) << " |\n";
	}
	cout << "| 线程数 | " << threadW.size() << " |\n";
	if (ds.watchOn)
	{
		string names;
		for (auto& n : ds.watchNames)
			names += (names.empty() ? "" : "、") + n;
		cout << "| 统计范围 | 全量采集，只统计 Target Process 列表中的进程（" << names
			 << "）、它们启动的子进程和内核线程；其他进程的 " << numStr(ds.watchSkipped) << " 个"
			 << (opt.offcpu ? "带调用栈的切换" : "样本") << "（占全部的 " << pctStr(ds.watchSkipped, ds.watchSeen)
			 << "）未计入";
		if (ds.watchIdle > 0)
			cout << "；CPU 空闲（swapper，pid 0）的 " << numStr(ds.watchIdle) << " 个"
				 << (opt.offcpu ? "带调用栈的切换" : "样本") << "（" << pctStr(ds.watchIdle, ds.watchSeen) << "）也未计入，"
				 << "下面的比例都是相对于计入部分的";
		cout << " |\n";
	}
	cout << "\n";

	if (cpuSec >= 0 && opt.duration > 0 && cpuSec / opt.duration < 0.2)
		cout << "进程整体 CPU 占用较低，下面的热点是相对比例，优化后对整体 CPU 的绝对收益有限；"
				"如果要排查高负载或卡顿，应在问题出现时采集。\n\n";
	if (cpuSec >= 0 && opt.duration <= 0)
		cout << "提示：加上 --duration <采集秒数> 可以计算平均 CPU 占用。\n\n";

	if (!opt.offcpu && !syscallWrapperW.empty())   // off-CPU：同一张表在“四、等待位置排行”中
	{
		vector<pair<string, double>> v(syscallWrapperW.begin(), syscallWrapperW.end());
		sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
		cout << (opt.offcpu ? "等待按系统调用的用户态函数分布：\n\n| 函数 | 占 off-CPU |\n| --- | --- |\n"
							: "系统调用按用户态函数分布：\n\n| 函数 | 占全部样本 |\n| --- | --- |\n");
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

// 用户态函数名前缀 -> 等待类型；从采样点往调用者方向找，最靠近采样点的 pthread 函数决定类型
// （条件变量被唤醒后重新加互斥锁时，采样点在加锁函数里，算互斥锁等待）
static const char* lockKindOf(const string& fn)
{
	static const pair<const char*, const char*> rules[] = {
		{"__lll_lock_wait", "互斥锁"},			 // 含 __lll_lock_wait_private（libc 内部锁：malloc、stdio 等）
		{"__lll_timedlock_wait", "互斥锁"},
		{"__pthread_mutex_", "互斥锁"},
		{"pthread_mutex_", "互斥锁"},
		{"__GI___pthread_mutex", "互斥锁"},
		{"__pthread_rwlock_", "读写锁"},
		{"pthread_rwlock_", "读写锁"},
		{"__GI___pthread_rwlock", "读写锁"},
		{"__pthread_cond_", "条件变量"},
		{"pthread_cond_", "条件变量"},
		{"__condvar_", "条件变量"},
		{"do_futex_wait", "信号量"},
		{"__new_sem_wait", "信号量"},
		{"sem_wait", "信号量"},
		{"sem_timedwait", "信号量"},
		{"sem_clockwait", "信号量"},
	};
	for (const auto& r : rules)
		if (fn.compare(0, strlen(r.first), r.first) == 0)
			return r.second;
	return nullptr;
}

// 锁的实现函数（找调用点时跳过）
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
		string k = kind != nullptr ? kind : "未识别（用户态栈中没有 pthread 函数）";
		lockKindW[k] += s.w;
		if (kind == nullptr || (string(kind) != "互斥锁" && string(kind) != "读写锁"))
			continue;
		// 调用点：越过所有锁实现函数（以及 pthread_cond_wait 自己）后的两层
		size_t from = at;
		while (from >= 1 && !s.k[from] && isLockImpl(stripVersion(nm(s.f[from]))))
			from--;
		string site;
		for (size_t i = from, n = 0; i >= 1 && n < 2; i--, n++)
			site += (site.empty() ? "" : " ← ") + pretty(nm(s.f[i]), 60);
		if (site.empty())
			site = "（没有调用者帧）";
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
	cout << "### 锁和同步等待\n\n";
	if (futexW <= 0)
	{
		cout << "带调用栈的切换中没有 futex 等待（没有 pthread 锁、条件变量、信号量等待）。\n\n";
		return;
	}
	cout << "内核栈为 futex 等待的时间共 " << numStr(futexW / 1e6, 2) << " 秒（占 off-CPU 时间 " << pctStr(futexW, W)
		 << "），按用户态 pthread 函数区分：\n\n| 类型 | 等待时间（秒） | 占 futex 等待 |\n| --- | --- | --- |\n";
	vector<pair<string, double>> v(lockKindW.begin(), lockKindW.end());
	sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
	for (auto& k : v)
		cout << "| " << k.first << " | " << numStr(k.second / 1e6, 2) << " | " << pctStr(k.second, futexW) << " |\n";
	cout << "\n";
	auto un = lockKindW.find("未识别（用户态栈中没有 pthread 函数）");
	if (un != lockKindW.end() && un->second / futexW > 0.5)
		cout << "大部分 futex 等待认不出类型：采样点所在的 libpthread 没有解析出函数名。互斥锁的等待在 libpthread "
				"的内部函数 __lll_lock_wait 中，只有带 .symtab 的 libpthread 才能认出，请在网页上传 "
				"rootfs_partition_unstripped（或用 --symfs 指定）。\n\n";
	cout << "条件变量、信号量的等待多数是线程空闲等任务，属于正常；互斥锁、读写锁的等待是锁竞争，"
			"等待期间线程有活要干却干不了。\n\n";
	if (lockSites.empty())
	{
		cout << "没有互斥锁、读写锁的等待。\n\n";
		return;
	}
	cout << "互斥锁、读写锁等待按调用点（加锁函数的调用者 ← 再上一层）：\n\n"
			"| 类型 | 调用点 | 等待时间（秒） | 占 off-CPU | 主要线程 |\n| --- | --- | --- | --- | --- |\n";
	for (size_t i = 0; i < lockSites.size() && i < 10; i++)
	{
		const LockSite& ls = lockSites[i];
		vector<pair<string, double>> th(ls.threads.begin(), ls.threads.end());
		sort(th.begin(), th.end(), [](auto& a, auto& b) { return a.second > b.second; });
		string ts;
		for (size_t k = 0; k < th.size() && k < 3; k++)
			ts += (k ? "、" : "") + th[k].first + "（" + numStr(th[k].second / 1e6, 2) + " 秒）";
		if (th.size() > 3)
			ts += " 等 " + to_string(th.size()) + " 个";
		cout << "| " << ls.kind << " | " << ls.site << " | " << numStr(ls.w / 1e6, 2) << " | " << pctStr(ls.w, W)
			 << " | " << ts << " |\n";
	}
	cout << "\n";
}

// ---- off-CPU：等待原因 ----

static const char* const R_LOCK = "互斥锁/读写锁（锁竞争）";
static const char* const R_SYNC = "条件变量/信号量（多为空闲等任务）";
static const char* const R_FUTEX = "futex 等待（用户态函数未识别）";
static const char* const R_PREEMPT = "被抢占后等 CPU";

// 内核函数名前缀 -> 等待原因，按顺序检查，先命中的优先（与 PerfMonitor 瓶颈报告第 2 节一致）
struct KernelWaitRule
{
	const char* reason;
	bool blocking; // 线程有活要干却在等（不是空闲等事件）
	vector<const char*> prefixes;
};
static const vector<KernelWaitRule>& kernelWaitRules()
{
	static const vector<KernelWaitRule> r = {
		{R_PREEMPT, true,
		 {"preempt_schedule", "_cond_resched", "do_work_pending", "slow_work_pending", "__irq_usr", "__irq_svc",
		  "el1_preempt"}},
		{"futex", false, {"futex_wait", "futex_wait_queue_me", "do_futex", "futex_lock_pi"}},
		{"内核锁（mutex/rwsem/semaphore）", true,
		 {"__mutex_lock", "mutex_lock", "rwsem_down", "down_read", "down_write", "__down", "rt_mutex"}},
		{"缺页（从磁盘读入页面）", true,
		 {"do_page_fault", "handle_mm_fault", "filemap_fault", "do_DataAbort", "do_PrefetchAbort", "do_mem_abort"}},
		{"磁盘/文件 IO", true,
		 {"io_schedule", "wait_on_page_bit", "__lock_page", "blk_", "submit_bio", "bit_wait_io", "jbd2", "ubifs",
		  "jffs2", "mmc_", "nfs_", "do_sync", "fsync", "wait_on_buffer"}},
		{"网络收发", false,
		 {"sk_wait_data", "skb_recv", "__skb_wait", "wait_for_more_packets", "sock_", "inet_", "tcp_", "udp_",
		  "unix_", "wait_woken", "sk_stream_wait"}},
		{"select/poll/epoll 等事件", false, {"do_select", "core_sys_select", "do_sys_poll", "ep_poll", "poll_schedule"}},
		{"管道", false, {"pipe_wait", "pipe_read", "pipe_write"}},
		{"POSIX 消息队列", false, {"wq_sleep", "mqueue", "mq_timed"}},
		{"主动 sleep（nanosleep 等）", false, {"do_nanosleep", "hrtimer_nanosleep", "msleep", "usleep"}},
		{"等信号/子进程", false, {"do_wait", "sigsuspend", "sys_pause", "sigtimedwait", "do_sigtimedwait"}},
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
			// futex：按最靠近采样点的 pthread 函数区分
			for (size_t j = s.f.size() - 1; j >= 1; j--)
				if (!s.k[j])
				{
					const char* k = lockKindOf(stripVersion(nm(s.f[j])));
					if (k == nullptr)
						continue;
					bool lock = string(k) == "互斥锁" || string(k) == "读写锁";
					if (blocking)
						*blocking = lock;
					return lock ? R_LOCK : R_SYNC;
				}
			return R_FUTEX;
		}
	// 其他：写出离开 CPU 前最后一个非调度内核函数
	for (size_t i = s.f.size() - 1; i >= 1 && s.k[i]; i--)
	{
		const string& n = nm(s.f[i]);
		if (n == "__schedule" || n == "schedule" || n == "__switch_to" || n == "preempt_schedule_common" ||
			n.compare(0, 16, "schedule_timeout") == 0 || n.compare(0, 17, "schedule_hrtimeout") == 0)
			continue;
		return "其他（" + n + "）";
	}
	return "其他";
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
	cout << "### 等待原因\n\n按内核栈（离开 CPU 的位置）和用户态 pthread 函数分类；“有活在等”的几类是线程想干活却干不了，"
			"其余多为线程空闲等事件，时间长不代表有问题。";
	if (n > 1)
		cout << "采集时每 " << n << " 次切换记录 1 个调用栈：“等待时间”是这些切换的实际时长之和，"
				"“全部切换估算”按 " << n << " 倍还原，与瓶颈报告第 2 节的 off-CPU 秒数相同。";
	cout << "\n\n" << (n > 1 ? "| 原因 | 等待时间（秒） | 全部切换估算（秒） | 占 off-CPU | 有活在等 |\n| --- | --- | --- | --- | --- |\n"
						   : "| 原因 | 等待时间（秒） | 占 off-CPU | 有活在等 |\n| --- | --- | --- | --- |\n");
	for (auto& p : v)
	{
		cout << "| " << p.first << " | " << numStr(p.second / 1e6, 2) << " | ";
		if (n > 1)
			cout << numStr(p.second * n / 1e6, 1) << " | ";
		cout << pctStr(p.second, W) << " | " << (blk[p.first] ? "是" : "") << " |\n";
	}
	cout << "\n";
}

// off-CPU 的线程表：按“有活在等”的时间排序（空闲线程都睡满整个窗口，按全部等待时间排看不出东西）；
// 有 PerfMonitor 的 raw/offcpu.txt 时加上全部切换的精确睡眠/被抢占时间（T 行，tid 的名字取自 snap_end/threads）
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
	map<string, pair<double, double>> exact;   // 线程名 -> 全部切换的睡眠、被抢占微秒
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
				continue;   // 窗口内退出的子进程（sh、cp 等）
			exact[it->second].first += sleepUs;
			exact[it->second].second += preemptUs;
		}
	}
	bool hasExact = !exact.empty();
	// 有活在等的时间太少（例如只有几次被抢占）时不按它排序；单个线程少于 10 ms 记为没有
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
	cout << (!blockW.empty() ? "按“有活在等”（锁竞争、内核锁、IO、缺页、被抢占后等 CPU）的时间排序；"
							 : "“有活在等”（锁竞争、内核锁、IO、缺页、被抢占后等 CPU）合计不到 0.5 秒，下表按全部等待时间排序；")
		 << "空闲线程等事件、定时 sleep 的时间见上面的等待原因表。时间只统计带调用栈的切换"
		 << (hasExact ? "，“全部切换”两列是 PerfMonitor 记录的每次切出/切回的精确时间（同瓶颈报告第 2、4 节）" : "") << "。\n\n";
	cout << "| 线程 | 有活在等（秒） | 全部等待（秒） | 占 off-CPU |"
		 << (hasExact ? " 全部切换：睡眠（秒） | 全部切换：被抢占（秒） |" : "") << " 主要业务函数（累计占全部等待时间） |\n"
		 << "| --- | --- | --- | --- |" << (hasExact ? " --- | --- |" : "") << " --- |\n";
	int shown = 0;
	for (auto& t : v)
	{
		double b = blockW.count(t.first) ? blockW.at(t.first) : 0;
		if ((b <= 0 && t.second / W * 100 < 0.5) || shown >= 20)   // b > 0：有活在等 >= 10 ms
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
	cout << "## 三、线程分布\n\n";
	// 该线程内累计占比最高的几个业务函数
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
			tops += (tops.empty() ? "" : "；") + pretty(nm(p.first), 60) + " " + pctStr(p.second, W);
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
		cout << "| 线程 | 占比 | 主要业务函数（累计占全部样本） |\n| --- | --- | --- |\n";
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
		cout << "线程入口函数（多数线程的栈底都会经过，不是热点，已在线程分布、调用路径和累计耗时中跳过）：";
		int k = 0;
		for (int id : entryIds)
		{
			if (inclW[id] <= 0)
				continue;
			cout << (k++ ? "、" : "") << pretty(nm(id), 60);
		}
		cout << "\n\n";
	}

	// 主要线程的最热调用路径
	cout << (opt.offcpu ? "主要线程等待最多的调用路径（业务函数，从上到下为调用关系；空闲线程等事件的路径也会出现在这里）：\n\n"
						: "主要线程的最热调用路径（业务函数，从上到下为调用关系）：\n\n");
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
	cout << "**" << thread << "**（" << pctStr(threadWeight, W) << "）\n\n";
	if (root.ch.empty())
	{
		cout << "该线程的样本中没有可识别的业务函数（缺少用户态符号，参见数据质量检查）。\n\n";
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
		cout << (opt.offcpu ? "该线程的等待分散，没有占全部等待时间 2% 以上的业务调用路径。\n\n"
							: "该线程的耗时分散，没有占全部样本 2% 以上的业务调用路径。\n\n");
		return;
	}
	cout << "```\n" << lines.str() << "```\n\n";
}

void Analyzer::printTopLists() const
{
	cout << (opt.offcpu ? "## 四、等待位置排行\n\n" : "## 四、热点排行\n\n");
	vector<int> ids(N);
	for (size_t i = 0; i < N; i++)
		ids[i] = (int)i;

	if (opt.offcpu)
	{
		// 采样点都在内核调度函数里，改为统计离开 CPU 时所在的用户态函数（多为系统调用包装函数或 pthread 函数）
		vector<double> leafU(N, 0);
		for (const auto& s : ds.stacks)
		{
			int i = innermostUser(s);
			if (i > 0)
				leafU[s.f[i]] += s.w;
		}
		cout << "### 离开 CPU 时所在的用户态函数\n\n| 排名 | 函数 | 占 off-CPU | 类型 |\n| --- | --- | --- | --- |\n";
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
		cout << "### 自身耗时（采样点直接落在该函数）\n\n| 排名 | 函数 | 占比 | 类型 |\n| --- | --- | --- | --- |\n";
		sort(ids.begin(), ids.end(), [&](int a, int b) { return selfW[a] > selfW[b]; });
		for (int r = 0, i = 0; i < (int)ids.size() && r < opt.top; i++)
		{
			if (selfW[ids[i]] <= 0)
				break;
			cout << "| " << ++r << " | " << pretty(nm(ids[i])) << " | " << pctStr(selfW[ids[i]], W) << " | "
				 << kindOf(ids[i]) << " |\n";
		}
	}
	cout << (opt.offcpu ? "\n### 累计等待（包含其调用的函数，只列业务函数）\n\n| 排名 | 函数 | 占 off-CPU |\n| --- | --- | --- |\n"
						: "\n### 累计耗时（包含其调用的函数，只列业务函数）\n\n| 排名 | 函数 | 占比 |\n| --- | --- | --- |\n");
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
		cout << "| — | 没有可识别的业务函数（缺少用户态符号） | — |\n";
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
		return "内核";
	if (isAddrFrame(n))
		return isLibName(n) ? "地址（系统库）" : "地址（业务）";
	if (isUnresolved(n))
		return "未解析";
	if (isLibName(n))
		return "库/运行时";
	return "业务";
}

void Analyzer::addCallerDetails(Finding& f, const set<string>& targets) const
{
	auto callers = appCallers(targets);
	for (auto& c : callers)
		f.details.push_back("调用者 " + pretty(c.first, 90) + "：" + pctStr(c.second, W));
	auto bt = byThread(targets);
	f.where = whereOf(callers.empty() ? "" : callers[0].first, bt.empty() ? "" : bt[0].first);
	if (!bt.empty())
	{
		string s = "所在线程：";
		for (size_t i = 0; i < bt.size() && i < 4; i++)
			s += (i ? "、" : "") + bt[i].first + " " + pctStr(bt[i].second, W);
		f.details.push_back(s);
	}
}

bool Analyzer::over(double w) const { return W > 0 && 100.0 * w / W >= opt.minPct; }

// ---- off-CPU 规则：只看“有活在等”的等待（锁竞争、内核锁、IO、缺页、被抢占），空闲等待不算问题 ----

static const double OFFCPU_FLAG_US = 500e3; // 带调用栈的切换中某类等待合计 0.5 秒（-C N 时实际约 N 倍）

// 替其他任务做磁盘 IO 的内核线程：文件系统日志、块设备层、工作队列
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
	// 磁盘写入主要是采集工具自己的 perf.data 时，内核 IO 线程的 IO / 内核锁等待不算应用的问题
	bool skipIo = collectorIo() && (reason == "磁盘/文件 IO" || reason.rfind("内核锁", 0) == 0);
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
	f.details.push_back("合计等待 " + numStr(f.weight / 1e6, 2) + " 秒（占 off-CPU " + pctStr(f.weight, W) + "）");
	auto c = top(callers);
	for (size_t i = 0; i < c.size() && i < 5; i++)
		f.details.push_back("业务函数 " + pretty(c[i].first, 90) + "：" + numStr(c[i].second / 1e6, 2) + " 秒");
	auto t = top(th);
	f.where = whereOf(c.empty() ? "" : c[0].first, t.empty() ? "" : t[0].first);
	if (!t.empty())
	{
		string x = "所在线程：";
		for (size_t i = 0; i < t.size() && i < 4; i++)
			x += (i ? "、" : "") + t[i].first + " " + numStr(t[i].second / 1e6, 2) + " 秒";
		f.details.push_back(x);
	}
	return f;
}

void Analyzer::detectOffCpu()
{
	auto flagged = [&](double w) { return w >= OFFCPU_FLAG_US || over(w); };
	// 1. 互斥锁 / 读写锁竞争（按调用点）
	{
		double lw = 0;
		for (auto& ls : lockSites)
			lw += ls.w;
		if (flagged(lw))
		{
			Finding f;
			f.title = "锁竞争：线程等待互斥锁 / 读写锁";
			f.weight = lw;
			for (size_t i = 0; i < lockSites.size() && i < 5; i++)
				f.details.push_back(lockSites[i].kind + " " + lockSites[i].site + "：等待 " +
									numStr(lockSites[i].w / 1e6, 2) + " 秒（" + pctStr(lockSites[i].w, W) + "）");
			f.advice = "等锁期间线程有活干不了。缩短持锁区（耗时操作、IO、日志、跨线程调用移到锁外），"
					   "或把一把大锁拆成多把；结合 CPU 火焰图看持锁的一方在锁内做什么。";
			f.effort = "中";
			f.action = "缩短持锁区（耗时操作、IO、日志移到锁外），或把大锁拆成多把";
			if (!lockSites.empty())
				f.where = lockSites[0].kind + " " + pretty(lockSites[0].site, 60);
			findings.push_back(f);
		}
	}
	// 2. 内核锁
	{
		Finding f = waitFinding("内核锁（mutex/rwsem/semaphore）", "等待内核锁（多个线程同时访问同一文件/设备/内存映射）");
		if (flagged(f.weight))
		{
			f.advice = "内核锁竞争常见于多个线程同时读写同一个文件或设备、频繁 mmap/munmap 或改变堆大小（mmap_sem）。"
					   "看上面的业务函数在做什么系统调用，把并发访问改为由一个线程串行处理，或减少 mmap/munmap。";
			f.effort = "中";
			f.action = "对同一文件/设备的并发访问改由一个线程串行处理，减少 mmap/munmap";
			findings.push_back(f);
		}
	}
	// 3. 磁盘/文件 IO
	{
		Finding f = waitFinding("磁盘/文件 IO", "等待磁盘/文件 IO");
		if (flagged(f.weight))
		{
			f.advice = "线程在等读写 flash/文件系统（含 fsync、日志落盘）。把文件 IO 移到专门的线程，"
					   "合并小块写入、减少 fsync 次数；处理消息或定时任务的线程中不要直接写文件。";
			f.effort = "中";
			f.action = "文件 IO 移到专门的线程，合并小块写入、减少 fsync";
			findings.push_back(f);
		}
	}
	// 4. 缺页
	{
		Finding f = waitFinding("缺页（从磁盘读入页面）", "缺页时等待从 flash 读入页面");
		if (flagged(f.weight))
		{
			f.advice = "访问的代码或文件映射页不在内存中，要从 flash 读入（内存紧张时页面被回收后再次访问也会这样）。"
					   "检查可用内存和页缓存回收情况（瓶颈报告第 6 节），减少大文件 mmap，或在启动时预先访问关键数据。";
			f.effort = "中";
			f.action = "检查可用内存和页缓存回收，减少大文件 mmap 或预先访问关键数据";
			findings.push_back(f);
		}
	}
	// 5. 被抢占后等 CPU
	{
		Finding f = waitFinding(R_PREEMPT, "被抢占后等待 CPU（CPU 竞争）");
		if (flagged(f.weight))
		{
			f.advice = "线程可以运行但 CPU 被别的线程占着。看 CPU 火焰图和瓶颈报告第 4 节是谁在占 CPU；"
					   "对时间敏感的线程可以提高优先级，或降低后台线程的优先级。";
			f.effort = "中";
			f.action = "找出占 CPU 的线程（CPU 火焰图），调整时间敏感线程和后台线程的优先级";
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
			f.title = "频繁调用 gettid 获取线程号";
			f.weight = w;
			addCallerDetails(f, {"gettid", "__gettid"});
			f.advice = "gettid 每次都是一次系统调用。在线程入口获取一次并缓存（局部变量或 "
					   "thread_local），不要在循环、日志或加锁路径中反复调用。";
			f.effort = "很小";
			f.action = "在线程入口获取一次线程号并缓存，不在循环和日志中反复调用";
			findings.push_back(f);
		}
	}
	// 2. 取时间
	{
		set<string> t = {"clock_gettime", "__clock_gettime", "gettimeofday", "__gettimeofday", "time"};
		double w = inclOf(t);
		if (over(w))
		{
			Finding f;
			f.title = "频繁获取系统时间";
			f.weight = w;
			addCallerDetails(f, t);
			double sys = 0;
			for (auto& p : syscallWrapperW)
				if (t.count(stripVersion(p.first)))
					sys += p.second;
			if (sys > 0)
			{
				string why = kernelArch == "arm64" ? "（未走 vDSO 快速路径，64 位内核上的 32 位程序常见）"
							 : kernelArch == "arm"
								 ? "（未走 vDSO 快速路径，32 位 ARM 内核未启用 vDSO 或时钟源不支持时常见）"
								 : "（未走 vDSO 快速路径）";
				f.details.push_back("其中进入内核的部分：" + pctStr(sys, W) + why);
			}
			f.advice = "一个处理周期内只取一次时间并复用；对精度要求不高的地方可以用缓存的时间戳。";
			f.effort = "小";
			f.action = "一个处理周期内只取一次时间并复用";
			findings.push_back(f);
		}
	}
	// 3. 64 位软件除法
	{
		set<string> t = {"__udivmoddi4", "__aeabi_uldivmod", "__aeabi_ldivmod", "__divdi3", "__udivdi3", "__moddi3",
			"__umoddi3", "__divmoddi4"};
		double w = inclOf(t);
		if (over(w))
		{
			Finding f;
			f.title = "64 位整数软件除法（__udivmoddi4 等）";
			f.weight = w;
			addCallerDetails(f, t);
			f.advice = "32 位 ARM 没有 64 位除法指令，int64/uint64 的 / 和 % 由软件实现，开销较大。常见于时间单位换算，"
					   "可在一个周期内只换算一次、改用移位或乘法近似，或直接保持统一的时间单位避免除法。";
			f.effort = "小";
			f.action = "统一时间单位、每周期只换算一次，或改用移位/乘法代替 64 位除法";
			findings.push_back(f);
		}
	}
	// 4. 排序比较函数（qsort 回调等）
	for (int id = 0; id < (int)N; id++)
	{
		const string& n = nm(id);
		string low = toLower(n);
		bool isCmp = (contains(low, "compare") || contains(low, "cmp")) && !startsWith(low, "memcmp") &&
					 !startsWith(low, "strcmp") && !startsWith(low, "strncmp") && !contains(low, "strcasecmp") &&
					 !isLibName(n);
		if (!isCmp || !over(selfW[id]))
			continue;
		// 统计调用者类型：库函数/栈底 -> 回调式排序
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
		// 同线程中 libc 内部未解析函数的样本（排序算法本体）
		double libInternal = 0;
		for (const auto& s : ds.stacks)
			if (nm(s.f[0]) == mainThread && startsWith(nm(s.f.back()), "[libc"))
				libInternal += s.w;
		Finding f;
		f.title = "比较函数 " + pretty(n, 70) + " 被频繁调用（疑似反复排序）";
		f.weight = inclW[id] + libInternal;
		f.details.push_back("比较函数自身：" + pctStr(selfW[id], W));
		if (total > 0)
			f.details.push_back("其中由库函数或断裂栈调用的比例：" + pctStr(viaLib, total).substr(0) +
								"（qsort 等库函数回调的典型特征）");
		if (!mainThread.empty())
		{
			double tw = threadW.count(mainThread) ? threadW.at(mainThread) : 0;
			f.details.push_back("主要在线程 " + mainThread + "（该线程共 " + pctStr(tw, W) +
								"）；同线程 libc 内部函数 " + pctStr(libInternal, W) +
								"，比较函数 + 排序本体约占该线程的 " +
								(tw > 0 ? pctStr(selfW[id] + libInternal, tw) : string("?")));
		}
		f.advice = "如果每个周期都对整个列表调用 qsort/std::sort，改用最小堆（std::priority_queue）或有序插入，"
				   "只处理新增和到期的元素；同时检查比较函数本身是否有不必要的开销。";
		f.effort = "中";
		f.action = "用最小堆或有序插入代替每个周期对整个列表排序";
		f.where = whereOf(n, mainThread);
		findings.push_back(f);
	}
	// 5. 字符串为键的 map/unordered_map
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
			f.title = "以字符串为键的 std::map 查找和字符串操作";
			f.weight = w + strW;
			f.details.push_back("红黑树/哈希表（字符串键）相关：" + pctStr(w, W));
			f.details.push_back("字符串比较/长度/构造/赋值（memcmp、strlen、std::string 等）自身：" + pctStr(strW, W));
			for (auto& c : appCallers(rbNames))
			{
				f.details.push_back("查找发起者 " + pretty(c.first, 90) + "：" + pctStr(c.second, W));
				if (f.where.empty())
					f.where = whereOf(c.first, "");
			}
			f.advice =
				"热点路径上按名字字符串查找属性/配置。可在初始化时把名字解析成索引、枚举或指针缓存，周期内直接访问；"
				"避免为查找临时构造 std::string（可用 std::string_view 或透明比较器 std::less<>）。";
			f.effort = "中";
			f.action = "初始化时把名字解析成索引/指针并缓存，周期内直接访问";
			findings.push_back(f);
		}
	}
	// 6. select/poll/epoll/nanosleep 轮询
	{
		set<string> t = {"select", "__select", "pselect", "poll", "__poll", "ppoll", "epoll_wait", "epoll_pwait",
			"nanosleep", "__nanosleep", "clock_nanosleep", "usleep", "sleep"};
		double w = inclOf(t);
		if (over(w))
		{
			Finding f;
			f.title = "select/poll/sleep 等待类调用占用 CPU（疑似短超时轮询）";
			f.weight = w;
			for (auto& bt : byThread(t))
			{
				double tw = threadW.count(bt.first) ? threadW.at(bt.first) : 0;
				if (bt.second / W * 100 < opt.minPct)
					continue;
				f.details.push_back("线程 " + bt.first + "：" + pctStr(bt.second, W) + "（占该线程 " +
									(tw > 0 ? pctStr(bt.second, tw) : string("?")) + "）");
				if (f.where.empty())
					f.where = "线程 " + bt.first;
			}
			int dsId = ds.names.find("do_select");
			if (dsId >= 0 && selfW[dsId] > 0)
				f.details.push_back("内核 do_select 自身：" + pctStr(selfW[dsId], W));
			f.advice = "阻塞等待本身不耗 CPU，占比明显说明线程被频繁唤醒。检查 select/poll 的超时参数是否过短、"
					   "是否在循环中配合 sleep 轮询，尽量改为较长超时或纯事件驱动。";
			f.effort = "小";
			f.action = "加长 select/poll 超时，或改为纯事件驱动，避免短超时轮询";
			findings.push_back(f);
		}
	}
	// 7. 内存分配
	{
		set<string> t = {"malloc", "free", "cfree", "realloc", "calloc", "_int_malloc", "_int_free", "_int_realloc",
			"_int_memalign", "malloc_consolidate", "operator new(unsigned int)", "operator new(unsigned long)",
			"operator delete(void*)", "operator new", "operator delete", "memalign"};
		double w = inclOf(t);
		if (over(w * 0.5) && over(w))
		{
			Finding f;
			f.title = "内存分配/释放较频繁";
			f.weight = w;
			addCallerDetails(f, t);
			f.advice =
				"检查热点循环中的临时对象、std::string/std::vector 拷贝和 Json 对象构造；可通过 reserve、对象复用、"
				"传引用或 move 减少分配。";
			f.effort = "中";
			f.action = "减少热点路径中的临时对象和拷贝（reserve、对象复用、传引用、move）";
			findings.push_back(f);
		}
	}
	// 8. 锁/同步
	{
		set<string> t = {"sem_wait", "sem_trywait", "sem_timedwait", "sem_post", "pthread_mutex_lock",
			"pthread_mutex_unlock", "__pthread_mutex_lock", "__pthread_mutex_unlock_usercnt", "pthread_cond_wait",
			"pthread_cond_timedwait", "__lll_lock_wait", "PosixSemTake", "PosixSemGive"};
		double w = inclOf(t);
		if (over(w))
		{
			Finding f;
			f.title = "锁和信号量操作";
			f.weight = w;
			addCallerDetails(f, t);
			f.advice = "sem_trywait "
					   "等非阻塞操作如果在循环中反复尝试，相当于忙等。检查是否存在轮询式加锁，以及锁的粒度和持有时间。";
			f.effort = "中";
			f.action = "去掉循环中的 trylock 式忙等，缩小锁粒度和持有时间";
			findings.push_back(f);
		}
	}
	// 9. JSON 解析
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
			f.title = "JSON 解析";
			f.weight = w;
			addCallerDetails(f, t);
			f.advice = "检查是否在周期性路径中重复解析相同的 JSON 字符串，可解析一次后缓存结果。";
			f.effort = "中";
			f.action = "相同的 JSON 只解析一次并缓存结果";
			findings.push_back(f);
		}
	}
	// 10. 系统调用整体占比
	if (W > 0 && syscallW / W > 0.2)
	{
		Finding f;
		f.title = "系统调用整体占比偏高";
		f.weight = syscallW;
		vector<pair<string, double>> v(syscallWrapperW.begin(), syscallWrapperW.end());
		sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
		for (size_t i = 0; i < v.size() && i < 5; i++)
			f.details.push_back(pretty(v[i].first) + "：" + pctStr(v[i].second, W));
		f.advice =
			"进入内核本身有固定开销，处理掉上面占比最高的几类调用（gettid、轮询、取时间）后，这个比例会明显下降。";
		f.effort = "—";
		f.action = "处理上面占比最高的几类调用（gettid、轮询、取时间）后会随之下降";
		findings.push_back(f);
	}

	sort(findings.begin(), findings.end(),
		[](const Finding& a, const Finding& b)
		{
			// "系统调用整体占比"是汇总项，放到最后
			bool as = startsWith(a.title, "系统调用整体"), bs = startsWith(b.title, "系统调用整体");
			if (as != bs)
				return bs;
			return a.weight > b.weight;
		});
}

void Analyzer::printFindings() const
{
	cout << "## 五、规则检测结果\n\n";
	if (opt.offcpu && opt.collectorKb > 0 && opt.diskWriteKb > 0)
	{
		cout << "采集窗口内写入最多的磁盘共写入 " << numStr(opt.diskWriteKb / 1024, 1) << " MB，其中约 "
			 << numStr(opt.collectorKb / 1024, 1) << " MB（" << pctStr(min(opt.collectorKb, opt.diskWriteKb), opt.diskWriteKb)
			 << "）是采集工具自己写的 perf.data";
		if (collectorIo())
			cout << "；jbd2、kworker 等内核 IO 线程的磁盘/文件 IO 和内核锁等待（带调用栈的切换中 "
				 << numStr(collSkippedW / 1e6, 2) << " 秒）主要由它造成，不计入规则检测";
		cout << "。\n\n";
	}
	if (findings.empty())
	{
		if (opt.offcpu)
			cout << "没有发现锁竞争、内核锁、IO、缺页、等 CPU 这类“有活在等”的等待（阈值：带调用栈的切换中合计 "
				 << numStr(OFFCPU_FLAG_US / 1e6, 1) << " 秒或 " << opt.minPct << "%）。\n\n";
		else
			cout << "没有命中任何规则（阈值 " << opt.minPct << "%）。\n\n";
		return;
	}
	int i = 0;
	for (const auto& f : findings)
	{
		cout << "### " << ++i << ". " << f.title << "（约 " << pctStr(f.weight, W) << "）\n\n";
		for (const auto& d : f.details)
			cout << "- " << d << "\n";
		cout << "\n建议：" << f.advice << "\n\n";
	}
	// 优化优先级在“六、分析结果汇总”的问题表中
}

vector<const Finding*> Analyzer::prioritized() const
{
	// 按"占比 / 难度"排序：难度越小越优先；难度为"—"的是汇总类规则，不算可以落实到代码的问题
	auto cost = [](const string& e) { return e == "很小" ? 1.0 : e == "小" ? 1.5 : e == "中" ? 2.5 : 4.0; };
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
	cout << "## 七、说明\n\n";
	if (opt.offcpu)
	{
		cout << "- 占比均相对于全部 off-CPU 时间（带调用栈的切换）；空闲线程等事件、定时 sleep 占大头是正常的。\n";
		cout << "- off-CPU 只反映线程离开 CPU 的时间，线程占用 CPU 的时间看 CPU 火焰图和热点报告。\n";
		cout << "- 只有带调用栈的切换计入（-C N 时每 N 次切换 1 次），等待时间是这些切换的实际时长之和，"
				"不是全部切换的总和；等待原因表的“全部切换估算”按 N 倍还原，线程表的“全部切换”两列是精确值"
				"（需要 PerfMonitor 结果中的 raw/offcpu.txt）。\n";
	}
	else
	{
		cout << "- 占比均相对于全部样本；不同规则之间可能有重叠（例如 gettid 同时计入系统调用整体占比）。\n";
		cout << "- CPU 火焰图只反映占用 CPU 的时间，线程阻塞、等待锁、等待 IO 的时间不会出现在这里。\n";
	}
	if (ds.inputFormat == "折叠栈")
		cout << "- 折叠栈输入中内核函数是按名字启发式识别的；使用 perf script "
				"输出作为输入可以得到准确的内核/用户态区分。\n";
	cout << "\n";
}

// 分析结果汇总（第六节，在说明之前）：把前面各节中需要解决与优化的问题集中列出，空闲等待、说明性内容不列
void Analyzer::printSummary() const
{
	cout << "## 六、分析结果汇总\n\n";
	vector<const Finding*> todo = prioritized();
	vector<const Finding*> refs; // 汇总类规则，只作参考
	for (auto& f : findings)
		if (f.effort == "—")
			refs.push_back(&f);

	// 影响：CPU 热点为样本占比；off-CPU 为等待时间和占比（-C N 时加上全部切换估算）
	auto impact = [&](const Finding& f)
	{
		if (!opt.offcpu)
			return pctStr(f.weight, W);
		string x = numStr(f.weight / 1e6, 2) + " 秒（" + pctStr(f.weight, W) + "）";
		if (opt.switchPeriod > 1)
			x += "，全部切换约 " + numStr(f.weight * opt.switchPeriod / 1e6, 1) + " 秒";
		return x;
	};
	auto cell = [](string t)
	{
		// 表格单元格中的 | 会被当作分隔符
		for (size_t p = 0; (p = t.find('|', p)) != string::npos; p += 2)
			t.replace(p, 1, "\\|");
		return t.empty() ? string("—") : t;
	};

	// CPU 热点：自身耗时高、但没有被任何规则覆盖的业务函数，需要结合火焰图人工确认
	vector<pair<int, string>> manual; // 函数 id -> 主要线程
	if (!opt.offcpu && W > 0)
	{
		double minW = W * max(5.0, opt.minPct) / 100;
		vector<int> ids;
		for (int id = 0; id < (int)N; id++)
			if (selfW[id] >= minW && kindOf(id) == "业务" && !isEntry(id) && !threadW.count(nm(id)))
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

	// 结论
	ostringstream c;
	if (opt.offcpu)
	{
		if (todo.empty())
			c << "没有发现需要解决的等待问题：等待主要是空闲线程等事件或定时 sleep，属于正常现象。";
		else
			c << "发现 " << todo.size() << " 类“有活在等”的等待需要解决（线程想干活却在等），建议按下表优先级处理。";
	}
	else
	{
		if (todo.empty() && manual.empty())
			c << "没有发现需要优化的热点问题。";
		else if (todo.empty())
			c << "规则没有命中可以直接落实到代码的问题，有 " << manual.size() << " 个业务函数占用较高，需要结合火焰图确认。";
		else
			c << "发现 " << todo.size() << " 个需要优化的问题，建议按下表优先级处理"
			  << (manual.empty() ? "" : "；另有 " + to_string(manual.size()) + " 个业务函数占用较高，需要人工确认") << "。";
		double cpuSec = cpuSeconds();
		if (cpuSec >= 0 && opt.duration > 0 && cpuSec / opt.duration < 0.2 && !(todo.empty() && manual.empty()))
			c << "进程平均 CPU 占用只有单核约 " << numStr(100.0 * cpuSec / opt.duration, 1)
			  << "%，优化对整体 CPU 的绝对收益有限，排查高负载或卡顿应在问题出现时采集。";
	}
	if (!dataIssues.empty())
		c << "另有 " << dataIssues.size() << " 个数据问题会影响分析结果的可信度，建议先处理后重新采集分析。";
	cout << "**结论**：" << c.str() << "\n\n";

	if (!todo.empty())
	{
		cout << (opt.offcpu ? "### 需要解决的等待问题\n\n" : "### 需要优化的问题\n\n");
		cout << "| 优先级 | 问题 | " << (opt.offcpu ? "等待时间" : "占比") << " | 主要位置 | 处理方法 | 改动难度 |\n"
			 << "| --- | --- | --- | --- | --- | --- |\n";
		int r = 0;
		for (auto* f : todo)
			cout << "| " << ++r << " | " << cell(f->title) << " | " << impact(*f) << " | " << cell(f->where) << " | "
				 << cell(f->action.empty() ? f->advice : f->action) << " | " << f->effort << " |\n";
		cout << "\n详细数据和完整建议见“五、规则检测结果”。\n\n";
	}

	if (!manual.empty())
	{
		cout << "### 需要人工确认的热点\n\n规则没有覆盖、但自身耗时达到 " << numStr(max(5.0, opt.minPct))
			 << "% 的业务函数，结合 CPU 火焰图确认是否可以优化：\n\n";
		for (auto& m : manual)
			cout << "- " << pretty(nm(m.first)) << "：自身 " << pctStr(selfW[m.first], W)
				 << (m.second.empty() ? "" : "（线程 " + m.second + "）") << "\n";
		cout << "\n";
	}

	if (!dataIssues.empty())
	{
		cout << "### 影响分析结果的数据问题\n\n";
		for (auto& d : dataIssues)
			cout << "- " << d << "\n";
		cout << "\n";
	}

	if (!refs.empty())
	{
		cout << "### 参考\n\n";
		for (auto* f : refs)
			cout << "- " << f->title << "（" << impact(*f) << "）：" << f->action << "\n";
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
	out << "# perf_analyzer 地址清单  总样本数 " << numStr(W) << "\n";
	out << "# 文件路径\t链接地址\t自身样本\t累计样本\n";
	for (const auto& r : rows)
		out << r.file << '\t' << r.addr << '\t' << numStr(r.self) << '\t' << numStr(r.incl) << '\n';
	cerr << "已输出地址清单：" << path << "（" << rows.size() << " 个地址）\n";
	return true;
}

// 子进程（--children）：被采集进程 fork 出的子进程，按命令链汇总启动次数和样本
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
	const string unit = opt.offcpu ? "等待时间" : "样本";
	cout << "### 子进程（system / popen 等启动的外部命令）\n\n";
	cout << "采集期间被采集进程启动了 " << (long long)launches << " 个子进程，占全部" << unit << "的 " << pctStr(w, W)
		 << "。子进程的调用栈（多为动态链接器加载程序、shell 解析命令）已合并，火焰图中显示为"
			"“启动它的线程 → child process: 命令链 → exec 程序”。\n\n";
	cout << "| 命令链 | 启动次数 | 占比 | 由哪个线程启动 |\n| --- | --- | --- | --- |\n";
	for (auto& c : v)
	{
		string parents;
		vector<pair<string, double>> pv(c.second->parents.begin(), c.second->parents.end());
		sort(pv.begin(), pv.end(), [](auto& a, auto& b) { return a.second > b.second; });
		for (auto& p : pv)
			parents += (parents.empty() ? "" : "、") + p.first + "（" + to_string((long long)p.second) + " 次）";
		string name = c.first.substr(c.first.find(": ") + 2);
		cout << "| " << name << " | " << (long long)c.second->launches << " | " << pctStr(c.second->w, W) << " | " << parents
			 << " |\n";
	}
	cout << "\n";
	if (!opt.offcpu && W > 0 && w / W >= 0.2)
		cout << "子进程占比较高：每次 fork + exec 都要复制页表、加载动态库，在板子上开销很大。"
				"频繁执行的 cp / cat / rm 等命令可改为直接调用 C 接口（open/read/write、rename、unlink 等）。\n\n";
}

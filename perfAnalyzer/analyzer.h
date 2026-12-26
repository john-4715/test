// analyzer.h - 统计分析与报告输出
#pragma once

#include <functional>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "dataset.h"
#include "options.h"

// 一条规则检测结果
struct Finding
{
	std::string title;
	double weight = 0; // 涉及样本数
	std::vector<std::string> details;
	std::string advice;
	std::string effort; // 改动难度
	std::string action; // 一句话处理方法（分析结果汇总用）
	std::string where;	// 主要位置：业务函数或线程（分析结果汇总用）
};

class Analyzer
{
  public:
	Analyzer(Dataset& d, const Options& o) : ds(d), opt(o), N(ds.names.size()) {}

	void run();

	// 输出地址清单：文件路径、链接地址、自身样本数、累计样本数（--addr-list）
	bool writeAddrList(const std::string& path) const;

  private:
	Dataset& ds;
	const Options& opt;
	size_t N;
	double W = 0;
	mutable double collSkippedW = 0; // 采集工具写盘造成的内核 IO 线程等待（未计入规则检测）
	bool collectorIo() const { return opt.collectorKb > 0 && opt.diskWriteKb > 0 && opt.collectorKb >= 0.5 * opt.diskWriteKb; }

	std::vector<double> selfW, inclW;
	std::map<std::string, double> threadW;
	double kernelLeafW = 0, syscallW = 0;
	std::map<std::string, double> syscallWrapperW; // 用户态系统调用包装函数 -> 样本
	std::vector<Finding> findings;
	std::string kernelArch; // 由内核函数名推断的内核架构
	std::set<int> entryIds; // 线程入口包装函数（多数线程栈底都出现的业务函数）
	bool isEntry(int id) const { return entryIds.count(id) > 0; }
	void detectEntryFrames();

	const std::string& nm(int id) const;
	bool isApp(const Stack& s, size_t i) const;

	// ---- 聚合 ----
	void aggregate();

	// 包含任一目标函数的样本数（每个样本只计一次）
	double inclOf(const std::set<std::string>& targets, const std::string& thread = "") const;

	// 目标函数最近的业务调用者
	std::vector<std::pair<std::string, double>> appCallers(const std::set<std::string>& targets, size_t n = 5) const;

	// 各线程中目标函数的占比
	std::vector<std::pair<std::string, double>> byThread(const std::set<std::string>& targets) const;

	// ---- 输出 ----
	void printHeader() const;

	void printQuality();
	std::vector<std::string> dataIssues; // 影响结论可信度、需要处理的数据问题（一句话，分析结果汇总用）

	void printOverview() const;

	void printThreads() const;
	void printOffcpuThreads(const std::function<std::string(const std::string&)>& topFuncs) const;

	// 子进程统计（--children）
	void printChildren() const;

	// 沿累计占比最大的子节点向下走，打印线程内的主干调用路径
	void printHotPath(const std::string& thread, double threadWeight) const;

	void printTopLists() const;

	bool isKernelId(int id) const;

	std::string kindOf(int id) const;

	// ---- 规则检测 ----
	void addCallerDetails(Finding& f, const std::set<std::string>& targets) const;

	bool over(double w) const;

	void detect();

	// ---- off-CPU：锁和同步等待（按用户态 pthread 函数区分互斥锁 / 读写锁 / 条件变量 / 信号量） ----
	struct LockSite
	{
		std::string kind, site;
		double w = 0;
		std::map<std::string, double> threads;
	};
	std::map<std::string, double> lockKindW; // 类型 -> 等待时间（微秒）
	std::vector<LockSite> lockSites;		 // 互斥锁 / 读写锁按调用点，按等待时间降序
	double futexW = 0;						 // 内核栈为 futex 等待的时间
	void collectLockWaits();
	void printLockWaits() const;
	// 一个 off-CPU 调用栈的等待原因（按内核栈和用户态 pthread 函数）；blocking = 线程有活干却在等
	std::string waitReason(const Stack& s, bool* blocking = nullptr) const;
	int innermostUser(const Stack& s) const; // 最靠近采样点的用户态帧下标，没有返回 0
	void printWaitReasons() const;
	void detectOffCpu();
	Finding waitFinding(const std::string& reason, const std::string& title) const;

	void printFindings() const;
	// 可以落实到代码的问题，按“占比 / 改动难度”排序（分析结果汇总的问题表用）
	std::vector<const Finding*> prioritized() const;

	void printCaveats() const;

	// 第六节：分析结果汇总，只列需要解决与优化的问题（第七节是说明）
	void printSummary() const;
	double cpuSeconds() const; // CPU 时间（秒），无法计算返回 -1
};

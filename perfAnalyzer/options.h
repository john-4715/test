// options.h - 命令行选项
#pragma once

#include <string>

struct Options
{
	std::string input;
	std::string format = "auto"; // auto | script | folded
	double duration = 0;		 // 采集时长（秒），用于计算平均 CPU 占用
	double freq = 0;			 // 采样频率（Hz），没有 period 信息时用于估算 CPU 时间
	int top = 15;				 // 排行榜条数
	double minPct = 1.0;		 // 规则检测的最小占比阈值（%）
	std::string foldedOut;		 // 输出折叠栈文件
	bool keepRootAnomalies = false;
	bool markKernel = false;  // 输出折叠栈时给内核帧加 _[k]
	std::string comm;		  // 只分析某个线程名
	std::string platform;	  // 平台说明（如 "E3 (short rootfs), aarch64, kernel 5.10.72"），写入报告开头
	bool elf = true;		  // perf 未解析的用户态地址，由本工具读取 ELF 符号表解析
	std::string symfs;		  // ELF 文件路径前缀（类似 perf 的 --symfs），板子上解析时留空
	std::string mapsFile;	  // /proc/PID/maps 格式的内存映射文件（perf script 未带 mmap 事件时使用）
	std::string mapsThreads;  // --maps 只用于这些线程的样本：PerfMonitor 的 raw/snap_*/threads（第一列是线程号），逗号分隔多个文件；
							  // 不给时用于所有样本
	bool addrMode = false;	  // 无法解析函数名时显示 "文件名+0x链接地址"
	std::string addrList;	  // 输出地址清单文件（配合 --addr）
	std::string resolveAddrs; // 把地址清单解析成函数名（主机上使用，配合 --symfs）
	std::string resolveReport; // 就地把瓶颈报告里的地址解析成函数名/锁名（配合 --symfs，锁名另需 --maps）
	std::string mmapEvents;	   // --resolve-report：perf script --show-mmap-events 的 MMAP 记录（全量采集的 "lib@0x运行地址" 换算成 lib+0x偏移）
	std::string exceptLog;	   // 异常报告：控制器的 ExceptLog.txt（PerfMonitor 结果目录 raw/ExceptLog.txt），配合 --symfs
	std::string exceptSince;   // 异常报告：采集开始时间 "YYYY-MM-DD HH:MM:SS"，这段时间内的异常标 ★
	std::string exceptUntil;   // 异常报告：采集结束时间
	int exceptMax = 20;		   // 异常报告：最多列出详情的条数（采集期间的异常总是列出）
	bool waitReport = false;   // --resolve-report：有 perf-web 等待报告，第 2 节每个原因的线程/位置明细换成一行指向它
	bool offcpu = false;	  // off-CPU 模式：输入带 PERF_RECORD_SWITCH（perf script --show-switch-events），
							  // 每个调用栈按这次离开 CPU 的时长（微秒）计权重
	int switchPeriod = 0;	  // off-CPU：-C N，每 N 次切换记录 1 个调用栈（info.txt），等待时间按 N 还原成全部切换的估算
	double collectorKb = 0;	  // off-CPU：统计窗口内 PerfMonitor 自己写的 perf.data（KB，--collector-writes）
	double diskWriteKb = 0;	  // off-CPU：同一窗口写入最多的磁盘的写入量（KB）
	std::string offcpuTotals; // off-CPU：PerfMonitor 的 raw/offcpu.txt，T 行是每个线程全部切换的精确睡眠/被抢占时间
	std::string watchFile;	  // 全量采集：PerfMonitor 的 raw/watch.txt，只统计 Target Process 列表中的进程、它们的子进程和内核线程
							  // （输入需带进程号和 FORK/COMM，即 perf script -F +pid --show-task-events）
	bool children = false;	  // 子进程合并：fork 出的子进程的样本合并为“父线程;child process: 命令链;exec 命令”
							  // （输入需带 PERF_RECORD_FORK/COMM，即 perf script --show-task-events）
};

// 打印用法
void usage(const char* prog);

// 解析命令行。返回值：0 继续执行；>0 应以该值作为退出码结束（含 --help 时返回 -1 表示正常退出）
int parseOptions(int argc, char** argv, Options& opt);

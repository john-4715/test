// options.cpp
#include "options.h"

#include <cstdlib>
#include <iostream>

using namespace std;

void usage(const char* prog)
{
	cerr << "用法: " << prog << " <perf script 输出或折叠栈文件> [选项]\n"
		 << "  --format auto|script|folded  输入格式（默认自动识别）\n"
		 << "  --duration <秒>              采集时长，用于计算平均 CPU 占用\n"
		 << "  --freq <Hz>                  采样频率（没有 period 时用于估算 CPU 时间）\n"
		 << "  --top <N>                    排行榜条数（默认 15）\n"
		 << "  --min-pct <百分比>           规则检测阈值（默认 1.0）\n"
		 << "  --comm <线程名>              只分析指定线程\n"
		 << "  --platform <说明>            平台说明，写入报告开头（gen_flame.sh 自动填写）\n"
		 << "  --keep-root-anomalies        保留栈底的 [perf-N.map]/[JIT]/[unknown] 帧\n"
		 << "  --folded-out <文件>          输出折叠栈（可直接交给 flamegraph.pl）\n"
		 << "  --mark-kernel                折叠栈中内核帧加 _[k] 后缀\n"
		 << "  --offcpu                     off-CPU 模式：perf record -e context-switches -g --switch-events 的数据，\n"
		 << "                               用 perf script --show-switch-events 输出；每个调用栈按线程这次离开 CPU\n"
		 << "                               到再回到 CPU 的时长（微秒）计权重，火焰图宽度表示等待时间\n"
		 << "  --switch-period <N>          off-CPU：采集时 -C N（每 N 次切换记录 1 个调用栈），等待原因表增加按 N 还原的估算列\n"
		 << "  --offcpu-totals <文件>       off-CPU：PerfMonitor 的 raw/offcpu.txt，线程表增加全部切换的精确睡眠/被抢占时间\n"
		 << "  --collector-writes <K>:<D>   off-CPU：采集窗口内 PerfMonitor 自己写的 perf.data K KB、写入最多的磁盘共写 D KB；\n"
		 << "                               K 占 D 一半以上时，jbd2、kworker 等内核 IO 线程的磁盘 IO / 内核锁等待是采集工具\n"
		 << "                               造成的，不计入规则检测\n"
		 << "  --children                   子进程合并：被采集进程 fork 出的子进程（system/popen 启动的 sh、cp 等）\n"
		 << "                               不保留调用栈，按“启动它的线程;child process: sh -> cp;exec cp”合并，\n"
		 << "                               报告中统计每个命令的启动次数。需要 perf script --show-task-events\n"
		 << "  --watch <文件>               全量采集：PerfMonitor 的 raw/watch.txt，只统计 Target Process 列表中的进程、\n"
		 << "                               它们启动的子进程和内核线程，其他进程的样本不计入。需要 perf script -F +pid\n"
		 << "                               --show-task-events（样本带进程号，FORK/COMM 记录用来认出采集中启动的进程）\n"
		 << "\n"
		 << "ELF 符号解析（perf 无法解析用户态函数名时，由本工具读取 ELF 符号表解析）：\n"
		 << "  --symfs <目录>               ELF 文件路径前缀，在板子上直接解析时不需要\n"
		 << "  --maps <文件>                /proc/PID/maps 格式的内存映射文件；perf script 中库为 [unknown] 的帧\n"
		 << "                               （perf record 读取 maps 超时）按地址在其中找到所在的库再解析\n"
		 << "  --maps-threads <文件,...>    --maps 只用于这些线程（PerfMonitor 的 raw/snap_*/threads，第一列是线程号），\n"
		 << "                               避免把目标进程的映射用到它启动的子进程上\n"
		 << "  --no-elf                     关闭 ELF 符号解析\n"
		 << "  建议：perf script -i perf.data --show-mmap-events > out.perf\n"
		 << "\n"
		 << "地址模式（板子上没有符号时，先记录地址，之后在主机上换算成函数名）：\n"
		 << "  --addr                       无法解析函数名时显示 \"文件名+0x链接地址\"\n"
		 << "  --addr-list <文件>           输出地址清单（自动启用 --addr）\n"
		 << "  --resolve-addrs <文件>       把地址清单解析成函数名，需配合 --symfs <未 strip 的根目录>\n"
		 << "  --resolve-report <文件>      就地把瓶颈报告（bottleneck_report.txt）里的地址解析成函数名；\n"
		 << "                               需配合 --symfs，第 5 节锁名另需 --maps <进程 maps.txt>；结果写到标准输出\n"
		 << "  --mmap-events <文件>         配合 --resolve-report：perf script --show-mmap-events 输出中的 MMAP 记录；全量采集的报告\n"
		 << "                               里没有内存映射的用户态位置是 \"库@0x运行地址\"，按记录换算成 \"库+0x偏移\" 再解析\n"
		 << "  --wait-report                配合 --resolve-report：已有 perf-web 等待报告，第 2 节每个原因的线程和位置明细\n"
		 << "                               （与等待报告重复）换成一行说明\n"
		 << "\n"
		 << "异常报告（控制器的 ExceptLog.txt：崩溃原因、出错位置、调用栈，?? 地址用符号表解析）：\n"
		 << "  --except-log <文件>          PerfMonitor 结果目录中的 raw/ExceptLog.txt，配合 --symfs；结果写到标准输出\n"
		 << "  --except-since <时间>        采集开始时间 \"YYYY-MM-DD HH:MM:SS\"，与 --except-until 之间的异常标 ★\n"
		 << "  --except-until <时间>        采集结束时间\n"
		 << "  --except-max <N>             最多列出 N 条异常的详情（默认 20，采集期间的总是列出）\n"
		 << "  示例：板子上  perf_analyzer out.perf --addr-list addrs.txt > report.txt\n"
		 << "        主机上  perf_analyzer --resolve-addrs addrs.txt --symfs <rootfs_partition_unstripped>\n"
		 << "        主机上  perf_analyzer --resolve-report bottleneck_report.txt --symfs <未 strip rootfs> \\\n"
		 << "                             --maps raw/maps.txt > resolved.txt\n";
}

int parseOptions(int argc, char** argv, Options& opt)
{
	for (int i = 1; i < argc; i++)
	{
		string a = argv[i];
		auto next = [&]() -> string
		{
			if (i + 1 >= argc)
			{
				usage(argv[0]);
				exit(1);
			}
			return argv[++i];
		};
		if (a == "--format")
			opt.format = next();
		else if (a == "--duration")
			opt.duration = stod(next());
		else if (a == "--freq")
			opt.freq = stod(next());
		else if (a == "--top")
			opt.top = stoi(next());
		else if (a == "--min-pct")
			opt.minPct = stod(next());
		else if (a == "--comm")
			opt.comm = next();
		else if (a == "--platform")
			opt.platform = next();
		else if (a == "--folded-out")
			opt.foldedOut = next();
		else if (a == "--keep-root-anomalies")
			opt.keepRootAnomalies = true;
		else if (a == "--mark-kernel")
			opt.markKernel = true;
		else if (a == "--offcpu")
			opt.offcpu = true;
		else if (a == "--children")
			opt.children = true;
		else if (a == "--watch")
			opt.watchFile = next();
		else if (a == "--switch-period")
			opt.switchPeriod = stoi(next());
		else if (a == "--collector-writes")
		{
			string v = next();
			if (sscanf(v.c_str(), "%lf:%lf", &opt.collectorKb, &opt.diskWriteKb) != 2)
				opt.collectorKb = opt.diskWriteKb = 0;
		}
		else if (a == "--offcpu-totals")
			opt.offcpuTotals = next();
		else if (a == "--no-elf")
			opt.elf = false;
		else if (a == "--symfs")
			opt.symfs = next();
		else if (a == "--maps")
			opt.mapsFile = next();
		else if (a == "--maps-threads")
			opt.mapsThreads = next();
		else if (a == "--mmap-events")
			opt.mmapEvents = next();
		else if (a == "--addr")
			opt.addrMode = true;
		else if (a == "--addr-list")
		{
			opt.addrList = next();
			opt.addrMode = true;
		}
		else if (a == "--resolve-addrs")
			opt.resolveAddrs = next();
		else if (a == "--resolve-report")
			opt.resolveReport = next();
		else if (a == "--wait-report")
			opt.waitReport = true;
		else if (a == "--except-log")
			opt.exceptLog = next();
		else if (a == "--except-since")
			opt.exceptSince = next();
		else if (a == "--except-until")
			opt.exceptUntil = next();
		else if (a == "--except-max")
			opt.exceptMax = stoi(next());
		else if (a == "-h" || a == "--help")
		{
			usage(argv[0]);
			return -1;
		}
		else if (!a.empty() && a[0] == '-')
		{
			cerr << "未知选项: " << a << "\n";
			usage(argv[0]);
			return 1;
		}
		else
			opt.input = a;
	}
	if (opt.input.empty() && opt.resolveAddrs.empty() && opt.resolveReport.empty() && opt.exceptLog.empty())
	{
		usage(argv[0]);
		return 1;
	}
	return 0;
}

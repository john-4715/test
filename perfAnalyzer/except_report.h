// except_report.h - 把控制器的异常日志（ExceptLog.txt）整理成异常报告
//
// 进程崩溃时 SSWatchdog 的信号处理函数把信号、寄存器、栈、内存映射、gdb 调用栈
// 和栈上找到的返回地址写入 /data/System/SysLogs/ex_<进程>.txt，之后合并进 ExceptLog.txt
// （每条记录以一行 68 个 * 开头）。PerfMonitor 打包时把它复制为 raw/ExceptLog.txt。
//
// 本模块在主机上：
//   ① 解析每条记录（进程、线程、信号、寄存器、Map Data、Backtrace、Exception / Abort Location）；
//   ② 用 --symfs 符号表（未 strip 的 rootfs 或 export_syms.sh 导出的 .sym）和记录中的 Map Data，
//      把调用栈里 gdb 只能显示为 ?? 的地址解析成函数名，并给出“库 + 偏移”；
//   ③ 按调用栈中的 glibc 检查函数（__chk_fail、__stack_chk_fail、malloc_printerr、__assert_fail……）
//      和信号判断崩溃原因，找出第一个不属于 glibc/libstdc++/看门狗的函数作为出错位置；
//   ④ 输出 Markdown 报告：结论表、相同异常汇总、每条异常的详情。
//
// 用法：perf_analyzer --except-log raw/ExceptLog.txt --symfs <符号目录>
//                     [--except-since "YYYY-MM-DD HH:MM:SS" --except-until "..."]   标出采集期间的异常
#pragma once

struct Options;

// 入口：读 opt.exceptLog，报告写到标准输出。返回进程退出码。
int exceptReport(const Options& opt);

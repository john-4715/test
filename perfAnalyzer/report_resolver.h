// report_resolver.h - 把 PerfMonitor 瓶颈报告里的地址就地解析成名字
//
// 板子上的程序是 strip 过的，瓶颈报告（bottleneck_report.txt）里的用户态调用点
// 只能以地址出现。本模块在主机上用未 strip 的符号目录（--symfs）把它们解析成名字，
// 输出一份注释后的报告（解析不了的地址保留原样）：
//   ① "<库>+0x<偏移>" token（第 2 节“线程为何离开 CPU”等）        -> 换成函数名
//   ③ 列式热点/缺页表的 "<库>  .  0x<地址>" 行（第 1、6 节）        -> 换成函数名
//   ② 第 5 节“Most contended locks”的裸锁地址（需 --maps）         -> 追加 "=> 全局变量名"
//
// 锁名（②）需要数据符号：完整的未 strip rootfs，或 export_syms.sh 导出的 .sym
// 符号表包（其 "data" 行即数据符号）都可用。堆/匿名映射里的锁没有符号，无法命名。
#pragma once

struct Options;

// 入口：读 opt.resolveReport 指定的报告，用 opt.symfs / opt.mapsFile 解析，
// 把注释后的报告写到标准输出。返回进程退出码。
int resolveReportFile(const Options& opt);

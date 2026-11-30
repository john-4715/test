// latprobe.c - 测量线程唤醒延迟（简化版 cyclictest，板子上没有 cyclictest 时使用）
//
// 原理：线程按固定周期用 clock_nanosleep(TIMER_ABSTIME) 睡眠，醒来后读取当前时间，
// 实际唤醒时间与预定时间之差就是调度/响应延迟。系统里有长时间关中断、关抢占、
// 高优先级线程占满 CPU 时，延迟会明显变大。
//
// 编译（板子是 32 位 ARM）：
//   CC=/opt/arm-buildroot-linux-gnueabihf_sdk-buildroot/bin/arm-buildroot-linux-gnueabihf-gcc
//   $CC -O2 -Wall -o latprobe latprobe.c -lpthread -lrt
//
// 用法：latprobe [-d 秒] [-i 周期微秒] [-p 实时优先级] [-q]
//   -p 0   普通线程（SCHED_OTHER），反映普通业务线程能拿到 CPU 的及时程度
//   -p N   SCHED_FIFO 优先级 N（1-99），反映实时线程的最坏响应时间（需要 root）
//   -q     只输出一行 key=value 结果，供脚本解析

#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define HIST_US 10000 // 直方图范围 0..9999 us，超出的单独计数

static volatile sig_atomic_t stop_flag;
static void on_signal(int sig) { (void)sig; stop_flag = 1; }

static long long ts_ns(const struct timespec* t) { return (long long)t->tv_sec * 1000000000LL + t->tv_nsec; }

static void ts_add_ns(struct timespec* t, long long ns)
{
	t->tv_nsec += ns;
	while (t->tv_nsec >= 1000000000L)
	{
		t->tv_nsec -= 1000000000L;
		t->tv_sec++;
	}
}

static unsigned pct_us(const unsigned* hist, unsigned long long n, unsigned long long over, double p)
{
	unsigned long long want = (unsigned long long)(n * p), acc = 0;
	for (unsigned i = 0; i < HIST_US; i++)
	{
		acc += hist[i];
		if (acc > want)
			return i;
	}
	(void)over;
	return HIST_US; // 落在溢出区
}

int main(int argc, char** argv)
{
	int duration = 30, interval_us = 1000, prio = 0, quiet = 0, c;
	while ((c = getopt(argc, argv, "d:i:p:qh")) != -1)
	{
		switch (c)
		{
		case 'd': duration = atoi(optarg); break;
		case 'i': interval_us = atoi(optarg); break;
		case 'p': prio = atoi(optarg); break;
		case 'q': quiet = 1; break;
		default:
			fprintf(stderr, "用法: %s [-d 秒] [-i 周期微秒] [-p 实时优先级 0=普通] [-q]\n", argv[0]);
			return c == 'h' ? 0 : 1;
		}
	}
	if (duration <= 0 || interval_us < 100 || prio < 0 || prio > 99)
	{
		fprintf(stderr, "参数无效：时长须 >0，周期须 >=100us，优先级 0-99\n");
		return 1;
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	// 锁定内存，避免缺页影响测量
	if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0 && !quiet)
		fprintf(stderr, "警告：mlockall 失败（%s），结果可能包含缺页延迟\n", strerror(errno));

	if (prio > 0)
	{
		struct sched_param sp = { .sched_priority = prio };
		if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0)
		{
			fprintf(stderr, "设置 SCHED_FIFO %d 失败：%s（需要 root）\n", prio, strerror(errno));
			return 1;
		}
	}

	static unsigned hist[HIST_US];
	unsigned long long n = 0, over = 0, sum_ns = 0;
	long long min_ns = -1, max_ns = 0;
	struct timespec next, now;
	clock_gettime(CLOCK_MONOTONIC, &next);
	long long end_ns = ts_ns(&next) + (long long)duration * 1000000000LL;

	while (!stop_flag)
	{
		ts_add_ns(&next, (long long)interval_us * 1000);
		int rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
		if (rc == EINTR)
			continue;
		clock_gettime(CLOCK_MONOTONIC, &now);
		long long lat = ts_ns(&now) - ts_ns(&next);
		if (lat < 0)
			lat = 0;
		n++;
		sum_ns += (unsigned long long)lat;
		if (min_ns < 0 || lat < min_ns)
			min_ns = lat;
		if (lat > max_ns)
			max_ns = lat;
		long long us = lat / 1000;
		if (us < HIST_US)
			hist[us]++;
		else
			over++;
		if (ts_ns(&now) >= end_ns)
			break;
		// 延迟超过一个周期时，跳过已经错过的周期，避免连续补偿造成假延迟
		if (ts_ns(&now) - ts_ns(&next) > (long long)interval_us * 1000)
			next = now;
	}

	if (n == 0)
	{
		fprintf(stderr, "没有采到样本\n");
		return 1;
	}

	unsigned long long ge100 = 0, ge1000 = 0;
	for (unsigned i = 100; i < HIST_US; i++)
	{
		ge100 += hist[i];
		if (i >= 1000)
			ge1000 += hist[i];
	}
	ge100 += over;
	ge1000 += over;

	unsigned p50 = pct_us(hist, n, over, 0.50), p99 = pct_us(hist, n, over, 0.99), p999 = pct_us(hist, n, over, 0.999);
	if (quiet)
	{
		printf("policy=%s prio=%d samples=%llu min_us=%lld avg_us=%llu p50_us=%u p99_us=%u p999_us=%u max_us=%lld "
			   "ge100us=%llu ge1ms=%llu ge10ms=%llu\n",
			   prio ? "FIFO" : "OTHER", prio, n, min_ns / 1000, sum_ns / n / 1000, p50, p99, p999, max_ns / 1000,
			   ge100, ge1000, over);
	}
	else
	{
		printf("调度策略 %s 优先级 %d，周期 %d us，样本 %llu 个\n", prio ? "SCHED_FIFO" : "SCHED_OTHER", prio,
			   interval_us, n);
		printf("唤醒延迟（us）：最小 %lld，平均 %llu，P50 %u，P99 %u，P99.9 %u，最大 %lld\n", min_ns / 1000,
			   sum_ns / n / 1000, p50, p99, p999, max_ns / 1000);
		printf("超过 100us：%llu 次，超过 1ms：%llu 次，超过 10ms：%llu 次\n", ge100, ge1000, over);
		if (p999 >= HIST_US)
			printf("（P99.9 超出直方图范围 10ms，按 10ms 显示）\n");
	}
	return 0;
}

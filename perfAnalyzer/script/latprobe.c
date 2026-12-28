// latprobe.c - measure thread wakeup latency (a simplified cyclictest, for boards without cyclictest)
//
// How it works: the thread sleeps with clock_nanosleep(TIMER_ABSTIME) at a fixed period and reads the current time
// after waking up; the difference between the actual and the scheduled wakeup time is the scheduling/response latency.
// When the system disables interrupts or preemption for a long time, or high-priority threads use up the CPU,
// the latency grows noticeably.
//
// Build (the board is 32-bit ARM):
//   CC=/opt/arm-buildroot-linux-gnueabihf_sdk-buildroot/bin/arm-buildroot-linux-gnueabihf-gcc
//   $CC -O2 -Wall -o latprobe latprobe.c -lpthread -lrt
//
// Usage: latprobe [-d seconds] [-i period_us] [-p realtime_priority] [-q]
//   -p 0   normal thread (SCHED_OTHER), shows how promptly normal application threads get the CPU
//   -p N   SCHED_FIFO priority N (1-99), shows the worst-case response time of realtime threads (needs root)
//   -q     print only one line of key=value results, for scripts to parse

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

#define HIST_US 10000 // histogram range 0..9999 us, values above are counted separately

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
	return HIST_US; // falls into the overflow bucket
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
			fprintf(stderr, "Usage: %s [-d seconds] [-i period_us] [-p realtime_priority 0=normal] [-q]\n", argv[0]);
			return c == 'h' ? 0 : 1;
		}
	}
	if (duration <= 0 || interval_us < 100 || prio < 0 || prio > 99)
	{
		fprintf(stderr, "Invalid arguments: duration must be >0, period >=100us, priority 0-99\n");
		return 1;
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	// lock memory so page faults do not affect the measurement
	if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0 && !quiet)
		fprintf(stderr, "WARNING: mlockall failed (%s), results may include page-fault latency\n", strerror(errno));

	if (prio > 0)
	{
		struct sched_param sp = { .sched_priority = prio };
		if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0)
		{
			fprintf(stderr, "Setting SCHED_FIFO %d failed: %s (needs root)\n", prio, strerror(errno));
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
		// when the latency exceeds one period, skip the missed periods so catching up does not cause false latency
		if (ts_ns(&now) - ts_ns(&next) > (long long)interval_us * 1000)
			next = now;
	}

	if (n == 0)
	{
		fprintf(stderr, "No samples collected\n");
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
		printf("Policy %s priority %d, period %d us, %llu samples\n", prio ? "SCHED_FIFO" : "SCHED_OTHER", prio,
			   interval_us, n);
		printf("Wakeup latency (us): min %lld, avg %llu, P50 %u, P99 %u, P99.9 %u, max %lld\n", min_ns / 1000,
			   sum_ns / n / 1000, p50, p99, p999, max_ns / 1000);
		printf("Over 100us: %llu, over 1ms: %llu, over 10ms: %llu\n", ge100, ge1000, over);
		if (p999 >= HIST_US)
			printf("(P99.9 exceeds the 10ms histogram range, shown as 10ms)\n");
	}
	return 0;
}

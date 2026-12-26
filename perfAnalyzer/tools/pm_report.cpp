// pm_report.cpp - host build of the report generator of PerfMonitor ("PerfMonitor --report <dir>")
//
// Built from the G4 sources (PerfMonitorProcess/BnReport.cpp, BnUtil.cpp; make pm_report PM_SRC=...).
// perf-web uses it for a result package without bottleneck_report.md: on the target the report was
// killed by the timeout or the collection was interrupted, but the raw data in the package are
// complete, and the report takes well under a second on the host.
//
// Usage: pm_report <result directory>   writes bottleneck_report.md/.txt and raw/flags.txt into it
#include "BnReport.h"

#include <stdio.h>

int main(int argc, char** argv)
{
	if (argc != 2)
	{
		fprintf(stderr, "usage: %s <PerfMonitor result directory>\n", argv[0]);
		return 2;
	}
	return bnReport(argv[1]);
}

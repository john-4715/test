// main.cpp - perf_analyzer entry point
//
// Analyzes perf capture data and prints the data quality check, thread distribution, hotspot rankings, rule checks and optimization priorities.
// Input: perf script text output or stackcollapse folded stacks (detected automatically).
//
// Usage: ./perf_analyzer out.perf --duration 60
//       ./perf_analyzer out.folded --duration 60 --top 20
//       ./perf_analyzer out.perf --folded-out out.folded

#include <fstream>
#include <iostream>

#include "addr_resolver.h"
#include "analyzer.h"
#include "dataset.h"
#include "elf_symbolizer.h"
#include "except_report.h"
#include "input_parser.h"
#include "options.h"
#include "report_resolver.h"

using namespace std;

int main(int argc, char** argv)
{
	Options opt;
	int rc = parseOptions(argc, argv, opt);
	if (rc < 0)
		return 0; // --help
	if (rc > 0)
		return rc;

	// Address list conversion mode: no input file needed
	if (!opt.resolveAddrs.empty())
		return resolveAddrList(opt);

	// Exception report mode: parse the controller's ExceptLog.txt
	if (!opt.exceptLog.empty())
		return exceptReport(opt);

	// In-place bottleneck report resolution mode: no input file needed
	if (!opt.resolveReport.empty())
		return resolveReportFile(opt);

	ifstream in(opt.input);
	if (!in)
	{
		cerr << "Cannot open file: " << opt.input << "\n";
		return 1;
	}

	string fmt = opt.format == "auto" ? InputParser::detectFormat(in) : opt.format;

	Dataset ds;
	Symbolizer sym(opt.symfs);
	if (opt.elf && !opt.mapsFile.empty() && !sym.loadMapsFile(opt.mapsFile))
		cerr << "WARNING: cannot read the memory map file " << opt.mapsFile << "\n";
	InputParser parser(opt, opt.elf ? &sym : nullptr);
	if (!parser.parse(in, fmt, ds))
	{
		cerr << "No samples were parsed. Check that the input is perf script output or a folded stacks file";
		if (!opt.comm.empty())
			cerr << ", and that the thread name " << opt.comm << " is correct";
		cerr << ".\n";
		return 1;
	}

	if (opt.elf)
	{
		ds.elf.enabled = true;
		ds.elf.mappings = sym.mappingCount();
		ds.elf.resolved = sym.resolvedFrames();
		ds.elf.failed = sym.failedFrames();
		ds.elf.onlyDynsym = sym.filesOnlyDynsym();
		ds.elf.unreadable = sym.filesUnreadable();
	}

	if (!opt.foldedOut.empty())
		ds.writeFolded(opt.foldedOut, opt.markKernel);

	Analyzer an(ds, opt);
	an.run();
	if (!opt.addrList.empty() && !an.writeAddrList(opt.addrList))
		cerr << "Cannot write the address list: " << opt.addrList << "\n";
	return 0;
}

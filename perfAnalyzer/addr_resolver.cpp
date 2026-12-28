// addr_resolver.cpp
#include "addr_resolver.h"
#include "elf_symbolizer.h"
#include "string_utils.h"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <vector>

using namespace std;

int resolveAddrList(const Options& opt)
{
	ifstream in(opt.resolveAddrs);
	if (!in)
	{
		cerr << "Cannot open the address list: " << opt.resolveAddrs << "\n";
		return 1;
	}
	if (opt.symfs.empty())
		cerr << "Note: --symfs not given, files are read from the original paths in the list\n";

	struct Row
	{
		string file, addr, func;
		uint64_t off = 0;
		double self = 0, incl = 0;
		bool ok = false;
	};
	vector<Row> rows;
	double total = 0;
	Symbolizer sym(opt.symfs);
	string line;
	while (getline(in, line))
	{
		if (line.empty())
			continue;
		if (line[0] == '#')
		{
			// Header "total samples N"; also accept the Chinese key of address lists written by older versions
			string key = "total samples";
			size_t p = line.find(key);
			if (p == string::npos)
			{
				key = "\xe6\x80\xbb\xe6\xa0\xb7\xe6\x9c\xac\xe6\x95\xb0";	// the old Chinese key, as UTF-8 bytes
				p = line.find(key);
			}
			if (p != string::npos)
				total = atof(line.substr(p + key.size()).c_str());
			continue;
		}
		istringstream is(line);
		Row r;
		if (!getline(is, r.file, '\t') || !getline(is, r.addr, '\t'))
			continue;
		is >> r.self >> r.incl;
		uint64_t vaddr = 0;
		try
		{
			vaddr = stoull(r.addr, nullptr, 16);
		}
		catch (...)
		{
			continue;
		}
		r.ok = sym.lookupFile(r.file, vaddr, r.func, r.off);
		rows.push_back(r);
	}
	if (rows.empty())
	{
		cerr << "No valid records in the address list\n";
		return 1;
	}
	if (total <= 0)
		for (auto& r : rows)
			total = max(total, r.incl);

	size_t okCount = 0;
	for (auto& r : rows)
		okCount += r.ok;

	cout << "# Address list resolution result\n\n";
	cout << "- Address list: " << opt.resolveAddrs << "\n";
	cout << "- Symbol directory: " << (opt.symfs.empty() ? "(not given)" : opt.symfs) << "\n";
	cout << "- Resolved " << okCount << " / " << rows.size() << " addresses, total samples " << numStr(total) << "\n";
	auto bad = sym.filesUnreadable();
	if (!bad.empty())
	{
		cout << "- Files that cannot be opened (check that --symfs is correct): ";
		for (size_t i = 0; i < bad.size(); i++)
			cout << (i ? ", " : "") << bad[i];
		cout << "\n";
	}
	auto dyn = sym.filesOnlyDynsym();
	if (!dyn.empty())
	{
		cout << "- Files with only the dynamic symbol table (internal functions may resolve to a neighboring exported function, use the unstripped version): ";
		for (size_t i = 0; i < dyn.size(); i++)
			cout << (i ? ", " : "") << dyn[i];
		cout << "\n";
	}
	cout << "\n";

	// Summary by function
	// Summarize by "file + function", functions with the same name in different files are counted separately
	struct Agg
	{
		string func, file;
		double self = 0, incl = 0;
		int addrs = 0;
	};
	map<string, Agg> byFunc;
	for (auto& r : rows)
	{
		string func = r.ok ? r.func : r.addr + " (unresolved)";
		Agg& a = byFunc[r.file + '\t' + func];
		a.func = func;
		a.file = baseName(r.file);
		a.self += r.self;
		a.incl += r.incl;
		a.addrs++;
	}
	vector<pair<string, Agg>> funcs(byFunc.begin(), byFunc.end());
	sort(funcs.begin(), funcs.end(),
		[](auto& a, auto& b)
		{
			if (a.second.self != b.second.self)
				return a.second.self > b.second.self;
			return a.second.incl > b.second.incl;
		});

	cout << "## Summary by function\n\n| Rank | Function | File | Self | Total | Addresses |\n| --- | --- | --- | --- | --- | --- |\n";
	int rank = 0;
	for (auto& f : funcs)
	{
		if (rank >= opt.top * 2)
			break;
		cout << "| " << ++rank << " | " << pretty(f.second.func) << " | " << f.second.file << " | "
			 << pctStr(f.second.self, total) << " | " << pctStr(f.second.incl, total) << " | " << f.second.addrs
			 << " |\n";
	}
	cout << "\nThe total share is the sum of the total samples of all addresses of the function, it is too large when the function is called recursively.\n\n";

	cout << "## Details by address\n\n| File | Address | Function+offset | Self | Total |\n| --- | --- | --- | --- | --- |\n";
	rank = 0;
	for (auto& r : rows)
	{
		if (rank++ >= opt.top * 3)
			break;
		ostringstream fn;
		if (r.ok)
			fn << pretty(r.func, 90) << "+0x" << hex << r.off;
		else
			fn << " (unresolved)";
		cout << "| " << baseName(r.file) << " | " << r.addr << " | " << fn.str() << " | " << pctStr(r.self, total)
			 << " | " << pctStr(r.incl, total) << " |\n";
	}
	cout << "\nAddresses on the caller side are return addresses (the instruction after the call) and sometimes fall into a neighboring function; trust the addresses with a high self share.\n";
	return 0;
}

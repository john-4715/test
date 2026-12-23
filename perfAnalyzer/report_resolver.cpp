// report_resolver.cpp - 见 report_resolver.h
#include "report_resolver.h"
#include "elf_symbolizer.h"
#include "options.h"
#include "string_utils.h"

#include <algorithm>
#include <map>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <iostream>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unordered_map>
#include <vector>

using namespace std;

namespace
{

bool isLibChar(char c)
{
	return isalnum((unsigned char)c) || c == '_' || c == '.' || c == '-' || c == '+';
}

string hexStr(uint64_t v)
{
	char buf[32];
	snprintf(buf, sizeof(buf), "%llx", (unsigned long long)v);
	return buf;
}

// 一条内存映射（/proc/PID/maps，包含数据段等所有权限，与 Symbolizer 里只保留可执行段的不同）
struct MapEnt
{
	uint64_t start = 0, end = 0;
	string path;
};

class ReportResolver
{
  public:
	explicit ReportResolver(const Options& opt)
		: opt_(opt), symfs_(normDir(opt.symfs)), sym_(symfs_)
	{
		sym_.setLoadData(true); // ② 锁名需要数据符号，须在首次 getElf 前开启
	}

	int run()
	{
		ifstream in(opt_.resolveReport);
		if (!in)
		{
			cerr << "无法打开报告: " << opt_.resolveReport << "\n";
			return 1;
		}
		vector<string> lines;
		string line;
		while (getline(in, line))
			lines.push_back(line);

		indexSymfs();
		if (!opt_.mapsFile.empty())
			loadMaps(opt_.mapsFile);
		if (!opt_.mmapEvents.empty())
			loadMmapEvents(opt_.mmapEvents);

		// ②：先定位第 5 节锁表的行
		unordered_map<size_t, string> lockRows; // 行号 -> 锁地址 "0x..."
		scanLockRows(lines, lockRows);

		// 逐行注释：① 函数 token，③ 列式热点/缺页行，② 锁行
		for (size_t i = 0; i < lines.size(); i++)
		{
			string l = absTokens_.empty() ? lines[i] : convertAbsTokens(lines[i]); // 全量采集："库@0x运行地址" -> "库+0x偏移"
			l = annotateFuncTokens(l); // ①
			l = annotateHotspot(l);					 // ③（① 已注释过的行末尾不再是 0x，不会重复匹配）
			l = annotateHotspotRow(l);				 // ③ Markdown 表格版（第 1 节热点、第 6 节缺页位置）
			auto it = lockRows.find(i);
			if (it != lockRows.end() && !opt_.mapsFile.empty())
				l = annotateLock(l, it->second); // ②（需 --maps）
			lines[i] = l;
		}
		// 地址已换成函数名：改掉说明里“lib+0xoffset 是文件内地址，请用 addr2line 解析”那句
		if (funcNamed_ > 0)
		{
			for (auto& l : lines)
				fixAddressNote(l);
			mergeCountTables(lines);
			mergeShareTables(lines);
		}
		if (opt_.waitReport)
			dropReasonDetails(lines);
		reasonHeadings(lines);
		for (const auto& l : lines)
			cout << l << "\n";

		// 统计到标准错误
		cerr << "符号目录: " << symfs_ << "（文件 " << index_.size() << "）\n";
		if (!absTokens_.empty())
			cerr << "运行地址（库@0x...）: " << absTotal_ << "，按 MMAP 记录换算成偏移: " << absConverted_ << "\n";
		cerr << "① ③ 函数地址: " << funcTotal_ << "，解析到函数: " << funcNamed_ << "\n";
		if (!missingLibs_.empty())
		{
			cerr << "没有未 strip 文件的库 " << missingLibs_.size() << " 个: ";
			size_t k = 0;
			for (auto& s : missingLibs_)
			{
				if (k++)
					cerr << "、";
				if (k > 10)
				{
					cerr << "...";
					break;
				}
				cerr << s;
			}
			cerr << "\n";
		}
		if (!lockRows.empty())
		{
			if (opt_.mapsFile.empty())
				cerr << "第 5 节有 " << lockRows.size() << " 个锁地址，但未提供 --maps，无法解析锁名\n";
			else
				cerr << "② 锁地址: " << lockRows.size() << "，解析到全局/静态变量: " << lockNamed_ << "\n";
		}
		return 0;
	}

  private:
	const Options& opt_;
	string symfs_;
	Symbolizer sym_;
	unordered_map<string, string> index_;	// 基名 -> 符号目录下的绝对路径（首个为准）
	unordered_map<string, string> libPath_; // 库基名 -> 匹配到的路径（"" = 找不到，带缓存）
	vector<MapEnt> maps_;
	unordered_map<string, uint64_t> loadBase_; // 文件路径 -> 最低映射起始（加载基址）
	set<string> missingLibs_;
	size_t funcTotal_ = 0, funcNamed_ = 0, lockNamed_ = 0;
	// MMAP 记录（--mmap-events）：库基名 -> 映射 (起始, 结束, 文件偏移)，进程不同但同一文件的都放在一起
	struct Mmap
	{
		uint64_t start, end, pgoff;
		int pid;
	};
	unordered_map<string, vector<Mmap>> absTokens_;
	unordered_map<int, int> pidOfTid_; // FORK 记录：线程号 -> 进程号
	size_t absTotal_ = 0, absConverted_ = 0;

	// "... PERF_RECORD_MMAP2 pid/tid: [0xSTART(0xLEN) @ PGOFF ...]: prot /path" 或
	// "... PERF_RECORD_MMAP pid/tid: [0xSTART(0xLEN) @ 0xPGOFF]: x /path"
	void loadMmapEvents(const string& file)
	{
		ifstream in(file);
		if (!in)
		{
			cerr << "警告：无法读取 --mmap-events 文件 " << file << "\n";
			return;
		}
		string l;
		while (getline(in, l))
		{
			size_t f = l.find("PERF_RECORD_FORK(");
			int cp = 0, ct = 0, pp = 0, pt = 0;
			if (f != string::npos && sscanf(l.c_str() + f, "PERF_RECORD_FORK(%d:%d):(%d:%d)", &cp, &ct, &pp, &pt) == 4)
			{
				pidOfTid_[ct] = cp;
				continue;
			}
			size_t r = l.find("PERF_RECORD_MMAP");
			size_t b = r == string::npos ? r : l.find('[', r);
			size_t e = b == string::npos ? b : l.find("]: ", b);
			if (e == string::npos)
				continue;
			unsigned long long st = 0, len = 0, off = 0;
			int pid = 0, tid = 0;
			if (sscanf(l.c_str() + b, "[%llx(%llx) @ %llx", &st, &len, &off) != 3 || len == 0 ||
				sscanf(l.c_str() + r, "PERF_RECORD_MMAP%*[2] %d/%d", &pid, &tid) < 1)
				pid = 0;
			if (len == 0)
				continue;
			istringstream is(l.substr(e + 3));
			string prot, path;
			if (!(is >> prot))
				continue;
			getline(is, path);
			path = trim(path);
			if (path.empty() || path[0] != '/' || prot.find('x') == string::npos)
				continue;
			absTokens_[baseName(path)].push_back(Mmap{ st, st + len, off, pid });
		}
	}

	// 文件是 ET_EXEC（地址就是链接地址）：1；ET_DYN：0；不知道：-1（符号目录里没有该文件时，名字带 .so 的按 ET_DYN）
	int isExecFile(const string& lib)
	{
		string abs = matchFile(lib);
		if (!abs.empty())
		{
			unsigned char h[18] = { 0 };
			ifstream f(abs, ios::binary);
			if (f.read((char*)h, sizeof(h)) && memcmp(h, "\x7f" "ELF", 4) == 0)
				return h[16] == 2 && h[17] == 0 ? 1 : 0;
		}
		return lib.find(".so") != string::npos ? 0 : -1;
	}

	// 行中 "thread <名字>(<tid>)" 的线程所在的进程
	set<int> linePids(const string& line) const
	{
		set<int> out;
		for (size_t p = line.find("thread "); p != string::npos; p = line.find("thread ", p + 7))
		{
			size_t c = line.find(')', p), o = c == string::npos ? c : line.rfind('(', c);
			if (o == string::npos || o < p)
				continue;
			string t = line.substr(o + 1, c - o - 1);
			if (t.empty() || t.find_first_not_of("0123456789") != string::npos)
				continue;
			int tid = atoi(t.c_str());
			auto it = pidOfTid_.find(tid);
			out.insert(it != pidOfTid_.end() ? it->second : tid);
		}
		return out;
	}

	// "库@0x运行地址"：所有包含该地址的同一文件的映射换算出的偏移都相同时换成 "库+0x偏移"（库被不同进程映射到
	// 不同地址、同一个运行地址可能对应不同偏移时保留原样）
	string convertAbsTokens(const string& line)
	{
		string out;
		size_t i = 0;
		while (i < line.size())
		{
			size_t p = line.find("@0x", i);
			if (p == string::npos)
			{
				out += line.substr(i);
				break;
			}
			size_t s = p;
			while (s > 0 && isLibChar(line[s - 1]))
				s--;
			size_t h = p + 3, e = h;
			while (e < line.size() && isxdigit((unsigned char)line[e]))
				e++;
			string lib = line.substr(s, p - s);
			auto m = absTokens_.find(lib);
			if (s == p || e == h || m == absTokens_.end())
			{
				out += line.substr(i, h - i);
				i = h;
				continue;
			}
			absTotal_++;
			uint64_t va = strtoull(line.substr(h, e - h).c_str(), nullptr, 16);
			int exec = isExecFile(lib);
			set<uint64_t> offs;
			for (const Mmap& mp : m->second)
				if (va >= mp.start && va < mp.end)
					offs.insert(exec == 1 ? va : va - mp.start + mp.pgoff);
			// 不同进程换算出不同偏移：同一行写了线程（"thread 名字(tid)"，第 8 节的 Where）时只看它所在进程的映射
			if (offs.size() > 1)
			{
				set<int> pids = linePids(line);
				set<uint64_t> own;
				for (const Mmap& mp : m->second)
					if (pids.count(mp.pid) && va >= mp.start && va < mp.end)
						own.insert(exec == 1 ? va : va - mp.start + mp.pgoff);
				if (!own.empty())
					offs.swap(own);
			}
			out += line.substr(i, s - i);
			if (exec >= 0 && offs.size() == 1)
			{
				out += lib + "+0x" + hexStr(*offs.begin());
				absConverted_++;
			}
			else
				out += line.substr(s, e - s);
			i = e;
		}
		return out;
	}

	static string normDir(string d)
	{
		while (d.size() > 1 && d.back() == '/')
			d.pop_back();
		return d;
	}

	// 把符号目录下的绝对路径转成相对路径，交给 root_ = symfs_ 的 Symbolizer
	string toRel(const string& abs) const
	{
		if (startsWith(abs, symfs_))
			return abs.substr(symfs_.size());
		return abs;
	}

	void indexSymfs()
	{
		walk(symfs_);
	}

	void walk(const string& dir)
	{
		DIR* d = opendir(dir.c_str());
		if (!d)
			return;
		struct dirent* e;
		while ((e = readdir(d)))
		{
			string name = e->d_name;
			if (name == "." || name == "..")
				continue;
			string full = dir + "/" + name;
			struct stat st;
			if (lstat(full.c_str(), &st) != 0)
				continue;
			if (S_ISLNK(st.st_mode))
				continue; // 不跟随符号链接，避免环
			if (S_ISDIR(st.st_mode))
				walk(full);
			else if (S_ISREG(st.st_mode))
			{
				index_.emplace(name, full); // 首个为准
				// 符号表包是 <文件>.sym（没有 ELF 本体）：也以去掉 .sym 的名字登记，
				// 指向 getElf 期望的逻辑路径（它会自动补 .sym 读取）
				if (endsWith(name, ".sym"))
					index_.emplace(name.substr(0, name.size() - 4), full.substr(0, full.size() - 4));
			}
		}
		closedir(d);
	}

	// 库基名 -> 符号目录下的文件；允许 .so 版本号不同（libdbus-1.so.3 -> libdbus-1.so.3.19.11）
	string matchFile(const string& lib)
	{
		auto cached = libPath_.find(lib);
		if (cached != libPath_.end())
			return cached->second;
		string res;
		auto it = index_.find(lib);
		if (it != index_.end())
			res = it->second;
		else
		{
			size_t so = lib.find(".so");
			if (so != string::npos)
			{
				string stem = lib.substr(0, so + 3); // "libX.so"
				vector<string> cands;
				for (auto& kv : index_)
					if (kv.first == stem || startsWith(kv.first, stem + "."))
						cands.push_back(kv.second);
				sort(cands.begin(), cands.end());
				for (auto& p : cands)
					if (startsWith(baseName(p), lib)) // 更贴近完整 token 的优先
					{
						res = p;
						break;
					}
				if (res.empty() && !cands.empty())
					res = cands.front();
			}
		}
		libPath_[lib] = res;
		return res;
	}

	// 解析一个 "<库> 偏移" 的函数名（① ③ 共用）
	bool resolveFunc(const string& lib, const string& hex, string& func)
	{
		funcTotal_++;
		string abs = matchFile(lib);
		if (abs.empty())
		{
			missingLibs_.insert(lib);
			return false;
		}
		uint64_t vaddr = strtoull(hex.c_str(), nullptr, 16);
		uint64_t off = 0;
		string name;
		if (sym_.lookupFile(toRel(abs), vaddr, name, off))
		{
			func = name;
			funcNamed_++;
			return true;
		}
		return false;
	}

	// PerfMonitor 报告第 2 节表头的说明（BnReport.cpp）："...; lib+0xoffset is the address in the file,
	// resolve it on the host with addr2line ... or gdb "info symbol"; ..."。替换到下一个 ';' 为止
	static void fixAddressNote(string& l)
	{
		// 第 1 节热点表下的说明
		static const string hotNote = "(user space programs are stripped, only addresses are shown; function names and flame graph: see section 8)";
		size_t h = l.find(hotNote);
		if (h != string::npos)
		{
			l.replace(h, hotNote.size(),
					  "(user space function names are resolved on the host with the symbol table, addresses that could not be "
					  "resolved stay 0x...; call stacks and flame graph: see section 8)");
			return;
		}
		static const string key = "lib+0xoffset is the address in the file";
		size_t p = l.find(key);
		if (p == string::npos)
			return;
		size_t e = l.find(';', p);
		if (e == string::npos)
			e = l.find(')', p);
		if (e == string::npos)
			return;
		l.replace(p, e - p,
				  "function names are resolved on the host with the symbol table, locations that could not be "
				  "resolved stay lib+0xoffset (the address in the file)");
	}

	// 第 2 节每个原因的线程表、位置表和 pthread mutex 说明，与 perf-web 等待报告（线程分布、等待位置、
	// 锁按调用点）重复且更粗略：从 "Main threads and user space locations per reason" 到
	// "Threads that switch most often:" 之前，换成一行指向等待报告。两处都在 ```text 块里，删掉中间的
	// 代码块结束/开始后仍然配对
	static void dropReasonDetails(vector<string>& lines)
	{
		size_t sec = string::npos, a = string::npos, t = string::npos;
		for (size_t i = 0; i < lines.size(); i++)
		{
			if (lines[i].rfind("## ", 0) == 0)
			{
				if (sec != string::npos)
					break;
				if (lines[i].rfind("## 2.", 0) == 0)
					sec = i;
				continue;
			}
			if (sec == string::npos)
				continue;
			if (a == string::npos && lines[i].rfind("Main threads and user space locations per reason", 0) == 0)
				a = i;
			else if (a != string::npos && lines[i] == "Threads that switch most often:")
			{
				t = i;
				break;
			}
		}
		if (a == string::npos || t == string::npos)
			return;
		vector<string> out(lines.begin(), lines.begin() + a);
		out.push_back("Threads and user space call sites per reason, pthread mutex waits by call site: see the wait report "
					  "of perf-web (等待报告, sections 2-4), it has the full call stacks and the waiting time per thread");
		out.push_back("");
		out.insert(out.end(), lines.begin() + t, lines.end());
		lines.swap(out);
	}

	// 第 2 节（Why threads leave the CPU）：每个原因下有一张线程表和一张位置表，原因名 "  [reason]"
	// 原本在 ```text 代码块里，不显眼。改成 "#### reason" 小标题；位置表表头的长说明只在节首说一次
	static void reasonHeadings(vector<string>& lines)
	{
		static const string locHdr = "user space location (function names and call paths: wait report of perf-web, section 8)";
		vector<string> out;
		bool sec2 = false, inText = false;
		size_t blockStart = 0; // out 中当前 ```text 的位置
		for (const string& l : lines)
		{
			if (l.rfind("## ", 0) == 0)
				sec2 = l.rfind("## 2.", 0) == 0;
			if (!sec2)
			{
				out.push_back(l);
				continue;
			}
			if (l.empty() && !out.empty() && out.back().empty()) // 去掉代码块后留下的连续空行
				continue;
			if (!inText && l.rfind("```text", 0) == 0)
			{
				inText = true;
				blockStart = out.size();
				out.push_back(l);
				continue;
			}
			if (inText && l == "```")
			{
				inText = false;
				if (out.size() == blockStart + 1) // 空代码块：去掉
					out.pop_back();
				else
					out.push_back(l);
				continue;
			}
			size_t a = l.find_first_not_of(' ');
			if (inText && a != string::npos && l[a] == '[' && l.back() == ']' && l.size() - a > 2 &&
				l.compare(a, 3, "[!]") != 0)
			{
				// 结束当前代码块（空的就去掉），写小标题，再开一个代码块接住后面的行
				if (out.size() == blockStart + 1)
					out.pop_back();
				else
					out.push_back("```");
				if (!out.empty() && !out.back().empty())
					out.push_back("");
				out.push_back("#### " + l.substr(a + 1, l.size() - a - 2));
				out.push_back("");
				blockStart = out.size();
				out.push_back("```text");
				continue;
			}
			string m = l;
			size_t p = m.find(locHdr);
			if (p != string::npos)
				m.replace(p, locHdr.size(), "user space location");
			else if (inText && m.rfind("Main threads and user space locations per reason (", 0) == 0 && m.size() > 2 &&
					 m.compare(m.size() - 2, 2, "):") == 0)
				m = m.substr(0, m.size() - 2) + "; function names and call paths of each location: wait report of perf-web, section 8):";
			out.push_back(m);
		}
		lines.swap(out);
	}

	// 按 '|' 拆 Markdown 表格行（不拆 "\|"），返回去掉首尾空格的各格；不是表格行时返回空
	static vector<string> splitRow(const string& l)
	{
		vector<string> cells;
		if (l.size() < 2 || l[0] != '|' || l.back() != '|')
			return cells;
		string cur;
		for (size_t i = 1; i < l.size(); i++)
		{
			if (l[i] == '|' && l[i - 1] != '\\')
			{
				size_t x = cur.find_first_not_of(' '), y = cur.find_last_not_of(' ');
				cells.push_back(x == string::npos ? string() : cur.substr(x, y - x + 1));
				cur.clear();
			}
			else
				cur += l[i];
		}
		return cells;
	}

	// 占比表 "| share | … | function (k = kernel) |"（第 1 节热点、第 6 节缺页位置）：同一函数内的不同地址
	// 换成函数名后成了相同的行，合并成一行、占比相加，按占比从大到小重新排序；没有重复行的表不动
	static void mergeShareTables(vector<string>& lines)
	{
		for (size_t i = 0; i + 1 < lines.size(); i++)
		{
			vector<string> h = splitRow(lines[i]);
			if (h.size() < 3 || h[0] != "share" || h.back().rfind("function", 0) != 0)
				continue;
			size_t j = i + 2;
			vector<pair<double, vector<string>>> rows;
			bool ok = true;
			for (; j < lines.size(); j++)
			{
				vector<string> c = splitRow(lines[j]);
				if (c.empty())
					break;
				if (c.size() != h.size() || c[0].empty() || c[0].back() != '%')
				{
					ok = false;
					break;
				}
				rows.emplace_back(atof(c[0].c_str()), vector<string>(c.begin() + 1, c.end()));
			}
			if (!ok || rows.empty())
				continue;
			vector<pair<double, vector<string>>> merged;
			map<vector<string>, size_t> pos;
			for (auto& r : rows)
			{
				auto it = pos.find(r.second);
				if (it == pos.end())
				{
					pos[r.second] = merged.size();
					merged.push_back(r);
				}
				else
					merged[it->second].first += r.first;
			}
			if (merged.size() == rows.size())
			{
				i = j;
				continue;
			}
			stable_sort(merged.begin(), merged.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
			vector<string> out;
			for (auto& r : merged)
			{
				char pct[32];
				snprintf(pct, sizeof(pct), "%.2f%%", r.first);
				string l = string("| ") + pct;
				for (auto& c : r.second)
					l += " | " + c;
				out.push_back(l + " |");
			}
			lines.erase(lines.begin() + i + 2, lines.begin() + j);
			lines.insert(lines.begin() + i + 2, out.begin(), out.end());
			i = i + 2 + out.size();
		}
	}

	// 两列表格 "| 次数 | 位置 |"（第 2 节每个原因的用户态位置）：同一函数内的不同地址换成函数名后
	// 成了相同的行，合并成一行、次数相加，按次数从大到小重新排序
	static bool splitTwoCells(const string& l, string& a, string& b)
	{
		if (l.size() < 2 || l[0] != '|' || l.back() != '|')
			return false;
		size_t m = l.find(" | ", 1);
		if (m == string::npos || l.find(" | ", m + 3) != string::npos)
			return false;
		auto trim = [](string t) {
			size_t x = t.find_first_not_of(' '), y = t.find_last_not_of(' ');
			return x == string::npos ? string() : t.substr(x, y - x + 1);
		};
		a = trim(l.substr(1, m - 1));
		b = trim(l.substr(m + 3, l.size() - 1 - (m + 3)));
		return true;
	}

	static void mergeCountTables(vector<string>& lines)
	{
		vector<string> out;
		size_t i = 0;
		while (i < lines.size())
		{
			// 表格：表头、分隔行（"| ---: | --- |"），然后是数据行
			string h1, h2, s1, s2;
			if (i + 2 < lines.size() && splitTwoCells(lines[i], h1, h2) && splitTwoCells(lines[i + 1], s1, s2) &&
				s1.find("---") != string::npos)
			{
				size_t j = i + 2;
				vector<pair<unsigned long long, string>> rows;
				bool numeric = true;
				string a, b;
				while (j < lines.size() && splitTwoCells(lines[j], a, b))
				{
					if (a.empty() || a.find_first_not_of("0123456789") != string::npos)
						numeric = false;
					rows.emplace_back(numeric ? stoull(a) : 0, b);
					j++;
				}
				if (numeric && !rows.empty())
				{
					vector<pair<unsigned long long, string>> merged;
					unordered_map<string, size_t> pos;
					for (auto& r : rows)
					{
						auto it = pos.find(r.second);
						if (it == pos.end())
						{
							pos[r.second] = merged.size();
							merged.push_back(r);
						}
						else
							merged[it->second].first += r.first;
					}
					stable_sort(merged.begin(), merged.end(),
								[](const auto& x, const auto& y) { return x.first > y.first; });
					out.push_back(lines[i]);
					out.push_back(lines[i + 1]);
					for (auto& r : merged)
						out.push_back("| " + to_string(r.first) + " | " + r.second + " |");
					i = j;
					continue;
				}
			}
			out.push_back(lines[i]);
			i++;
		}
		lines.swap(out);
	}

	// ① 行内所有 "<库>+0x<偏移>" token，解析成功的替换成函数名（解析不了的保留地址）
	string annotateFuncTokens(const string& line)
	{
		string out;
		size_t i = 0;
		while (i < line.size())
		{
			size_t p = line.find("+0x", i);
			if (p == string::npos)
			{
				out += line.substr(i);
				break;
			}
			// 向左取库基名
			size_t s = p;
			while (s > 0 && isLibChar(line[s - 1]))
				s--;
			bool okLib = s < p && (isalpha((unsigned char)line[s]) || line[s] == '_');
			// 相当于 (?<![\w@])：库名前一个字符不是单词字符或 @
			bool boundary = s == 0 || !(isalnum((unsigned char)line[s - 1]) || line[s - 1] == '_' || line[s - 1] == '@');
			size_t h = p + 3, e = h;
			while (e < line.size() && isxdigit((unsigned char)line[e]))
				e++;
			if (!okLib || !boundary || e == h)
			{
				out += line.substr(i, (p + 3) - i); // 原样输出到 "+0x" 之后，继续找
				i = p + 3;
				continue;
			}
			string lib = line.substr(s, p - s);
			string hex = line.substr(h, e - h);
			out += line.substr(i, s - i); // token 之前的内容原样输出
			string func;
			if (resolveFunc(lib, hex, func))
				out += func;
			else
				out += line.substr(s, e - s);
			i = e;
		}
		return out;
	}

	// ③ 列式热点/缺页行 "<库>  .  0x<地址>"（地址在行尾），解析成功替换成函数名
	string annotateHotspot(const string& line)
	{
		static const regex hot(R"(([A-Za-z_][\w.+\-]*)[ \t]+\.[ \t]+0x([0-9A-Fa-f]+)[ \t]*$)");
		smatch m;
		if (!regex_search(line, m, hot))
			return line;
		string func;
		if (!resolveFunc(m[1].str(), m[2].str(), func))
			return line;
		return line.substr(0, m.position(0)) + func;
	}

	// ③ Markdown 表格行 "| … | <库> | . | 0x<地址> |"（第 1 节 CPU hotspots、第 6 节缺页位置），
	// 解析成功把最后一格换成函数名（函数名里的 | 转义）
	string annotateHotspotRow(const string& line)
	{
		static const regex row(
			R"(\|[ \t]*([A-Za-z_][\w.+\-]*)[ \t]*\|[ \t]*\.[ \t]*\|[ \t]*0x([0-9A-Fa-f]+)[ \t]*\|[ \t]*$)");
		smatch m;
		if (!regex_search(line, m, row))
			return line;
		string func;
		if (!resolveFunc(m[1].str(), m[2].str(), func))
			return line;
		string f;
		for (char c : func)
			f += c == '|' ? string("\\|") : string(1, c);
		return line.substr(0, m.position(0)) + "| " + m[1].str() + " | . | " + f + " |";
	}

	// ② 锁行：把裸锁地址解析成全局/静态变量名
	string annotateLock(const string& line, const string& addrHex)
	{
		uint64_t addr = strtoull(addrHex.c_str(), nullptr, 16);
		string note;
		const MapEnt* m = findMap(addr);
		if (!m)
			note = "(not in maps)";
		else if (m->path.empty() || m->path[0] != '/')
			note = "(heap/anon " + (m->path.empty() ? string("mapping") : m->path) + ")";
		else
		{
			string name;
			uint64_t off = 0;
			int rc = sym_.resolveData(m->path, addr, loadBase_[m->path], name, off);
			if (rc == 1)
			{
				note = off ? name + "+0x" + hexStr(off) : name;
				lockNamed_++;
			}
			else if (rc == 0)
				note = "(no symbol in " + baseName(m->path) + ")";
			else
				note = "(no unstripped " + baseName(m->path) + ")";
		}
		string l = line;
		while (!l.empty() && (l.back() == ' ' || l.back() == '\t'))
			l.pop_back();
		return l + "  => " + note;
	}

	const MapEnt* findMap(uint64_t addr) const
	{
		for (const auto& m : maps_)
			if (addr >= m.start && addr < m.end)
				return &m;
		return nullptr;
	}

	void loadMaps(const string& file)
	{
		ifstream in(file);
		if (!in)
		{
			cerr << "警告：无法读取 --maps 文件 " << file << "\n";
			return;
		}
		string line;
		while (getline(in, line))
		{
			istringstream is(line);
			string range, perms, off, dev, inode, path;
			if (!(is >> range >> perms >> off >> dev >> inode))
				continue;
			getline(is, path);
			path = trim(path);
			size_t dash = range.find('-');
			if (dash == string::npos)
				continue;
			try
			{
				MapEnt m;
				m.start = stoull(range.substr(0, dash), nullptr, 16);
				m.end = stoull(range.substr(dash + 1), nullptr, 16);
				m.path = path;
				maps_.push_back(m);
				if (!path.empty() && path[0] == '/')
				{
					auto it = loadBase_.find(path);
					if (it == loadBase_.end() || m.start < it->second)
						loadBase_[path] = m.start;
				}
			}
			catch (...)
			{
			}
		}
	}

	// 定位第 5 节 "Most contended locks" 表的数据行
	void scanLockRows(const vector<string>& lines, unordered_map<size_t, string>& rows)
	{
		static const regex rowRe(R"(^\s+(0x[0-9a-fA-F]+)\s+\S.*$)");
		bool inSec = false, seenHdr = false, gotRow = false;
		for (size_t i = 0; i < lines.size(); i++)
		{
			const string& l = lines[i];
			if (!inSec)
			{
				if (l.find("Most contended locks") != string::npos)
				{
					inSec = true;
					seenHdr = gotRow = false;
				}
				continue;
			}
			if (!seenHdr)
			{
				if (l.find("lock address") != string::npos)
					seenHdr = true;
				continue;
			}
			smatch m;
			if (regex_match(l, m, rowRe))
			{
				gotRow = true;
				rows[i] = m[1].str();
				continue;
			}
			if (gotRow || !trim(l).empty())
				inSec = seenHdr = gotRow = false; // 表结束
		}
	}
};

} // namespace

int resolveReportFile(const Options& opt)
{
	if (opt.symfs.empty())
	{
		cerr << "错误：--resolve-report 需要 --symfs 指定未 strip 的符号目录（锁名另需 --maps）\n";
		return 1;
	}
	ReportResolver r(opt);
	return r.run();
}

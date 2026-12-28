// elf_symbolizer.cpp
#include "elf_symbolizer.h"
#include "string_utils.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <cxxabi.h>
#include <fstream>
#include <sstream>

using namespace std;

namespace
{

// ELF constants (to avoid depending on the system <elf.h>, which makes cross compiling easier)
constexpr uint8_t ELFCLASS32 = 1;
constexpr uint8_t ELFCLASS64 = 2;
constexpr uint8_t ELFDATA2LSB = 1;
constexpr uint32_t PT_LOAD = 1;
constexpr uint32_t SHT_SYMTAB = 2;
constexpr uint32_t SHT_DYNSYM = 11;
constexpr uint8_t STT_OBJECT = 1;
constexpr uint8_t STT_FUNC = 2;
constexpr uint8_t STT_GNU_IFUNC = 10;
constexpr uint16_t SHN_UNDEF = 0;
constexpr uint16_t EM_ARM = 40;

template <typename T> T rd(const vector<char>& b, size_t off)
{
	T v{};
	if (off + sizeof(T) <= b.size())
		memcpy(&v, b.data() + off, sizeof(T));
	return v;
}

bool readAt(ifstream& f, uint64_t off, size_t len, vector<char>& out)
{
	out.assign(len, 0);
	f.clear();
	f.seekg((streamoff)off);
	if (!f)
		return false;
	f.read(out.data(), (streamsize)len);
	return (size_t)f.gcount() == len;
}

string demangle(const string& s)
{
	if (!startsWith(s, "_Z"))
		return s;
	int status = 0;
	char* d = abi::__cxa_demangle(s.c_str(), nullptr, nullptr, &status);
	if (status == 0 && d)
	{
		string r(d);
		free(d);
		return r;
	}
	free(d);
	return s;
}

struct SectionHdr
{
	uint32_t name = 0, type = 0, link = 0;
	uint64_t offset = 0, size = 0, entsize = 0;
};

} // namespace

// ---------------------------------------------------------------------------
// ElfFile
// ---------------------------------------------------------------------------
bool ElfFile::load(const string& path, bool withData)
{
	ifstream f(path, ios::binary);
	if (!f)
		return false;

	vector<char> eh;
	if (!readAt(f, 0, 64, eh))
	{
		// The 32-bit ELF header is only 52 bytes, allow reading less than 64 bytes for very small files
		if (!readAt(f, 0, 52, eh))
			return false;
	}
	if (memcmp(eh.data(),
			"\x7f"
			"ELF",
			4) != 0)
		return false;
	uint8_t cls = (uint8_t)eh[4];
	if ((uint8_t)eh[5] != ELFDATA2LSB)
		return false; // Only little endian is supported (ARM/x86 are both little endian)
	bool is64 = cls == ELFCLASS64;
	if (!is64 && cls != ELFCLASS32)
		return false;

	type_ = rd<uint16_t>(eh, 16);
	uint16_t machine = rd<uint16_t>(eh, 18);
	uint64_t phoff, shoff;
	uint16_t phentsize, phnum, shentsize, shnum;
	if (is64)
	{
		phoff = rd<uint64_t>(eh, 32);
		shoff = rd<uint64_t>(eh, 40);
		phentsize = rd<uint16_t>(eh, 54);
		phnum = rd<uint16_t>(eh, 56);
		shentsize = rd<uint16_t>(eh, 58);
		shnum = rd<uint16_t>(eh, 60);
	}
	else
	{
		phoff = rd<uint32_t>(eh, 28);
		shoff = rd<uint32_t>(eh, 32);
		phentsize = rd<uint16_t>(eh, 42);
		phnum = rd<uint16_t>(eh, 44);
		shentsize = rd<uint16_t>(eh, 46);
		shnum = rd<uint16_t>(eh, 48);
	}

	// Program headers: record the PT_LOAD segments, used for file offset -> link address
	vector<char> ph;
	if (phnum && readAt(f, phoff, (size_t)phentsize * phnum, ph))
	{
		for (uint16_t i = 0; i < phnum; i++)
		{
			size_t o = (size_t)i * phentsize;
			uint32_t ptype = rd<uint32_t>(ph, o);
			if (ptype != PT_LOAD)
				continue;
			Segment s;
			if (is64)
			{
				s.offset = rd<uint64_t>(ph, o + 8);
				s.vaddr = rd<uint64_t>(ph, o + 16);
				s.filesz = rd<uint64_t>(ph, o + 32);
			}
			else
			{
				s.offset = rd<uint32_t>(ph, o + 4);
				s.vaddr = rd<uint32_t>(ph, o + 8);
				s.filesz = rd<uint32_t>(ph, o + 16);
			}
			loads_.push_back(s);
		}
	}

	// Section headers: find .symtab, or .dynsym when missing
	vector<char> sh;
	if (!shnum || !readAt(f, shoff, (size_t)shentsize * shnum, sh))
		return !loads_.empty();
	vector<SectionHdr> secs(shnum);
	for (uint16_t i = 0; i < shnum; i++)
	{
		size_t o = (size_t)i * shentsize;
		SectionHdr& s = secs[i];
		s.name = rd<uint32_t>(sh, o);
		s.type = rd<uint32_t>(sh, o + 4);
		if (is64)
		{
			s.offset = rd<uint64_t>(sh, o + 24);
			s.size = rd<uint64_t>(sh, o + 32);
			s.link = rd<uint32_t>(sh, o + 40);
			s.entsize = rd<uint64_t>(sh, o + 56);
		}
		else
		{
			s.offset = rd<uint32_t>(sh, o + 16);
			s.size = rd<uint32_t>(sh, o + 20);
			s.link = rd<uint32_t>(sh, o + 24);
			s.entsize = rd<uint32_t>(sh, o + 36);
		}
	}
	int symIdx = -1;
	for (int i = 0; i < (int)secs.size(); i++)
		if (secs[i].type == SHT_SYMTAB)
		{
			symIdx = i;
			fromSymtab_ = true;
			break;
		}
	if (symIdx < 0)
		for (int i = 0; i < (int)secs.size(); i++)
			if (secs[i].type == SHT_DYNSYM)
			{
				symIdx = i;
				break;
			}
	if (symIdx < 0)
		return true; // No symbol table at all, still usable for address conversion

	const SectionHdr& st = secs[symIdx];
	if (st.link >= secs.size())
		return true;
	const SectionHdr& str = secs[st.link];
	vector<char> symData, strData;
	if (!readAt(f, st.offset, (size_t)st.size, symData))
		return true;
	if (!readAt(f, str.offset, (size_t)str.size, strData))
		return true;

	size_t ent = st.entsize ? (size_t)st.entsize : (is64 ? 24 : 16);
	size_t n = symData.size() / ent;
	syms_.reserve(n);
	for (size_t i = 0; i < n; i++)
	{
		size_t o = i * ent;
		uint32_t nameOff;
		uint64_t value, size;
		uint8_t info;
		uint16_t shndx;
		if (is64)
		{
			nameOff = rd<uint32_t>(symData, o);
			info = (uint8_t)symData[o + 4];
			shndx = rd<uint16_t>(symData, o + 6);
			value = rd<uint64_t>(symData, o + 8);
			size = rd<uint64_t>(symData, o + 16);
		}
		else
		{
			nameOff = rd<uint32_t>(symData, o);
			value = rd<uint32_t>(symData, o + 4);
			size = rd<uint32_t>(symData, o + 8);
			info = (uint8_t)symData[o + 12];
			shndx = rd<uint16_t>(symData, o + 14);
		}
		uint8_t stype = info & 0xf;
		bool isFunc = (stype == STT_FUNC || stype == STT_GNU_IFUNC);
		bool isData = withData && stype == STT_OBJECT && size > 0; // Global variables such as locks always have a size
		if ((!isFunc && !isData) || shndx == SHN_UNDEF || value == 0)
			continue;
		if (nameOff >= strData.size())
			continue;
		const char* nm = strData.data() + nameOff;
		size_t len = strnlen(nm, strData.size() - nameOff);
		if (len == 0 || nm[0] == '$')
			continue; // Skip ARM mapping symbols $a/$t/$d
		ElfSymbol s;
		s.addr = (isFunc && machine == EM_ARM) ? (value & ~1ULL) : value; // The lowest bit of Thumb function addresses is 1
		s.size = size;
		s.bind = (uint8_t)(info >> 4);
		s.name = stripVersion(demangle(string(nm, len)));
		(isFunc ? syms_ : data_).push_back(std::move(s));
	}
	sortSymbols();
	sortData();
	return true;
}

// Which name to choose when one address has several names (aliases), same as perf's choose_best_symbol:
// has a size > not WEAK > GLOBAL > fewer leading underscores > longer name
static bool betterSymbol(const ElfSymbol& a, const ElfSymbol& b)
{
	if ((a.size > 0) != (b.size > 0))
		return a.size > 0;
	if ((a.bind == 2) != (b.bind == 2))
		return b.bind == 2;
	if ((a.bind == 1) != (b.bind == 1))
		return a.bind == 1;
	size_t ua = a.name.find_first_not_of('_'), ub = b.name.find_first_not_of('_');
	ua = ua == string::npos ? a.name.size() : ua;
	ub = ub == string::npos ? b.name.size() : ub;
	if (ua != ub)
		return ua < ub;
	return a.name.size() > b.name.size();
}

void ElfFile::sortSymbols()
{
	sort(syms_.begin(), syms_.end(),
		[](const ElfSymbol& a, const ElfSymbol& b)
		{
			if (a.addr != b.addr)
				return a.addr < b.addr;
			return betterSymbol(a, b);
		});
	// Keep only one per address (the first one in betterSymbol order)
	syms_.erase(
		unique(syms_.begin(), syms_.end(), [](const ElfSymbol& a, const ElfSymbol& b) { return a.addr == b.addr; }),
		syms_.end());
}

void ElfFile::sortData()
{
	sort(data_.begin(), data_.end(),
		[](const ElfSymbol& a, const ElfSymbol& b)
		{
			if (a.addr != b.addr)
				return a.addr < b.addr;
			return betterSymbol(a, b);
		});
	data_.erase(
		unique(data_.begin(), data_.end(), [](const ElfSymbol& a, const ElfSymbol& b) { return a.addr == b.addr; }),
		data_.end());
}

const ElfSymbol* ElfFile::lookupData(uint64_t vaddr) const
{
	if (data_.empty())
		return nullptr;
	auto it = upper_bound(data_.begin(), data_.end(), vaddr,
		[](uint64_t a, const ElfSymbol& s) { return a < s.addr; });
	if (it == data_.begin())
		return nullptr;
	--it;
	// Data symbols all have a size, the address must fall within [addr, addr+size)
	return (it->size > 0 && vaddr < it->addr + it->size) ? &*it : nullptr;
}

// Symbol table file format (generated by export_syms.sh):
//   #perf-sym 1
//   type 3 / machine 40 / md5 <md5> / load <offset> <addr> <size> (hexadecimal) / symtab 1|0
//   <addr (hex)> <size (decimal or 0x)> <binding G/W/L> <name> (the name of a PLT entry is <function>@plt)
bool ElfFile::loadSym(const string& path)
{
	ifstream f(path);
	string line;
	if (!f || !getline(f, line) || !startsWith(line, "#perf-sym"))
		return false;
	uint16_t machine = 0;
	while (getline(f, line))
	{
		if (line.empty() || line[0] == '#')
			continue;
		istringstream is(line);
		string a, b;
		if (!(is >> a >> b))
			continue;
		try
		{
			if (a == "type")
				type_ = (uint16_t)stoul(b);
			else if (a == "machine")
				machine = (uint16_t)stoul(b);
			else if (a == "symtab")
				fromSymtab_ = b == "1";
			else if (a == "load")
			{
				string c, d;
				if (!(is >> c >> d))
					continue;
				Segment s;
				s.offset = stoull(b, nullptr, 16);
				s.vaddr = stoull(c, nullptr, 16);
				s.filesz = stoull(d, nullptr, 16);
				loads_.push_back(s);
			}
			else if (a == "md5")
				continue;
			else if (a == "data")
			{
				// Data symbol: data <addr> <size> <binding> <name> (b is already the address)
				string sz, bind, nm;
				if (!(is >> sz >> bind))
					continue;
				getline(is, nm);
				nm = trim(nm);
				uint64_t value = stoull(b, nullptr, 16);
				if (nm.empty() || nm[0] == '$' || value == 0)
					continue;
				ElfSymbol s;
				s.addr = value; // Data addresses have no Thumb bit
				s.size = stoull(sz, nullptr, 0);
				s.bind = bind == "L" ? 0 : bind == "W" ? 2 : 1;
				s.name = demangle(stripVersion(nm));
				data_.push_back(std::move(s));
			}
			else
			{
				string bind, nm;
				is >> bind;
				getline(is, nm);
				nm = trim(nm);
				uint64_t value = stoull(a, nullptr, 16);
				if (nm.empty() || nm[0] == '$' || value == 0)
					continue;
				ElfSymbol s;
				s.addr = (machine == EM_ARM) ? (value & ~1ULL) : value;
				s.size = stoull(b, nullptr, 0);
				s.bind = bind == "L" ? 0 : bind == "W" ? 2 : 1;
				// Remove @version / @plt first, then demangle (_Z...@plt cannot be demangled directly)
				s.name = demangle(stripVersion(nm));
				syms_.push_back(std::move(s));
			}
		}
		catch (...)
		{
		}
	}
	if (loads_.empty())
		return false;
	fromSymFile_ = true;
	sortSymbols();
	sortData();
	return true;
}

bool ElfFile::offsetToVaddr(uint64_t off, uint64_t& vaddr) const
{
	for (const auto& s : loads_)
	{
		if (off >= s.offset && off < s.offset + s.filesz)
		{
			vaddr = off - s.offset + s.vaddr;
			return true;
		}
	}
	return false;
}

const ElfSymbol* ElfFile::lookup(uint64_t vaddr) const
{
	if (syms_.empty())
		return nullptr;
	auto it = upper_bound(syms_.begin(), syms_.end(), vaddr, [](uint64_t a, const ElfSymbol& s) { return a < s.addr; });
	if (it == syms_.begin())
		return nullptr;
	--it;
	if (it->size > 0)
		return vaddr < it->addr + it->size ? &*it : nullptr;
	// No size information: assume it extends to the next symbol, but not past the load segment containing the symbol
	// (when frame pointer unwinding goes wrong the address can fall into the data segment, it must not be attributed to the last function of the code segment such as _fini)
	auto next = it + 1;
	if (next != syms_.end() && vaddr >= next->addr)
		return nullptr;
	for (const auto& seg : loads_)
		if (it->addr >= seg.vaddr && it->addr < seg.vaddr + seg.filesz)
			return vaddr < seg.vaddr + seg.filesz ? &*it : nullptr;
	return &*it;
}

// ---------------------------------------------------------------------------
// Symbolizer
// ---------------------------------------------------------------------------
void Symbolizer::addMapping(const Mapping& m)
{
	if (m.path.empty() || m.path[0] != '/')
		return; // Only handle file mappings
	maps_[m.path].push_back(m);
	mappingCount_++;
}

// Example:
// ApplicationServ  0  0.000000: PERF_RECORD_MMAP2 3575/3575: [0xb04000(0x733000) @ 0 b3:02 934 354382]: r-xp
// /opt/ApplicationServices/ApplicationServices ApplicationServ  0  0.000000: PERF_RECORD_MMAP 3575/3575:
// [0xb04000(0x733000) @ 0]: x /opt/xxx
bool Symbolizer::parseMmapLine(const string& line)
{
	size_t p = line.find("PERF_RECORD_MMAP");
	if (p == string::npos)
		return false;
	try
	{
		size_t sp = line.find(' ', p);
		if (sp == string::npos)
			return true;
		string rest = trim(line.substr(sp + 1));
		// pid/tid:
		Mapping m;
		size_t colon = rest.find(':');
		if (colon != string::npos)
		{
			string pt = rest.substr(0, colon);
			size_t slash = pt.find('/');
			m.pid = stoi(slash == string::npos ? pt : pt.substr(0, slash));
		}
		size_t lb = rest.find('['), lp = rest.find('(', lb), rp = rest.find(')', lp);
		size_t at = rest.find('@', rp), rb = rest.find(']', at);
		if (lb == string::npos || lp == string::npos || rp == string::npos || at == string::npos || rb == string::npos)
			return true;
		m.start = stoull(rest.substr(lb + 1, lp - lb - 1), nullptr, 0);
		uint64_t len = stoull(rest.substr(lp + 1, rp - lp - 1), nullptr, 0);
		m.end = m.start + len;
		istringstream pg(rest.substr(at + 1, rb - at - 1));
		string pgoff;
		pg >> pgoff;
		m.pgoff = stoull(pgoff, nullptr, 0);
		// "]: r-xp /path" or "]: x /path"
		string tail = trim(rest.substr(rb + 1));
		if (!tail.empty() && tail[0] == ':')
			tail = trim(tail.substr(1));
		size_t ps = tail.find(' ');
		if (ps == string::npos)
			return true;
		string perms = tail.substr(0, ps);
		m.path = trim(tail.substr(ps + 1));
		if (perms.find('x') == string::npos)
			return true; // Only executable mappings matter
		addMapping(m);
	}
	catch (...)
	{
	}
	return true;
}

// /proc/PID/maps: b6e00000-b6f2a000 r-xp 00000000 b3:02 1234   /lib/arm-linux-gnueabihf/libc-2.30.so
bool Symbolizer::addMapsLine(const string& line, int pid)
{
	istringstream is(line);
	string range, perms, off, dev, inode, path;
	if (!(is >> range >> perms >> off >> dev >> inode))
		return false;
	getline(is, path);
	path = trim(path);
	if (perms.find('x') == string::npos)
		return false;
	size_t dash = range.find('-');
	if (dash == string::npos)
		return false;
	try
	{
		Mapping m;
		m.start = stoull(range.substr(0, dash), nullptr, 16);
		m.end = stoull(range.substr(dash + 1), nullptr, 16);
		m.pgoff = stoull(off, nullptr, 16);
		m.pid = pid;
		m.path = path;
		addMapping(m);
		return true;
	}
	catch (...)
	{
	}
	return false;
}

string Symbolizer::fileAt(uint64_t ip) const
{
	for (const auto& p : maps_)
		for (const auto& m : p.second)
			if (ip >= m.start && ip < m.end)
				return m.path;
	return "";
}

bool Symbolizer::loadMapsFile(const string& file, int pid)
{
	ifstream in(file);
	if (!in)
		return false;
	string line;
	while (getline(in, line))
		addMapsLine(line, pid);
	return true;
}

ElfFile* Symbolizer::getElf(const string& path)
{
	auto it = cache_.find(path);
	if (it != cache_.end())
		return it->second.get();
	auto ef = std::make_unique<ElfFile>();
	ElfFile* r = nullptr;
	if (ef->load(root_ + path, loadData_))
		r = ef.get();
	else if (!root_.empty())
	{
		// When the symbol directory has no ELF file, look for <file>.sym exported by export_syms.sh.
		// On the board glibc etc. are in /lib/arm-linux-gnueabihf/ (multiarch directory), in the symbol table package they are in /usr/lib/:
		// when the original path is not found, look for the file name under /usr/lib and /lib
		vector<string> cands{path};
		size_t slash = path.rfind('/');
		if (slash != string::npos && (path.compare(0, 5, "/lib/") == 0 || path.compare(0, 9, "/usr/lib/") == 0))
		{
			string base = path.substr(slash + 1);
			for (const char* dir : {"/usr/lib/", "/lib/"})
				if (dir + base != path)
					cands.push_back(dir + base);
		}
		for (const auto& c : cands)
		{
			ef = std::make_unique<ElfFile>();
			if ((c != path && ef->load(root_ + c, loadData_)) || ef->loadSym(root_ + c + ".sym"))
			{
				r = ef.get();
				break;
			}
		}
	}
	cache_[path] = r ? std::move(ef) : nullptr;
	return r;
}

bool Symbolizer::toVaddr(uint64_t ip, const string& dso, int pid, uint64_t& vaddr)
{
	if (dso.empty() || dso[0] != '/')
		return false;
	ElfFile* ef = getElf(dso);
	if (!ef)
		return false;
	const Mapping* hit = nullptr;
	auto mit = maps_.find(dso);
	if (mit != maps_.end())
	{
		for (const auto& m : mit->second)
		{
			if (ip < m.start || ip >= m.end)
				continue;
			if (!hit || (pid >= 0 && m.pid == pid))
				hit = &m;
			if (pid >= 0 && m.pid == pid)
				break;
		}
	}
	if (hit)
		return ef->offsetToVaddr(ip - hit->start + hit->pgoff, vaddr);
	if (ef->isExecutable())
	{
		vaddr = ip;
		return true;
	}
	return false;
}

bool Symbolizer::lookupFile(const string& path, uint64_t vaddr, string& name, uint64_t& offset)
{
	ElfFile* ef = getElf(path);
	if (!ef)
		return false;
	const ElfSymbol* s = ef->lookup(vaddr);
	if (!s)
		return false;
	name = s->name;
	offset = vaddr - s->addr;
	return true;
}

int Symbolizer::resolveData(const string& path, uint64_t runtimeAddr, uint64_t loadBase, string& name,
							uint64_t& offset)
{
	ElfFile* ef = getElf(path);
	if (!ef)
		return -1;
	// ET_EXEC: runtime address is the link address; ET_DYN (PIE/.so): subtract the load base
	uint64_t vaddr = ef->isExecutable() ? runtimeAddr : runtimeAddr - loadBase;
	const ElfSymbol* s = ef->lookupData(vaddr);
	if (!s)
		return 0;
	name = s->name;
	offset = vaddr - s->addr;
	return 1;
}

bool Symbolizer::resolve(uint64_t ip, const string& dso, int pid, string& name)
{
	if (dso.empty() || dso[0] != '/')
	{
		failed_++;
		return false;
	}
	ElfFile* ef = getElf(dso);
	if (!ef)
	{
		failed_++;
		return false;
	}

	// 1. Find the mapping that contains the address (the same library may be mapped in several processes, prefer a pid match)
	const Mapping* hit = nullptr;
	auto mit = maps_.find(dso);
	if (mit != maps_.end())
	{
		for (const auto& m : mit->second)
		{
			if (ip < m.start || ip >= m.end)
				continue;
			if (!hit || (pid >= 0 && m.pid == pid))
				hit = &m;
			if (pid >= 0 && m.pid == pid)
				break;
		}
	}

	uint64_t vaddr = 0;
	bool ok = false;
	if (hit)
	{
		uint64_t fileOff = ip - hit->start + hit->pgoff;
		ok = ef->offsetToVaddr(fileOff, vaddr);
	}
	else if (ef->isExecutable())
	{
		vaddr = ip; // Non-PIE program: runtime address is the link address
		ok = true;
	}
	if (!ok)
	{
		failed_++;
		return false;
	}

	const ElfSymbol* s = ef->lookup(vaddr);
	if (!s)
	{
		failed_++;
		return false;
	}
	name = s->name;
	resolved_++;
	return true;
}

vector<string> Symbolizer::filesOnlyDynsym() const
{
	vector<string> v;
	for (auto& p : cache_)
		if (p.second && !p.second->fromSymtab())
			v.push_back(p.first);
	sort(v.begin(), v.end());
	return v;
}

vector<string> Symbolizer::filesUnreadable() const
{
	vector<string> v;
	for (auto& p : cache_)
		if (!p.second)
			v.push_back(p.first);
	sort(v.begin(), v.end());
	return v;
}

// elf_symbolizer.h - read ELF symbol tables and resolve runtime addresses to function names
//
// Purpose: perf on the board has no libelf, perf script can only print "address [unknown] (library path)".
// This module uses the memory maps of the process (PERF_RECORD_MMAP/MMAP2 events or /proc/PID/maps)
// to convert a runtime address to the link address in the ELF file, then looks it up in .symtab (or .dynsym when missing) to get the function name.
//
// Conversion:
//   file offset  = runtime address - mapping start address + file offset of the mapping (pgoff)
//   link address = file offset - p_offset of the PT_LOAD segment + p_vaddr of that segment
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

struct ElfSymbol
{
	uint64_t addr = 0; // Link address (lowest bit cleared for ARM Thumb functions)
	uint64_t size = 0;
	std::string name; // Demangled function name
	uint8_t bind = 1; // 0 = LOCAL, 1 = GLOBAL, 2 = WEAK (used to choose when one address has several names)
};

// Symbol table and load segments of one ELF file
class ElfFile
{
  public:
	// Read the file, supports 32/64-bit little-endian ELF; returns false on failure.
	// When withData is true, data symbols (STT_OBJECT, .data/.bss global variables) are read as well,
	// used to resolve lock addresses to global variable names; off by default, so it adds no cost to function symbol resolution
	bool load(const std::string& path, bool withData = false);

	// Read the symbol table file <file>.sym (exported by export_syms.sh during the G4 build: PT_LOAD segments, function symbols,
	// and data symbols in "data" lines, used for lock names); returns false on failure
	bool loadSym(const std::string& path);

	// File offset -> link address
	bool offsetToVaddr(uint64_t off, uint64_t& vaddr) const;

	// Find a function by link address, returns nullptr when not found
	const ElfSymbol* lookup(uint64_t vaddr) const;

	// Find a data symbol (global/static variable, needs load(path, true)) by link address, returns nullptr when not found
	const ElfSymbol* lookupData(uint64_t vaddr) const;

	bool isExecutable() const { return type_ == 2; } // ET_EXEC: non-PIE program, runtime address is the link address
	bool fromSymtab() const { return fromSymtab_; }	 // false means only the dynamic symbol table exists (stripped)
	bool fromSymFile() const { return fromSymFile_; } // From a .sym symbol table file
	size_t symbolCount() const { return syms_.size(); }

  private:
	struct Segment
	{
		uint64_t offset, filesz, vaddr;
	};
	std::vector<Segment> loads_;
	std::vector<ElfSymbol> syms_; // Function symbols, sorted by address
	std::vector<ElfSymbol> data_; // Data symbols (global/static variables), sorted by address
	uint16_t type_ = 0;
	bool fromSymtab_ = false;
	bool fromSymFile_ = false;

	void sortSymbols();
	void sortData();
};

// One executable memory mapping
struct Mapping
{
	uint64_t start = 0, end = 0, pgoff = 0;
	int pid = -1;
	std::string path;
};

// Address resolver: keeps the memory maps and a cache of ELF files
class Symbolizer
{
  public:
	// root: file path prefix, like perf's --symfs; empty when resolving directly on the board
	explicit Symbolizer(std::string root = "") : root_(std::move(root)) {}

	// Parse PERF_RECORD_MMAP / MMAP2 lines of perf script, returns true for a mapping line
	bool parseMmapLine(const std::string& line);

	// Read a file in /proc/PID/maps format
	bool loadMapsFile(const std::string& file, int pid = -1);

	// Add one mapping in /proc/PID/maps format (only executable mappings are kept), returns true for an executable mapping
	bool addMapsLine(const std::string& line, int pid = -1);

	// File containing the address (any known file mapping contains it), returns an empty string when not found. Used for frames whose library is [unknown] in perf script:
	// when perf record times out reading the target process maps (--proc-map-timeout) there are no mapping records for the library, --maps fills them in
	std::string fileAt(uint64_t ip) const;

	// Resolve an address: dso is the library path in parentheses in perf script, pass -1 when pid is unknown
	bool resolve(uint64_t ip, const std::string& dso, int pid, std::string& name);

	// Address conversion only: runtime address -> link address in the file (no symbol table needed)
	bool toVaddr(uint64_t ip, const std::string& dso, int pid, uint64_t& vaddr);

	// Look up the function name by link address in the given file, offset is the offset from the function start
	bool lookupFile(const std::string& path, uint64_t vaddr, std::string& name, uint64_t& offset);

	// Whether data symbols are read as well when reading an ELF (see withData of ElfFile::load)
	void setLoadData(bool b) { loadData_ = b; }

	// Resolve data addresses such as locks to global/static variable names. runtimeAddr is the runtime address in the process,
	// loadBase is the lowest mapping start of the file in maps (load base of ET_DYN; ignored for ET_EXEC).
	// Returns 1 = variable resolved, 0 = no data symbol in the file covers the address, -1 = the file cannot be opened
	int resolveData(const std::string& path, uint64_t runtimeAddr, uint64_t loadBase, std::string& name,
					uint64_t& offset);

	size_t mappingCount() const { return mappingCount_; }
	size_t resolvedFrames() const { return resolved_; }
	size_t failedFrames() const { return failed_; }

	// Files that were resolved but have only the dynamic symbol table, or could not be opened (for report hints)
	std::vector<std::string> filesOnlyDynsym() const;
	std::vector<std::string> filesUnreadable() const;

  private:
	std::string root_;
	std::unordered_map<std::string, std::vector<Mapping>> maps_;	  // Indexed by library path
	std::unordered_map<std::string, std::unique_ptr<ElfFile>> cache_; // nullptr means reading failed
	size_t mappingCount_ = 0, resolved_ = 0, failed_ = 0;
	bool loadData_ = false; // Whether getElf also reads data symbols when reading an ELF

	void addMapping(const Mapping& m);
	ElfFile* getElf(const std::string& path);
};

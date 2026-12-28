// input_parser.h - parse perf script output and folded stacks
#pragma once

#include <istream>
#include <string>
#include <unordered_set>

#include "dataset.h"
#include "options.h"

class Symbolizer;

class InputParser
{
  public:
	// When sym is not null, user space addresses that perf did not resolve are resolved through the ELF symbol table
	explicit InputParser(const Options& opt, Symbolizer* sym = nullptr);

	// Detect the format automatically, returns "script" or "folded"; rewinds the stream to the start after reading
	static std::string detectFormat(std::istream& in);

	// Parse with the given format, returns true when samples were parsed
	bool parse(std::istream& in, const std::string& format, Dataset& ds) const;

	bool parsePerfScript(std::istream& in, Dataset& ds) const;
	bool parseFolded(std::istream& in, Dataset& ds) const;

  private:
	const Options& opt_;
	Symbolizer* sym_;
	std::unordered_set<int> mapsTids_; // --maps-threads: the --maps mappings are used only for these threads

	void addStack(Dataset& ds, const std::string& comm, std::vector<Frame>& leafFirst, double w) const;
	static Frame parseFrameLine(const std::string& line);
	static bool isTimestampTok(const std::string& t);
	static bool isPidTok(const std::string& t);
};

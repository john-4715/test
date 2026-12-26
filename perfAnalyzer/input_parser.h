// input_parser.h - 解析 perf script 输出和折叠栈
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
	// sym 不为空时，perf 未解析的用户态地址会通过 ELF 符号表解析
	explicit InputParser(const Options& opt, Symbolizer* sym = nullptr);

	// 自动识别格式，返回 "script" 或 "folded"；读取后会把流复位到开头
	static std::string detectFormat(std::istream& in);

	// 按指定格式解析，成功解析到样本返回 true
	bool parse(std::istream& in, const std::string& format, Dataset& ds) const;

	bool parsePerfScript(std::istream& in, Dataset& ds) const;
	bool parseFolded(std::istream& in, Dataset& ds) const;

  private:
	const Options& opt_;
	Symbolizer* sym_;
	std::unordered_set<int> mapsTids_; // --maps-threads：--maps 的映射只用于这些线程

	void addStack(Dataset& ds, const std::string& comm, std::vector<Frame>& leafFirst, double w) const;
	static Frame parseFrameLine(const std::string& line);
	static bool isTimestampTok(const std::string& t);
	static bool isPidTok(const std::string& t);
};

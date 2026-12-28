// addr_resolver.h - convert the address list exported by --addr-list to function names (used on the host)
#pragma once

#include "options.h"

// Reads the address list given by opt.resolveAddrs, looks up function names in the unstripped files under opt.symfs,
// and prints two tables: by address and by function. Returns the process exit code.
int resolveAddrList(const Options& opt);

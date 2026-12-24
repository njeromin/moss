#pragma once

#include <mlibc/sysdep-signatures.hpp>

namespace mlibc {

// What this system implements. mlibc reports ENOSYS for most of the rest.
struct OsSysdepTags :
	LibcPanic, LibcLog, Exit,
	// Memory
	AnonAllocate, AnonFree, VmMap, VmUnmap,
	// Threads
	TpSet, FutexWait, FutexWake, PrepareStack, Clone, ThreadExit, Yield,
	// Processes and signals
	GetPid, Tgkill, Kill, Sigaction, Sigprocmask, Sysconf,
	// Time
	ClockGet, ClockGetres, Sleep,
	// Entropy
	GetEntropy,
	// Files
	Open, Openat, Read, Write, Pread, Pwrite, Ftruncate, Mkdir, Mkdirat, Rmdir, Unlinkat,
	Rename, Renameat, Fsync, Fdatasync, Sync, Seek, Close, Isatty, Stat, Access,
	Dup, Dup2, Fcntl, OpenDir, ReadEntries, GetCwd, Chdir, Fchdir
{};

template<typename Tag>
using Sysdeps = SysdepOf<OsSysdepTags, Tag>;

struct SysdepTraits {
	static constexpr bool usesRtNetlink = false;
};

} // namespace mlibc

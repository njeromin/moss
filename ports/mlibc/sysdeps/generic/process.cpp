#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>
#include <frg/mutex.hpp>
#include <mlibc/all-sysdeps.hpp>
#include <mlibc/lock.hpp>
#include <mlibc/os.hpp>

namespace {

// There are no process IDs, and no signals between processes. A program can still
// signal itself, which is how abort() ends it.
constexpr pid_t own_pid = 1;
constexpr int signal_count = 65;

constinit FutexLock signal_lock;
struct sigaction actions[signal_count];
// For the whole process rather than for each thread.
uint64_t blocked;
uint64_t pending;

uint64_t to_bits(const sigset_t *set) {
	uint64_t bits = 0;
	for (int sig = 1; sig < signal_count; sig++) {
		if (sigismember(set, sig))
			bits |= uint64_t{1} << (sig - 1);
	}
	return bits;
}

bool is_ignored_by_default(int sig) {
	return sig == SIGCHLD || sig == SIGURG || sig == SIGWINCH || sig == SIGCONT;
}

// Run the handler on this thread, or do what happens without one.
int deliver(int sig) {
	struct sigaction action;
	{
		frg::unique_lock guard{signal_lock};
		uint64_t bit = uint64_t{1} << (sig - 1);
		if ((blocked & bit) && sig != SIGKILL) {
			pending |= bit;
			return 0;
		}
		pending &= ~bit;
		action = actions[sig];
		if (action.sa_flags & SA_RESETHAND)
			actions[sig] = {};
	}
	if (action.sa_handler == SIG_IGN)
		return 0;
	if (action.sa_handler == SIG_DFL) {
		if (!is_ignored_by_default(sig))
			sys_process_exit(128 + sig);
		return 0;
	}
	if (action.sa_flags & SA_SIGINFO) {
		siginfo_t info = {};
		info.si_signo = sig;
		action.sa_sigaction(sig, &info, nullptr);
	} else {
		action.sa_handler(sig);
	}
	return 0;
}

} // namespace

namespace os {

int from_syscall(int error) {
	switch (error) {
		case SYS_OK: return 0;
		case SYS_ERR_INVALID_CAP: return EBADF;
		case SYS_ERR_RIGHTS: return EACCES;
		case SYS_ERR_NO_MEM: return ENOMEM;
		case SYS_ERR_ALREADY_MAPPED: return EEXIST;
		case SYS_ERR_NO_SLOT: return EMFILE;
		case SYS_ERR_NOT_FOUND: return ENOENT;
		case SYS_ERR_PEER_CLOSED: return EPIPE;
		case SYS_ERR_WOULD_BLOCK: return EAGAIN;
		case SYS_ERR_TIMED_OUT: return ETIMEDOUT;
		case SYS_ERR_UNSUPPORTED: return ENOTSUP;
		case SYS_ERR_BUSY: return EBUSY;
		default: return EINVAL;
	}
}

} // namespace os

namespace mlibc {

void Sysdeps<LibcLog>::operator()(const char *message) {
	size_t length = strlen(message);
	if (!os::console_write(message, length) && !os::console_write("\n", 1))
		return;
	// Without a console, the kernel's has to do.
	_syscall2(SYSCALL_DEBUG_LOG, reinterpret_cast<long>(message),
			length < DEBUG_LOG_MAX_BYTES ? length : DEBUG_LOG_MAX_BYTES, nullptr);
}

void Sysdeps<LibcPanic>::operator()() {
	sysdep<LibcLog>("mlibc: panic");
	sys_process_exit(128 + SIGABRT);
}

void Sysdeps<Exit>::operator()(int status) {
	sys_process_exit(status);
}

void Sysdeps<Yield>::operator()() {
	sys_yield();
}

int Sysdeps<TpSet>::operator()(void *pointer) {
	asm volatile("mv tp, %0" : : "r"(pointer));
	return 0;
}

int Sysdeps<FutexWait>::operator()(int *pointer, int expected, const struct timespec *time) {
	return os::from_syscall(sys_futex_wait(reinterpret_cast<uint32_t *>(pointer),
			static_cast<uint32_t>(expected), os::to_timeout(time)));
}

int Sysdeps<FutexWake>::operator()(int *pointer, bool all) {
	return os::from_syscall(sys_futex_wake(reinterpret_cast<uint32_t *>(pointer),
			all ? FUTEX_WAKE_ALL : 1, nullptr));
}

pid_t Sysdeps<GetPid>::operator()() {
	return own_pid;
}

int Sysdeps<Kill>::operator()(pid_t pid, int sig) {
	if (sig < 0 || sig >= signal_count)
		return EINVAL;
	if (pid != own_pid && pid != 0)
		return ESRCH;
	return sig ? deliver(sig) : 0;
}

// Handlers run on the calling thread, so a signal for another one is refused.
int Sysdeps<Tgkill>::operator()(int pid, int tid, int sig) {
	if (tid != static_cast<int>(this_tid()))
		return ENOSYS;
	return sysdep<Kill>(pid, sig);
}

int Sysdeps<Sigaction>::operator()(int sig, const struct sigaction *__restrict action, struct sigaction *__restrict old) {
	if (sig <= 0 || sig >= signal_count || (action && (sig == SIGKILL || sig == SIGSTOP)))
		return EINVAL;
	frg::unique_lock guard{signal_lock};
	struct sigaction previous = actions[sig];
	if (action)
		actions[sig] = *action;
	if (old)
		*old = previous;
	return 0;
}

int Sysdeps<Sigprocmask>::operator()(int how, const sigset_t *__restrict set, sigset_t *__restrict retrieve) {
	uint64_t change = set ? to_bits(set) : 0;
	uint64_t previous;
	uint64_t ready;
	{
		frg::unique_lock guard{signal_lock};
		previous = blocked;
		if (set) {
			if (how == SIG_BLOCK)
				blocked |= change;
			else if (how == SIG_UNBLOCK)
				blocked &= ~change;
			else if (how == SIG_SETMASK)
				blocked = change;
			else
				return EINVAL;
		}
		ready = pending & ~blocked;
	}
	if (retrieve) {
		sigemptyset(retrieve);
		for (int sig = 1; sig < signal_count; sig++) {
			if (previous & (uint64_t{1} << (sig - 1)))
				sigaddset(retrieve, sig);
		}
	}
	for (int sig = 1; sig < signal_count; sig++) {
		if (ready & (uint64_t{1} << (sig - 1)))
			deliver(sig);
	}
	return 0;
}

int Sysdeps<Sysconf>::operator()(int name, long *result) {
	size_t count;
	switch (name) {
		case _SC_NPROCESSORS_ONLN:
		case _SC_NPROCESSORS_CONF:
			sys_cpu_info(CPU_INFO_COUNT, &count);
			*result = count;
			return 0;
		default:
			// mlibc knows the rest.
			return EINVAL;
	}
}

} // namespace mlibc

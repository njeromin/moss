#include <stdint.h>
#include <stdlib.h>
#include <abi-bits/auxv.h>
#include <elf.h>
#include <mlibc/all-sysdeps.hpp>
#include <mlibc/elf/startup.h>
#include <mlibc/os.hpp>

extern "C" {
#include <program/console.h>

void __dlapi_enter(uintptr_t *);
}

extern char **environ;

// All of it is allocated at once, so this is less than the 8 MiB which is usual.
constexpr size_t main_stack_size = 1024 * 1024;

// Returns the top of the stack for main. This runs before anything else.
extern "C" void *__mlibc_make_stack() {
	void *stack;
	if (mlibc::sysdep<AnonAllocate>(main_stack_size, &stack))
		mlibc::sysdep<LibcPanic>();
	return static_cast<char *>(stack) + main_stack_size;
}

// Programs get their arguments through a channel, while mlibc expects them on the
// stack with the environment and auxiliary vector. Nothing which needs thread-local
// storage or constructors can be used until __dlapi_enter returns.
extern "C" [[noreturn]] void __mlibc_entry(int (*main)(int argc, char **argv, char **envp)) {
	static uintptr_t start[1 + PROGRAM_MAX_ARGUMENTS + 1 + 1 + 4];
	const char *arguments[PROGRAM_MAX_ARGUMENTS];
	size_t count = 0;
	if (program_get_arguments(arguments, &count) != SYS_OK)
		count = 0;

	os::open_clock();
	os::open_console();

	uintptr_t *next = start;
	*next++ = count;
	for (size_t i = 0; i < count; i++)
		*next++ = reinterpret_cast<uintptr_t>(arguments[i]);
	*next++ = 0;
	// The environment is empty.
	*next++ = 0;
	*next++ = AT_PAGESZ;
	*next++ = FRAME_SIZE;
	*next++ = AT_NULL;
	*next++ = 0;

	__dlapi_enter(start);
	exit(main(mlibc::entry_stack.argc, mlibc::entry_stack.argv, environ));
}

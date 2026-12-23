#include <errno.h>
#include <stdint.h>
#include <mlibc/all-sysdeps.hpp>
#include <mlibc/os.hpp>
#include <mlibc/tcb.hpp>
#include <mlibc/threads.hpp>

// What PrepareStack leaves at the top of a stack. Known to thread.S.
struct StackRecord {
	void *entry;
	void *user_arg;
	void *tp;
	// The stack which the kernel made. It is too small for programs, but gives a thread
	// somewhere to stand while it frees its own.
	uintptr_t kernel_sp;
	// The size to free, or zero if the program provided the stack.
	size_t owned_size;
	size_t unused;
};
static_assert(sizeof(StackRecord) % 16 == 0);

// In thread.S. The first is where threads start, with their record as the argument.
extern "C" void __mlibc_start_thread();
extern "C" [[noreturn]] void __mlibc_leave_stack(void *stack, size_t size, uintptr_t kernel_sp);

namespace {

// The main thread is number one. These are only for telling threads apart.
int last_tid = 1;

} // namespace

extern "C" [[noreturn]] void __mlibc_enter_thread(void *entry, void *user_arg) {
	auto tcb = mlibc::get_current_tcb();
	// Wait for our creator to store the TID.
	while (!__atomic_load_n(&tcb->tid, __ATOMIC_RELAXED))
		mlibc::sysdep<FutexWait>(&tcb->tid, 0, nullptr);
	__atomic_fetch_or(&tcb->cancelBits, tcbCancelEnableBit, __ATOMIC_RELAXED);
	tcb->invokeThreadFunc(entry, user_arg);
	mlibc::thread_exit(tcb->returnValue);
}

extern "C" [[noreturn]] void __mlibc_free_stack(void *stack, size_t size) {
	mlibc::sysdep<AnonFree>(stack, size);
	sys_exit(0);
}

namespace mlibc {

int Sysdeps<PrepareStack>::operator()(void **stack, void *entry, void *user_arg, void *tp,
		size_t *stack_size, size_t *guard_size, void **stack_base) {
	size_t owned_size = 0;
	*stack_size = (*stack_size + FRAME_SIZE - 1) & ~size_t{FRAME_SIZE - 1};
	// The kernel leaves an unused page before each mapping, which is not part of it.
	*guard_size = 0;
	if (!*stack) {
		if (sysdep<AnonAllocate>(*stack_size, stack))
			return EAGAIN;
		owned_size = *stack_size;
	}
	*stack_base = *stack;
	auto record = reinterpret_cast<StackRecord *>(static_cast<char *>(*stack) + *stack_size) - 1;
	*record = {entry, user_arg, tp, 0, owned_size, 0};
	*stack = record;
	return 0;
}

int Sysdeps<Clone>::operator()(void *, pid_t *pid_out, void *stack) {
	uint32_t task;
	auto entry = reinterpret_cast<uintptr_t>(__mlibc_start_thread);
	auto argument = reinterpret_cast<uintptr_t>(stack);
	int error = sys_task_create(CAP_SLOT_VSPACE, entry, argument, CAP_SLOT_ANY, &task);
	if (error == SYS_OK) {
		error = sys_task_start(task, 0);
		// It keeps itself until it exits.
		sys_cap_delete(task);
	}
	if (error != SYS_OK) {
		auto record = static_cast<StackRecord *>(stack);
		if (record->owned_size) {
			auto top = reinterpret_cast<char *>(record + 1);
			sysdep<AnonFree>(top - record->owned_size, record->owned_size);
		}
		return EAGAIN;
	}
	*pid_out = __atomic_add_fetch(&last_tid, 1, __ATOMIC_RELAXED);
	return 0;
}

void Sysdeps<ThreadExit>::operator()() {
	auto tcb = get_current_tcb();
	// The main thread has no record.
	if (tcb->stackAddr) {
		auto top = static_cast<char *>(tcb->stackAddr) + tcb->stackSize;
		auto record = reinterpret_cast<StackRecord *>(top) - 1;
		if (record->owned_size)
			__mlibc_leave_stack(tcb->stackAddr, record->owned_size, record->kernel_sp);
	}
	sys_exit(0);
}

} // namespace mlibc

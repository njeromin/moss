#include <errno.h>
#include <abi-bits/fcntl.h>
#include <mlibc/all-sysdeps.hpp>
#include <mlibc/os.hpp>

namespace {

bool round_to_pages(size_t size, size_t *rounded) {
	*rounded = (size + FRAME_SIZE - 1) & ~size_t{FRAME_SIZE - 1};
	return size != 0 && *rounded >= size;
}

// Where aligned memory goes, above what the kernel places. Large enough for any
// machine, as every address is either free or in use by memory which exists.
constexpr uintptr_t aligned_start = uintptr_t{128} << 30;
constexpr uintptr_t aligned_end = uintptr_t{192} << 30;
// There are no free addresses below this, except when another thread has just freed some.
uintptr_t lowest_free = aligned_start;

int map(uint32_t frame, unsigned access, void **address, uintptr_t wanted = VADDR_ANY) {
	uintptr_t mapped;
	int error = sys_vspace_map(CAP_SLOT_VSPACE, frame, wanted, 0, MAP_TO_END, access, &mapped);
	if (error == SYS_OK)
		*address = reinterpret_cast<void *>(mapped);
	return os::from_syscall(error);
}

// Fill memory from a file, leaving the zeroes which are past its end.
int read_file(int fd, off_t offset, void *memory, size_t size) {
	auto bytes = static_cast<char *>(memory);
	while (size != 0) {
		ssize_t actual;
		if (int e = mlibc::sysdep<Pread>(fd, bytes, size, offset, &actual); e)
			return e;
		if (!actual)
			break;
		bytes += actual;
		offset += actual;
		size -= actual;
	}
	return 0;
}

} // namespace

namespace os {

int allocate_aligned(size_t size, size_t alignment, void **pointer) {
	uint32_t frame;
	if (!round_to_pages(size, &size) || size > aligned_end - aligned_start)
		return ENOMEM;
	if (int error = sys_frame_alloc(size / FRAME_SIZE, CAP_SLOT_ANY, &frame); error != SYS_OK)
		return from_syscall(error);
	uintptr_t first = __atomic_load_n(&lowest_free, __ATOMIC_RELAXED);
	int e = ENOMEM;
	for (uintptr_t address = (first + alignment - 1) & ~(alignment - 1);
			address <= aligned_end - size; address += alignment) {
		e = map(frame, PROT_READ | PROT_WRITE, pointer, address);
		if (e != EEXIST) {
			// Only small steps, so that nothing is skipped by a large allocation.
			if (!e && address == first)
				__atomic_compare_exchange_n(&lowest_free, &first, address + size, false,
						__ATOMIC_RELAXED, __ATOMIC_RELAXED);
			break;
		}
	}
	sys_cap_delete(frame);
	return e == EEXIST ? ENOMEM : e;
}

} // namespace os

namespace mlibc {

int Sysdeps<AnonAllocate>::operator()(size_t size, void **pointer) {
	uint32_t frame;
	if (!round_to_pages(size, &size))
		return ENOMEM;
	if (int error = sys_frame_alloc(size / FRAME_SIZE, CAP_SLOT_ANY, &frame); error != SYS_OK)
		return os::from_syscall(error);
	int e = map(frame, PROT_READ | PROT_WRITE, pointer);
	// Being mapped keeps the memory.
	sys_cap_delete(frame);
	return e;
}

int Sysdeps<AnonFree>::operator()(void *pointer, size_t size) {
	return sysdep<VmUnmap>(pointer, size);
}

// Memory is always private, and what comes from a file is a copy. The kernel cannot
// reserve addresses without memory, or replace existing mappings.
int Sysdeps<VmMap>::operator()(void *, size_t size, int prot, int flags, int fd, off_t offset, void **window) {
	if ((flags & MAP_FIXED) || !(prot & (PROT_READ | PROT_EXEC)))
		return ENOTSUP;
	if (!(flags & MAP_ANONYMOUS) && (flags & MAP_SHARED) && (prot & PROT_WRITE))
		return ENOTSUP;
	if (!round_to_pages(size, &size) || offset < 0 || offset % FRAME_SIZE)
		return EINVAL;

	uint32_t frame;
	if (int error = sys_frame_alloc(size / FRAME_SIZE, CAP_SLOT_ANY, &frame); error != SYS_OK)
		return os::from_syscall(error);
	int e = 0;
	if (!(flags & MAP_ANONYMOUS)) {
		void *contents;
		e = map(frame, PROT_READ | PROT_WRITE, &contents);
		if (!e) {
			e = read_file(fd, offset, contents, size);
			sys_vspace_unmap(CAP_SLOT_VSPACE, reinterpret_cast<uintptr_t>(contents), size);
		}
	}
	if (!e)
		e = map(frame, prot & (PROT_READ | PROT_WRITE | PROT_EXEC), window);
	sys_cap_delete(frame);
	return e;
}

// Only works for whole mappings.
int Sysdeps<VmUnmap>::operator()(void *pointer, size_t size) {
	if (!round_to_pages(size, &size))
		return EINVAL;
	auto address = reinterpret_cast<uintptr_t>(pointer);
	int error = sys_vspace_unmap(CAP_SLOT_VSPACE, address, size);
	if (error == SYS_OK && address >= aligned_start && address < aligned_end) {
		uintptr_t lowest = __atomic_load_n(&lowest_free, __ATOMIC_RELAXED);
		while (address < lowest && !__atomic_compare_exchange_n(&lowest_free, &lowest, address, false,
				__ATOMIC_RELAXED, __ATOMIC_RELAXED))
			;
	}
	return os::from_syscall(error);
}

} // namespace mlibc

#include <mlibc-asm/helpers.h>

.section .text
.global __mlibc_start_thread
.type __mlibc_start_thread, @function
.balign 4
__mlibc_start_thread:
	lpad 0
.option push
.option norelax
	lla gp, __global_pointer$
.option pop
	// Leave the stack from the kernel for the one which holds the record.
	sd sp, 24(a0)
	mv sp, a0
	ld a0, 0(sp)
	ld a1, 8(sp)
	ld tp, 16(sp)
	mv fp, zero
	mv ra, zero
	call __mlibc_enter_thread
	unimp

.global __mlibc_leave_stack
.type __mlibc_leave_stack, @function
.balign 4
__mlibc_leave_stack:
	lpad 0
	mv sp, a2
	mv fp, zero
	call __mlibc_free_stack
	unimp

GNU_STACK_NOTE()

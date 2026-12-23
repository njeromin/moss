.section .text
.global _start
.type _start, @function
.balign 4
_start:
	lpad 0
.option push
.option norelax
	lla gp, __global_pointer$
.option pop
	mv fp, zero
	mv ra, zero
	// The stack from the kernel is too small for many programs.
	call __mlibc_make_stack
	mv sp, a0
	lla a0, main
	call __mlibc_entry
	unimp

.section .note.GNU-stack, "", @progbits

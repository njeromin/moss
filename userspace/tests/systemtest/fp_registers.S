// Userspace is built without floating point, so the compiler leaves these registers
// alone and only this file uses them.
.option arch, +d

.macro for_each_register operation
  .irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31
  \operation \n
  .endr
.endm

// Each register gets a different value, made from the seed in a0.
.macro next_value
  slli t1, t0, 7
  xor t0, t0, t1
  srli t1, t0, 9
  xor t0, t0, t1
.endm

.macro fill n
  next_value
  fmv.d.x f\n, t0
.endm

.macro check n
  next_value
  fmv.x.d t1, f\n
  bne t0, t1, .Ldifferent
.endm

.macro collect n
  fmv.x.d t1, f\n
  or a0, a0, t1
.endm

.text

// void fp_fill(uint64_t seed)
.globl fp_fill
.type fp_fill, @function
.balign 4
fp_fill:
#if defined(__riscv_zicfilp)
  lpad 0
#endif
  mv t0, a0
  for_each_register fill
  andi t1, a0, 0x7f
  fscsr t1
  ret
.size fp_fill, . - fp_fill

// bool fp_check(uint64_t seed), without changing any
.globl fp_check
.type fp_check, @function
.balign 4
fp_check:
#if defined(__riscv_zicfilp)
  lpad 0
#endif
  mv t0, a0
  for_each_register check
  andi t0, a0, 0x7f
  frcsr t1
  bne t0, t1, .Ldifferent
  li a0, 1
  ret
.Ldifferent:
  li a0, 0
  ret
.size fp_check, . - fp_check

// uint64_t fp_collect(void), which is zero if all of them are
.globl fp_collect
.type fp_collect, @function
.balign 4
fp_collect:
#if defined(__riscv_zicfilp)
  lpad 0
#endif
  frcsr a0
  for_each_register collect
  ret
.size fp_collect, . - fp_collect

// uint64_t fp_divide(uint64_t a, uint64_t b), rounded down
.globl fp_divide
.type fp_divide, @function
.balign 4
fp_divide:
#if defined(__riscv_zicfilp)
  lpad 0
#endif
  fcvt.d.lu ft0, a0
  fcvt.d.lu ft1, a1
  fdiv.d ft0, ft0, ft1
  fcvt.lu.d a0, ft0, rtz
  ret
.size fp_divide, . - fp_divide

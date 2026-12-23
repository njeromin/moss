#include <arch/user.h>

#include <arch/cpu.h>
#include <common/memory.h>

#define SSTATUS_SPP (1ULL << 8)   // 0 = User mode, 1 = Supervisor mode
#define SSTATUS_SPIE (1ULL << 5)  // Previous interrupt enable
// Whether the floating-point registers can be used, and have changed. The hardware
// makes this dirty whenever user mode writes to one.
#define SSTATUS_FS (3ULL << 13)
#define SSTATUS_FS_INITIAL (1ULL << 13)
#define SSTATUS_FS_CLEAN (2ULL << 13)
#define SSTATUS_FS_DIRTY (3ULL << 13)

void riscv_fp_save(struct fp_state* state);
void riscv_fp_load(const struct fp_state* state);

void arch_user_context_init(struct trap_frame* tf, uintptr_t entry_point,
                            uintptr_t user_sp, uintptr_t arg0) {
  memory_set(tf, 0, sizeof(*tf));

  tf->sepc = entry_point;
  tf->sp = user_sp;
  tf->a0 = arg0;

  // sstatus.SPP = 0 (return to U-mode), sstatus.SPIE = 1 (enable interrupts after sret)
  tf->sstatus = SSTATUS_SPIE;
  if (arch_cpu_has_feature(CPU_FEATURE_FPU)) {
    tf->sstatus |= SSTATUS_FS_INITIAL;
  }
}

void arch_user_fp_save(struct trap_frame* tf, struct fp_state* state) {
  if ((tf->sstatus & SSTATUS_FS) == SSTATUS_FS_DIRTY) {
    riscv_fp_save(state);
    tf->sstatus = (tf->sstatus & ~SSTATUS_FS) | SSTATUS_FS_CLEAN;
  }
}

void arch_user_fp_load(const struct trap_frame* tf,
                       const struct fp_state* state) {
  if ((tf->sstatus & SSTATUS_FS) != 0) {
    riscv_fp_load(state);
  }
}

void arch_user_context_set_tls(struct trap_frame* tf, uintptr_t tls_base) {
  tf->tp = tls_base;
}

void arch_user_context_set_results(struct trap_frame* tf, uintptr_t result,
                                   uintptr_t value) {
  tf->a0 = result;
  tf->a1 = value;
}

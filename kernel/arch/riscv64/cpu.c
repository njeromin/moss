#include <arch/cpu.h>
#include <arch/memory/paging.h>
#include <arch/timer.h>
#include <arch/trap.h>
#include <common/syscall.h>
#include <core/console.h>
#include <core/panic.h>
#include "sbi.h"

#define _CONSOLE_LOG_SUBJECT "cpu"

struct cpu_features {
  bool probed;
  bool has_hsm;
  bool has_fwft;
  bool svadu_enabled;
  bool double_trap_enabled;
  bool landing_pad_enabled;
  bool shadow_stack_enabled;
  bool unaligned_access_delegated;
  bool fpu_enabled;
  bool vector_enabled;
};

static struct cpu_features features;

static void configure_cpu_features(void) {
  // Let user mode read the time, but not count cycles or instructions. Firmware may
  // have left this either way.
  __asm__ volatile("csrw scounteren, %0" : : "r"(1ULL << 1));

  if (!features.probed) {
    uint64_t orig_sstatus;
    __asm__ volatile("csrr %0, sstatus" : "=r"(orig_sstatus));

    // Probe Floating-point Unit (FS field bits 14:13)
    __asm__ volatile("csrs sstatus, %0" : : "r"(3ULL << 13));
    uint64_t test_sstatus;
    __asm__ volatile("csrr %0, sstatus" : "=r"(test_sstatus));
    features.fpu_enabled = (((test_sstatus >> 13) & 3ULL) != 0);

    // Probe Vector extension (VS field bits 10:9)
    __asm__ volatile("csrs sstatus, %0" : : "r"(3ULL << 9));
    __asm__ volatile("csrr %0, sstatus" : "=r"(test_sstatus));
    features.vector_enabled = (((test_sstatus >> 9) & 3ULL) != 0);

    // Restore original sstatus
    __asm__ volatile("csrw sstatus, %0" : : "r"(orig_sstatus));

    if (features.fpu_enabled) {
      console_log(_CONSOLE_LOG_SUBJECT, "FPU detected (sstatus.FS).\n");
    }
    if (features.vector_enabled) {
      console_log(_CONSOLE_LOG_SUBJECT,
                  "Vector extension detected (sstatus.VS).\n");
    }
  }

  if (!features.has_fwft) {
    return;
  }

  // 1. Hardware PTE A/D Updating (Svadu)
  if (!features.probed) {
    struct sbi_ret ret = sbi_fwft_set(SBI_FWFT_PTE_AD_HW_UPDATING, 1, 0);
    if (ret.error == SBI_SUCCESS) {
      struct sbi_ret get_val = sbi_fwft_get(SBI_FWFT_PTE_AD_HW_UPDATING);
      if (get_val.error == SBI_SUCCESS && get_val.value == 1) {
        features.svadu_enabled = true;
        console_log(_CONSOLE_LOG_SUBJECT,
                    "Enabled Svadu (hardware PTE A/D updating).\n");
      }
    }
    if (!features.svadu_enabled) {
      console_log(_CONSOLE_LOG_SUBJECT,
                  "Svadu not available (software A/D updating).\n");
    }
  } else if (features.svadu_enabled) {
    struct sbi_ret ret = sbi_fwft_set(SBI_FWFT_PTE_AD_HW_UPDATING, 1, 0);
    if (ret.error != SBI_SUCCESS) {
      kpanic("Secondary CPU cannot support the kernel A/D update policy.\n");
    }
  }

  // Misaligned Exception Delegation
  struct sbi_ret ret = sbi_fwft_set(SBI_FWFT_MISALIGNED_EXC_DELEG, 1, 0);
  if (!features.probed && ret.error == SBI_SUCCESS) {
    features.unaligned_access_delegated = true;
    console_log(_CONSOLE_LOG_SUBJECT,
                "Delegated misaligned access exceptions to S-mode.\n");
  }

  // Double Trap Handling
  if (!features.probed) {
    ret = sbi_fwft_set(SBI_FWFT_DOUBLE_TRAP, 1, 0);
    if (ret.error == SBI_SUCCESS) {
      features.double_trap_enabled = true;
      console_log(_CONSOLE_LOG_SUBJECT, "Enabled double trap prevention.\n");
    } else {
      console_log(_CONSOLE_LOG_SUBJECT,
                  "Double trap prevention not supported (error=%d).\n",
                  (int)ret.error);
    }
  } else if (features.double_trap_enabled) {
    sbi_fwft_set(SBI_FWFT_DOUBLE_TRAP, 1, 0);
  }

  // Landing Pad (Zicfilp)
  if (!features.probed) {
    ret = sbi_fwft_set(SBI_FWFT_LANDING_PAD, 1, 0);
    if (ret.error == SBI_SUCCESS) {
      features.landing_pad_enabled = true;
      console_log(_CONSOLE_LOG_SUBJECT, "Enabled Landing Pad (Zicfilp).\n");
    } else {
      console_log(_CONSOLE_LOG_SUBJECT,
                  "Landing Pad not supported (error=%d).\n", (int)ret.error);
    }
  } else if (features.landing_pad_enabled) {
    sbi_fwft_set(SBI_FWFT_LANDING_PAD, 1, 0);
  }

  if (features.landing_pad_enabled) {
    __asm__ volatile("csrs senvcfg, %0" ::"r"(1ULL << 2));
    if (!features.probed) {
      console_log(_CONSOLE_LOG_SUBJECT,
                  "Enabled U-mode landing pad enforcement (senvcfg.LPE).\n");
    }
  }

  // Shadow Stack (Zicfiss)
  if (!features.probed) {
    ret = sbi_fwft_set(SBI_FWFT_SHADOW_STACK, 1, 0);
    if (ret.error == SBI_SUCCESS) {
      features.shadow_stack_enabled = true;
      console_log(_CONSOLE_LOG_SUBJECT, "Enabled Shadow Stack (Zicfiss).\n");
    }
  } else if (features.shadow_stack_enabled) {
    sbi_fwft_set(SBI_FWFT_SHADOW_STACK, 1, 0);
  }
}

void arch_cpu_init(cpu_hardware_id_t hart_id) {
  (void)hart_id;

  // Local trap vectors must be configured on every CPU
  arch_trap_init();
  arch_paging_init_cpu();

  if (!features.probed) {
    struct sbi_ret hsm_probe = sbi_probe_extension(SBI_EXT_HSM);
    features.has_hsm = (hsm_probe.error == SBI_SUCCESS && hsm_probe.value != 0);

    struct sbi_ret fwft_probe = sbi_probe_extension(SBI_EXT_FWFT);
    features.has_fwft =
        (fwft_probe.error == SBI_SUCCESS && fwft_probe.value != 0);
    if (!features.has_fwft) {
      console_log(_CONSOLE_LOG_SUBJECT, "SBI FWFT extension not available.\n");
    }
  }

  configure_cpu_features();

  features.probed = true;
}

bool arch_cpu_has_feature(enum cpu_feature feature) {
  switch (feature) {
    case CPU_FEATURE_FPU:
      return features.fpu_enabled;
    case CPU_FEATURE_VECTOR:
      return features.vector_enabled;
    case CPU_FEATURE_HW_PAGING_AD:
      return features.svadu_enabled;
    case CPU_FEATURE_LANDING_PAD:
      return features.landing_pad_enabled;
    case CPU_FEATURE_SHADOW_STACK:
      return features.shadow_stack_enabled;
    case CPU_FEATURE_DOUBLE_TRAP:
      return features.double_trap_enabled;
    case CPU_FEATURE_TIMER_DIRECT:
      return arch_timer_has_direct();
    case CPU_FEATURE_HART_SUSPEND:
      return features.has_hsm;
    case CPU_FEATURE_UNALIGNED_ACCESS:
      return features.unaligned_access_delegated;
    default:
      return false;
  }
}

#define SSTATUS_SIE (1ULL << 1)
#define SSTATUS_SDT (1ULL << 24)

void arch_interrupts_enable(void) {
  __asm__ volatile("csrs sstatus, %0" : : "r"(SSTATUS_SIE) : "memory");
}

void arch_interrupts_disable(void) {
  __asm__ volatile("csrc sstatus, %0" : : "r"(SSTATUS_SIE) : "memory");
}

bool arch_interrupts_enabled(void) {
  uint64_t sstatus;
  __asm__ volatile("csrr %0, sstatus" : "=r"(sstatus));
  return (sstatus & SSTATUS_SIE) != 0;
}

void arch_cpu_idle(void) {
  if (features.has_hsm) {
    struct sbi_ret ret = sbi_hart_suspend(SBI_HART_SUSPEND_RETENTIVE, 0, 0);
    if (ret.error == SBI_SUCCESS) {
      if (!arch_interrupts_enabled()) {
        __asm__ volatile("csrsi sstatus, 2\nnop\ncsrci sstatus, 2" ::
                             : "memory");
      }
      return;
    }
    if (ret.error == SBI_ERR_NOT_SUPPORTED) {
      features.has_hsm = false;
    }
  }

  // Pending enabled interrupts wake WFI even with global SIE clear.
  __asm__ volatile("wfi\ncsrsi sstatus, 2\nnop\ncsrci sstatus, 2" ::: "memory");
}

_Noreturn void arch_cpu_run_on_stack(uintptr_t stack_top, void (*entry)(void)) {
  // This abandons any trap being handled. With double trap prevention, SDT would
  // otherwise stay set and keep interrupts disabled, even in arch_cpu_idle().
  __asm__ volatile("csrc sstatus, %0" : : "r"(SSTATUS_SDT) : "memory");
  // Clearing s0 and ra ends stack traces here.
  __asm__ volatile("mv sp, %0\nli s0, 0\nli ra, 0\njr %1"
                   :
                   : "r"(stack_top), "r"(entry)
                   : "memory");
  __builtin_unreachable();
}

int arch_system_reset(uint32_t type) {
  uint32_t sbi_type;
  switch (type) {
    case SYSTEM_RESET_SHUTDOWN:
      sbi_type = SBI_SRST_RESET_TYPE_SHUTDOWN;
      break;
    case SYSTEM_RESET_REBOOT:
      sbi_type = SBI_SRST_RESET_TYPE_COLD_REBOOT;
      break;
    case SYSTEM_RESET_WARM_REBOOT:
      sbi_type = SBI_SRST_RESET_TYPE_WARM_REBOOT;
      break;
    default:
      return SYS_ERR_INVALID_ARG;
  }
  struct sbi_ret ret = sbi_system_reset(sbi_type, SBI_SRST_RESET_REASON_NONE);
  return ret.error == SBI_ERR_INVALID_PARAM ? SYS_ERR_INVALID_ARG
                                            : SYS_ERR_UNSUPPORTED;
}

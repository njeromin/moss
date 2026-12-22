#pragma once

// RISC-V IOMMU Architecture Specification 1.0 register, queue and device-context
// layout. https://docs.riscv.org/reference/iommu/

// Register offsets. Suffixes give the access width.
#define REG_CAPABILITIES_64 0x00
#define REG_FCTL_32 0x08
#define REG_DDTP_64 0x10
#define REG_CQB_64 0x18
#define REG_CQH_32 0x20
#define REG_CQT_32 0x24
#define REG_FQB_64 0x28
#define REG_FQH_32 0x30
#define REG_FQT_32 0x34
#define REG_CQCSR_32 0x48
#define REG_FQCSR_32 0x4c
#define REG_PQCSR_32 0x50
#define REGS_SIZE 0x1000

#define CAP_VERSION_MAJOR(caps) (((caps) >> 4) & 0xf)
#define CAP_VERSION_MINOR(caps) ((caps) & 0xf)
#define CAP_SV39 (1ULL << 9)
#define CAP_MSI_FLAT (1ULL << 22)
#define CAP_PAS(caps) (((caps) >> 32) & 0x3f)

#define FCTL_BE (1u << 0)
#define FCTL_GXL (1u << 2)

// PPN position in ddtp, queue base registers and non-leaf directory entries.
#define PPN_SHIFT 10
#define DDTP_MODE_MASK 0xfULL
#define DDTP_MODE_OFF 0ULL
#define DDTP_MODE_LEVELS(levels) ((uint64_t)(levels) + 1)
#define DDTP_BUSY (1ULL << 4)
#define DDTE_VALID (1ULL << 0)

// Control bits common to the queue CSRs.
#define QCSR_ENABLE (1u << 0)
#define QCSR_MEMORY_FAULT (1u << 8)
#define QCSR_ON (1u << 16)
#define QCSR_BUSY (1u << 17)
#define CQCSR_TIMEOUT (1u << 9)
#define CQCSR_ILLEGAL (1u << 10)
#define FQCSR_OVERFLOW (1u << 9)

// Commands, first doubleword.
#define CMD_IOTINVAL_VMA 0x1ULL
#define CMD_IOTINVAL_AV (1ULL << 10)
#define CMD_IOTINVAL_PSCID(id) ((uint64_t)(id) << 12)
#define CMD_IOTINVAL_PSCV (1ULL << 32)
#define CMD_IOFENCE_C 0x2ULL
#define CMD_IOFENCE_PR (1ULL << 12)
#define CMD_IOFENCE_PW (1ULL << 13)
#define CMD_IODIR_INVAL_DDT 0x3ULL
#define CMD_IODIR_DV (1ULL << 33)
#define CMD_IODIR_DID(id) ((uint64_t)(id) << 40)
// IOTINVAL second doubleword.
#define CMD_IOTINVAL_ADDR(iova) (((iova) >> 12) << 10)

// Fault record header.
#define FAULT_CAUSE(header) ((unsigned)((header) & 0xfff))
#define FAULT_DEVICE(header) ((unsigned)((header) >> 40))

// Device-context doublewords. The base format has the first four; the extended
// format, used with CAP_MSI_FLAT, adds MSI translation fields.
#define DC_TC 0
#define DC_IOHGATP 1
#define DC_TA 2
#define DC_FSC 3
#define DC_BASE_WORDS 4
#define DC_EXTENDED_WORDS 8
#define DC_TC_VALID (1ULL << 0)
#define DC_TA_PSCID(id) ((uint64_t)(id) << 12)
#define DC_FSC_SV39 (8ULL << 60)

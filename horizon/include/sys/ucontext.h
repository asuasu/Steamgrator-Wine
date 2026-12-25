/* sys/ucontext.h for Horizon: the Linux arm64 signal frame types that signal_arm64.c reads,
 * from hzposix (horizon.h renames ucontext_t/mcontext_t to hz_*). Only cooperative signals
 * (SIGUSR1 suspend, SIGUSR2, SIGQUIT) ever produce one; faults are fatal (zero-fault design). */
#ifndef WINE_HORIZON_SYS_UCONTEXT_H
#define WINE_HORIZON_SYS_UCONTEXT_H
#include <stdint.h>
#include <hzposix.h>

#define _aarch64_ctx   hz_aarch64_ctx
#define fpsimd_context hz_fpsimd_context
#define esr_context    hz_esr_context
#define FPSIMD_MAGIC   HZ_FPSIMD_MAGIC
#define ESR_MAGIC      HZ_ESR_MAGIC

/* Never produced by hzposix; declared so the Linux code paths that look for them compile. */
#define EXTRA_MAGIC 0x45585401
#define SVE_MAGIC   0x53564501
struct extra_context { struct hz_aarch64_ctx head; uint64_t datap; uint32_t size; uint32_t __reserved[3]; };
struct sve_context { struct hz_aarch64_ctx head; uint16_t vl; uint16_t flags; uint16_t __reserved[2]; };
#define SVE_SIG_ZREGS_OFFSET 0
#define SVE_SIG_ZREG_OFFSET(vq, n) 0
#define SVE_SIG_PREG_OFFSET(vq, n) 0
#define SVE_SIG_FFR_OFFSET(vq) 0
#define SVE_SIG_ZREG_SIZE(vq) 0
#define SVE_SIG_PREG_SIZE(vq) 0
#define sve_vq_from_vl(vl) ((vl) / 16)
#endif

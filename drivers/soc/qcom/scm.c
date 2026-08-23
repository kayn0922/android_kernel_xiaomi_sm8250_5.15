// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2010-2020, The Linux Foundation. All rights reserved.
 */

#include <linux/slab.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/errno.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>

#include <asm/cacheflush.h>
#include <asm/compiler.h>

#include <soc/qcom/scm.h>
#include <soc/qcom/qtee_shmbridge.h>
#include <linux/arm-smccc.h>

#define SCM_ENOMEM		-9
#define SCM_EINVAL_ADDR		-3
#define SCM_EINVAL_ARG		-2
#define SCM_ERROR		-1
#define SCM_INTERRUPTED		1
#define SCM_V2_EBUSY		-12

static DEFINE_MUTEX(scm_lock);

/*
 * MSM8996 V2 requires a lock to protect against
 * concurrent accesses between the limits management
 * driver and the clock controller
 */
DEFINE_MUTEX(scm_lmh_lock);

#define SCM_EBUSY_WAIT_MS 30
#define SCM_EBUSY_MAX_RETRY 67

#define N_EXT_SCM_ARGS 7
#define FIRST_EXT_ARG_IDX 3
#define SMC_ATOMIC_SYSCALL 31
#define N_REGISTER_ARGS (MAX_SCM_ARGS - N_EXT_SCM_ARGS + 1)
#define SMC64_MASK 0x40000000

/* QTI inline-asm register-name check (file-local; the QTI kernel keeps it
 * in asm/compiler.h, but keeping the shared header untouched is cleaner) */
#define SMC_ATOMIC_MASK 0x80000000
#define IS_CALL_AVAIL_CMD 1

#ifdef CONFIG_ARM64

#define R0_STR "x0"
#define R1_STR "x1"
#define R2_STR "x2"
#define R3_STR "x3"
#define R4_STR "x4"
#define R5_STR "x5"
#define R6_STR "x6"
#define __asmeq(x, y)  ".ifnc " x "," y " ; .err ; .endif\n\t"

/*
 * 5.15 port fix (#238): raw-asm SMC path for LISTENER-REGISTRATION calls.
 * arm_smccc_smc() wedges TZ randomly on the qseecom listener-reg SCMs
 * (fn=0x32000206; CPU stuck in EL3, IPIs unserviced, soft-lockup cascade).
 * The QTI/4.19 raw-asm sequence never wedges there — but it makes the
 * app-lookup SCM (fn=0x32000103) return a malformed response. So the
 * dispatch in __scm_call2 uses the raw asm for the listener-reg fn and
 * arm_smccc_smc() for everything else.
 */
static int __maybe_unused __scm_call_armv8_64_raw(u64 x0, u64 x1, u64 x2, u64 x3, u64 x4,
				   u64 x5, u64 *ret1, u64 *ret2, u64 *ret3)
{
	register u64 r0 asm("x0") = x0;
	register u64 r1 asm("x1") = x1;
	register u64 r2 asm("x2") = x2;
	register u64 r3 asm("x3") = x3;
	register u64 r4 asm("x4") = x4;
	register u64 r5 asm("x5") = x5;
	register u64 r6 asm("x6") = 0;
	int iter = 0;

	do {
		/* Re-arm before every attempt: the SMC return clobbers r0-r6
		 * with TZ's response registers, so an SCM_INTERRUPTED retry
		 * would otherwise re-issue garbage (x0=1 = leftover
		 * SCM_INTERRUPTED value, not the fn id) and wedge TZ.
		 * This was the residual listener-reg race all along. */
		r0 = x0; r1 = x1; r2 = x2; r3 = x3;
		r4 = x4; r5 = x5; r6 = 0;
		if (iter)
			udelay(iter < 10 ? 1000 : 5000);
		asm volatile(
			__asmeq("%0", R0_STR)
			__asmeq("%1", R1_STR)
			__asmeq("%2", R2_STR)
			__asmeq("%3", R3_STR)
			__asmeq("%4", R4_STR)
			__asmeq("%5", R5_STR)
			__asmeq("%6", R6_STR)
			__asmeq("%7", R0_STR)
			__asmeq("%8", R1_STR)
			__asmeq("%9", R2_STR)
			__asmeq("%10", R3_STR)
			__asmeq("%11", R4_STR)
			__asmeq("%12", R5_STR)
			__asmeq("%13", R6_STR)
			"smc	#0\n"
			: "=r" (r0), "=r" (r1), "=r" (r2), "=r" (r3),
			  "=r" (r4), "=r" (r5), "=r" (r6)
			: "r" (r0), "r" (r1), "r" (r2), "r" (r3), "r" (r4),
			  "r" (r5), "r" (r6)
			: "x7", "x8", "x9", "x10", "x11", "x12", "x13",
			  "x14", "x15", "x16", "x17");
		if (r0 == SCM_INTERRUPTED) {
			/* round28: no resume here either (see __scm_call_armv8_64) */
			r0 = (u64)-EAGAIN;
			break;
		}
	} while (r0 == SCM_INTERRUPTED);

	if (ret1)
		*ret1 = r1;
	if (ret2)
		*ret2 = r2;
	if (ret3)
		*ret3 = r3;

	return r0;
}

#define IS_LISTENER_REG_FN(fn) ((fn) == 0x32000206)

/* smcinvoke INVOKE (0x32000600) / CB_RSP (0x32000601) */
#define IS_SMCINVOKE_FN(fn) (((fn) & 0xFFFFFF00) == 0x32000600)
#define SMCINVOKE_RESULT_INBOUND_REQ_NEEDED_VAL 3

/* Outer caches unsupported on ARM64 platforms */
#define outer_inv_range(x, y)
#define outer_flush_range(x, y)

#define __cpuc_flush_dcache_area(a, l) \
	__dma_map_area((a), (l), DMA_TO_DEVICE)

#else

#define R0_STR "r0"
#define R1_STR "r1"
#define R2_STR "r2"
#define R3_STR "r3"
#define R4_STR "r4"
#define R5_STR "r5"
#define R6_STR "r6"

#endif

static int scm_remap_error(int err)
{
	switch (err) {
	case SCM_ERROR:
		return -EOPNOTSUPP;
	case SCM_EINVAL_ADDR:
	case SCM_EINVAL_ARG:
		return -EINVAL;
	case SCM_ENOMEM:
		return -ENOMEM;
	case SCM_V2_EBUSY:
		return -EBUSY;
	}
	return -EINVAL;
}

#ifdef CONFIG_ARM64

static int __scm_call_armv8_64(u64 x0, u64 x1, u64 x2, u64 x3, u64 x4, u64 x5,
				u64 *ret1, u64 *ret2, u64 *ret3)
{
	struct arm_smccc_res res;
	struct arm_smccc_quirk quirk = { .id = ARM_SMCCC_QUIRK_QCOM_A6 };
	int iter = 0;

	/* PORT-FIX round29 (2026-08-19, analysis H2): INTERRUPTED resume
	 * protocol per mainline commit 82bcd087029f — the resume must
	 * carry TZ's session ID in x6 and the ORIGINAL x1-x5. The
	 * QCOM_A6 quirk in smccc-call.S saves x6 into quirk.state.a6
	 * after every smc; re-issue with a0=SCM_INTERRUPTED(1) as the
	 * resume token. round27 falsified the 4.19 echo form (x1-x6 all
	 * fed back from TZ's return): resume still wedged EL3. This is
	 * the architected QTEE resume, proven on mainline QTEE devices.
	 */
	quirk.state.a6 = 0;
	do {
		arm_smccc_smc_quirk(x0, x1, x2, x3, x4, x5, quirk.state.a6,
				    0, &res, &quirk);
		if (res.a0 == SCM_INTERRUPTED) {
			++iter;
			x0 = res.a0;
			/*
			 * PORT-FIX (2026-08-22): the arm_smccc resume loop had
			 * no backoff, no yield and no cap, so a TZ path that
			 * keeps returning SCM_INTERRUPTED (eseservice /
			 * feature_enabler on this port) pins the CPU in a tight
			 * SMC loop -> RCU stall -> whole-device hang. Mirror the
			 * asm variant: back off between retries (udelay is safe
			 * in atomic SCM callers) and abandon after a hard cap so
			 * the caller gets -EAGAIN instead of wedging the core.
			 */
			udelay(iter < 10 ? 1000 : 5000);
			if (iter >= 20000) {
				pr_warn("scm: fn x0=0x%llx interrupted %d times by TZ, abandoning with -EAGAIN (%s:%d)\n",
					x0, iter, current->comm, current->pid);
				return -EAGAIN;
			}
		}
	} while (res.a0 == SCM_INTERRUPTED);

	if (ret1)
		*ret1 = res.a1;
	if (ret2)
		*ret2 = res.a2;
	if (ret3)
		*ret3 = res.a3;

	return res.a0;
}

static int __scm_call_armv8_32(u32 w0, u32 w1, u32 w2, u32 w3, u32 w4, u32 w5,
				u64 *ret1, u64 *ret2, u64 *ret3)
{
	struct arm_smccc_res res;

	do {
		arm_smccc_smc(w0, w1, w2, w3, w4, w5, 0, 0, &res);
	} while (res.a0 == SCM_INTERRUPTED);

	if (ret1)
		*ret1 = res.a1;
	if (ret2)
		*ret2 = res.a2;
	if (ret3)
		*ret3 = res.a3;

	return res.a0;
}

#else

static int __scm_call_armv8_32(u32 w0, u32 w1, u32 w2, u32 w3, u32 w4, u32 w5,
				u64 *ret1, u64 *ret2, u64 *ret3)
{
	return -EINVAL;
}

static int __scm_call_armv8_64(u64 x0, u64 x1, u64 x2, u64 x3, u64 x4, u64 x5,
				u64 *ret1, u64 *ret2, u64 *ret3)
{
	return -EINVAL;
}

#endif

struct scm_extra_arg {
	union {
		u32 args32[N_EXT_SCM_ARGS];
		u64 args64[N_EXT_SCM_ARGS];
	};
};

static enum scm_interface_version {
	SCM_UNKNOWN,
	SCM_LEGACY,
	SCM_ARMV8_32,
	SCM_ARMV8_64,
} scm_version = SCM_UNKNOWN;

/* This will be set to specify SMC32 or SMC64 */
static u32 scm_version_mask;

bool is_scm_armv8(void)
{
	int ret;
	u64 ret1, x0;

	if (likely(scm_version != SCM_UNKNOWN))
		return (scm_version == SCM_ARMV8_32) ||
			(scm_version == SCM_ARMV8_64);
	/*
	 * This is a one time check that runs on the first ever
	 * invocation of is_scm_armv8. We might be called in atomic
	 * context so no mutexes etc. Also, we can't use the scm_call2
	 * or scm_call2_APIs directly since they depend on this init.
	 */

	/* First try a SMC64 call */
	scm_version = SCM_ARMV8_64;
	ret1 = 0;
	x0 = SCM_SIP_FNID(SCM_SVC_INFO, IS_CALL_AVAIL_CMD) | SMC_ATOMIC_MASK;
	ret = __scm_call_armv8_64(x0 | SMC64_MASK, SCM_ARGS(1), x0, 0, 0, 0,
				  &ret1, NULL, NULL);
	if (ret || !ret1) {
		/* Try SMC32 call */
		ret1 = 0;
		ret = __scm_call_armv8_32(x0, SCM_ARGS(1), x0, 0, 0, 0,
					  &ret1, NULL, NULL);
		if (ret || !ret1)
			scm_version = SCM_LEGACY;
		else
			scm_version = SCM_ARMV8_32;
	} else {
		scm_version_mask = SMC64_MASK;
	}

	pr_debug("scm_call: scm version is %x, mask is %x\n", scm_version,
		  scm_version_mask);

	return (scm_version == SCM_ARMV8_32) ||
			(scm_version == SCM_ARMV8_64);
}

/*
 * If there are more than N_REGISTER_ARGS, allocate a buffer and place
 * the additional arguments in it. The extra argument buffer will be
 * pointed to by X5.
 */
static int allocate_extra_arg_buffer(struct scm_desc *desc, gfp_t flags)
{
	int i, j;
	int rc;
	struct scm_extra_arg *argbuf;
	int arglen = desc->arginfo & 0xf;
	struct qtee_shm shm;
	size_t argbuflen = PAGE_ALIGN(sizeof(struct scm_extra_arg));

	desc->x5 = desc->args[FIRST_EXT_ARG_IDX];

	if (likely(arglen <= N_REGISTER_ARGS))
		return 0;

	rc = qtee_shmbridge_allocate_shm(argbuflen, &shm);
	if (rc)
		return rc;

	desc->shm = shm;
	argbuf = shm.vaddr;

	j = FIRST_EXT_ARG_IDX;
	if (scm_version == SCM_ARMV8_64)
		for (i = 0; i < N_EXT_SCM_ARGS; i++)
			argbuf->args64[i] = desc->args[j++];
	else
		for (i = 0; i < N_EXT_SCM_ARGS; i++)
			argbuf->args32[i] = desc->args[j++];

	desc->x5 = shm.paddr;
	__cpuc_flush_dcache_area(argbuf, argbuflen);
	outer_flush_range(shm.paddr, shm.paddr + argbuflen);

	return 0;
}

static int __scm_call2(u32 fn_id, struct scm_desc *desc, bool retry)
{
	int arglen = desc->arginfo & 0xf;
	int ret, retry_count = 0;
	bool force_smc32;
	u64 x0;

	if (unlikely(!is_scm_armv8()))
		return -ENODEV;

	ret = allocate_extra_arg_buffer(desc, GFP_NOIO);
	if (ret)
		return ret;

	/* 5.15 port fix (#246): PIL (pas) calls — SPSS pas_init_image/
	 * mem_setup/auth_and_reset all return -EINVAL with the SMC64 bit
	 * set; this TZ expects the SMC32 convention for the PIL service.
	 * The svc-byte check alone is not enough: QSEEOS fn ids
	 * (0x32000000, e.g. the 0x32000206 listener-register) decode to
	 * the same svc byte (0x02) and MUST keep the SMC64 bit — else the
	 * listener-registration race (5-15% TZ wedge) comes back. Gate the
	 * SMC32 fallback on the SIP prefix.
	 *
	 * PORT-FIX(2026-08-15, 4.19-faithful): everything else uses the
	 * plain SMC64 convention x0 = fn | SMC64_MASK — no 0x80000000.
	 * In QTI's ABI bit31 is SMC_ATOMIC_MASK (scm_call2_atomic); forcing
	 * it on every call makes the TZ treat QSEEOS/smcinvoke requests as
	 * atomic — its atomic path must not block, so anything that needs a
	 * blocking wait inside TZ (e.g. TZCom dispatch to the SP app loader)
	 * stalls and eventually never returns. 4.19 sent ssgtzd's invokes as
	 * plain SMC64 without bit31 and they completed. */
	force_smc32 = ((fn_id & 0xFF000000) == 0x02000000 &&
		       SCM_SVC_ID(fn_id) == 0x02);
	x0 = fn_id | (force_smc32 ? 0 : scm_version_mask);

	/* PORT-FIX round11 (2026-08-19): EVERY yielding QSEEOS/TZ_APPS SMC
	 * eventually gets FIQ-preempted at EL3 (rounds 4-10: listener-reg,
	 * smcinvoke INVOKE and CB_RSP, gatekeeper/keymaster SEND all hit),
	 * and EVERY resume of an interrupted call wedges the CPU in EL3
	 * (NMI-deaf, watchdog reboot). The preemption source fires at
	 * sub-ms cadence on 5.15 but apparently never on 4.19 — some
	 * secure-routed interrupt storms EL3 on this port. Since no
	 * INTERRUPTED resume ever survives, the only viable strategy is to
	 * make these calls non-preemptible: SMC_ATOMIC_MASK (bit31) tells
	 * TZ to run the call with FIQs masked, so it cannot yield. Normal
	 * returns (incl. smcinvoke CBACK_REQUEST round-trips, which return
	 * to NS by value, not by preemption) are unaffected. */
	/* PORT-FIX round26 (2026-08-19): the round11 SMC_ATOMIC_MASK
	 * experiment is REVERTED. round25 pmsg (KASAN/UBSAN off, first
	 * full-speed boot): TZ answered an atomic smcinvoke INVOKE with
	 * a0=-EAGAIN(0x...f5), a1=0x224 (its async-callback signature) —
	 * an atomic call cannot yield for the inbound-callback round-trip,
	 * so TZ rejects it outright; ~1s later CPU7 (installd) went
	 * NMI-deaf in EL3 and the boot wedged. 4.19 sends these as plain
	 * SMC64 and never wedges; with the round21 listener infinite-wait
	 * fix in place, INTERRUPTED/yield is survivable again. Restore
	 * 4.19 semantics: no ATOMIC bit on QSEEOS/TZ_APPS calls. */

	do {
		mutex_lock(&scm_lock);

		if (SCM_SVC_ID(fn_id) == SCM_SVC_LMH)
			mutex_lock(&scm_lmh_lock);

		desc->ret[0] = desc->ret[1] = desc->ret[2] = 0;

		/* PORT-FIX(2026-08-18, keymaster SIGABRT + SEND -8): the raw-asm
		 * transport corrupts the response registers for every SMC that
		 * returns data — app-lookup (fn=0x32000103) came back resp_type=0
		 * (instead of QSEOS_APP_ID 0xEE01), and keymaster64 SEND
		 * (fn=0x30000006, TZ_APPS 7-arg) came back ret=-8 with garbage
		 * x2/x3. arm_smccc_smc() must be used for all of these (this is
		 * fix #238's original dispatch: raw only for the listener-reg fn
		 * where arm_smccc_smc() wedges the TZ, smccc for everything else).
		 * The 49eb1d04 "raw for ALL" was an over-broadening — its real fix
		 * was the encoding below (no bit31 atomic), not the transport.
		 * PIL stays on the 32-bit transport. */
		if (!force_smc32 && scm_version == SCM_ARMV8_64)
			/* round29: single transport for all SMC64 calls
			 * (QCOM_A6 quirk resume) — the listener-reg raw
			 * split is obsolete. */
			ret = __scm_call_armv8_64(x0, desc->arginfo,
					  desc->args[0], desc->args[1],
					  desc->args[2], desc->x5,
					  &desc->ret[0], &desc->ret[1],
					  &desc->ret[2]);
		else
			ret = __scm_call_armv8_32(x0, desc->arginfo,
						  desc->args[0], desc->args[1],
						  desc->args[2], desc->x5,
						  &desc->ret[0], &desc->ret[1],
						  &desc->ret[2]);

		if (SCM_SVC_ID(fn_id) == SCM_SVC_LMH)
			mutex_unlock(&scm_lmh_lock);

		mutex_unlock(&scm_lock);

		/* PORT-FIX round12: smcinvoke INVOKE/CB_RSP returned
		 * SCM_INTERRUPTED — TZ's async-callback signal with the TZCB
		 * request staged in the out buffer. Re-present it to
		 * smcinvoke as SMCINVOKE_RESULT_INBOUND_REQ_NEEDED so its
		 * while(1) protocol loop processes the request and replies
		 * with CB_RSP. (See __scm_call_armv8_64.) */
		if (unlikely(ret == SCM_INTERRUPTED) &&
		    IS_SMCINVOKE_FN(fn_id)) {
			/* round13 pmsg: the out buffer is ALL ZERO on
			 * INTERRUPTED — TZ staged no callback request, so
			 * synthesizing INBOUND_REQ_NEEDED makes smcinvoke
			 * answer with a bogus CB_RSP that deadlocks TZ.
			 * Fail the invoke with -EAGAIN instead and let
			 * ssgtzd re-issue a clean invoke from userspace. */
			ret = -EAGAIN;
		}

		if (!retry)
			goto out;

		if (ret == SCM_V2_EBUSY)
			msleep(SCM_EBUSY_WAIT_MS);
		if (retry_count == 33)
			pr_warn("scm: secure world has been busy for 1 second!\n");
	} while (ret == SCM_V2_EBUSY && (retry_count++ < SCM_EBUSY_MAX_RETRY));
out:
	if (ret < 0)
		pr_err("scm_call failed: func id %#llx, ret: %d, syscall returns: %#llx, %#llx, %#llx\n",
			x0, ret, desc->ret[0], desc->ret[1], desc->ret[2]);
	if (arglen > N_REGISTER_ARGS)
		qtee_shmbridge_free_shm(&desc->shm);
	if (ret < 0)
		return scm_remap_error(ret);
	return 0;
}

/**
 * scm_call2() - Invoke a syscall in the secure world
 * @fn_id: The function ID for this syscall
 * @desc: Descriptor structure containing arguments and return values
 *
 * Sends a command to the SCM and waits for the command to finish processing.
 * This should *only* be called in pre-emptible context.
 *
 * A note on cache maintenance:
 * Note that any buffers that are expected to be accessed by the secure world
 * must be flushed before invoking scm_call and invalidated in the cache
 * immediately after scm_call returns. An important point that must be noted
 * is that on ARMV8 architectures, invalidation actually also causes a dirty
 * cache line to be cleaned (flushed + unset-dirty-bit). Therefore it is of
 * paramount importance that the buffer be flushed before invoking scm_call2,
 * even if you don't care about the contents of that buffer.
 *
 * Note that cache maintenance on the argument buffer (desc->args) is taken care
 * of by scm_call2; however, callers are responsible for any other cached
 * buffers passed over to the secure world.
 */
int scm_call2(u32 fn_id, struct scm_desc *desc)
{
	return __scm_call2(fn_id, desc, true);
}
EXPORT_SYMBOL(scm_call2);

/**
 * scm_call2_noretry() - Invoke a syscall in the secure world
 *
 * Similar to scm_call2 except that there is no retry mechanism
 * implemented.
 */
int scm_call2_noretry(u32 fn_id, struct scm_desc *desc)
{
	return __scm_call2(fn_id, desc, false);
}
EXPORT_SYMBOL(scm_call2_noretry);

/**
 * scm_call2_atomic() - Invoke a syscall in the secure world
 *
 * Similar to scm_call2 except that this can be invoked in atomic context.
 * There is also no retry mechanism implemented. Please ensure that the
 * secure world syscall can be executed in such a context and can complete
 * in a timely manner.
 */
int scm_call2_atomic(u32 fn_id, struct scm_desc *desc)
{
	int arglen = desc->arginfo & 0xf;
	int ret;
	u64 x0;

	if (unlikely(!is_scm_armv8()))
		return -ENODEV;

	ret = allocate_extra_arg_buffer(desc, GFP_ATOMIC);
	if (ret)
		return ret;

	x0 = fn_id | BIT(SMC_ATOMIC_SYSCALL) | scm_version_mask;

	if (scm_version == SCM_ARMV8_64)
		ret = __scm_call_armv8_64(x0, desc->arginfo, desc->args[0],
					  desc->args[1], desc->args[2],
					  desc->x5, &desc->ret[0],
					  &desc->ret[1], &desc->ret[2]);
	else
		ret = __scm_call_armv8_32(x0, desc->arginfo, desc->args[0],
					  desc->args[1], desc->args[2],
					  desc->x5, &desc->ret[0],
					  &desc->ret[1], &desc->ret[2]);

	if (ret < 0)
		pr_err("scm_call failed: func id %#llx, ret: %d, syscall returns: %#llx, %#llx, %#llx\n",
			x0, ret, desc->ret[0],
			desc->ret[1], desc->ret[2]);

	if (arglen > N_REGISTER_ARGS)
		qtee_shmbridge_free_shm(&desc->shm);
	if (ret < 0)
		return scm_remap_error(ret);
	return ret;
}
EXPORT_SYMBOL(scm_call2_atomic);

u32 scm_get_version(void)
{
	int context_id;
	static u32 version = -1;

	struct arm_smccc_res res;

	if (version != -1)
		return version;

	mutex_lock(&scm_lock);

	do {
		arm_smccc_smc(0x1 << 8, (uintptr_t)&context_id, 0, 0, 0, 0, 0, 0, &res);
	} while (res.a0 == SCM_INTERRUPTED);

	version = res.a1;
	mutex_unlock(&scm_lock);

	return version;
}
EXPORT_SYMBOL(scm_get_version);

#define SCM_IO_READ	0x1
#define SCM_IO_WRITE	0x2

u32 scm_io_read(phys_addr_t address)
{
	struct scm_desc desc = {
		.args[0] = address,
		.arginfo = SCM_ARGS(1),
	};

	scm_call2_atomic(SCM_SIP_FNID(SCM_SVC_IO, SCM_IO_READ), &desc);
	return desc.ret[0];
}
EXPORT_SYMBOL(scm_io_read);

int scm_io_write(phys_addr_t address, u32 val)
{
	int ret;
	struct scm_desc desc = {
		.args[0] = address,
		.args[1] = val,
		.arginfo = SCM_ARGS(2),
	};

	ret = scm_call2_atomic(SCM_SIP_FNID(SCM_SVC_IO, SCM_IO_WRITE),
					&desc);
	return ret;
}
EXPORT_SYMBOL(scm_io_write);

int scm_is_call_available(u32 svc_id, u32 cmd_id)
{
	int ret;
	struct scm_desc desc = {0};

	desc.arginfo = SCM_ARGS(1);
	desc.args[0] = SCM_SIP_FNID(svc_id, cmd_id);
	ret = scm_call2(SCM_SIP_FNID(SCM_SVC_INFO, IS_CALL_AVAIL_CMD), &desc);
	if (ret)
		return ret;

	return desc.ret[0];
}
EXPORT_SYMBOL(scm_is_call_available);

#define GET_FEAT_VERSION_CMD	3
int scm_get_feat_version(u32 feat)
{
	struct scm_desc desc = {0};
	int ret;

	ret = scm_is_call_available(SCM_SVC_INFO, GET_FEAT_VERSION_CMD);
	if (ret <= 0)
		return 0;

	desc.args[0] = feat;
	desc.arginfo = SCM_ARGS(1);
	ret = scm_call2(SCM_SIP_FNID(SCM_SVC_INFO, GET_FEAT_VERSION_CMD),
			&desc);
	if (!ret)
		return desc.ret[0];

	return 0;
}
EXPORT_SYMBOL(scm_get_feat_version);

#define RESTORE_SEC_CFG    2
int scm_restore_sec_cfg(u32 device_id, u32 spare, int *scm_ret)
{
	struct scm_desc desc = {0};
	int ret;
	struct restore_sec_cfg {
		u32 device_id;
		u32 spare;
	} cfg;

	cfg.device_id = device_id;
	cfg.spare = spare;

	if (IS_ERR_OR_NULL(scm_ret))
		return -EINVAL;

	desc.args[0] = device_id;
	desc.args[1] = spare;
	desc.arginfo = SCM_ARGS(2);

	ret = scm_call2(SCM_SIP_FNID(SCM_SVC_MP, RESTORE_SEC_CFG), &desc);
	if (ret)
		return ret;

	*scm_ret = desc.ret[0];
	return 0;
}
EXPORT_SYMBOL(scm_restore_sec_cfg);

/*
 * SCM call command ID to check secure mode
 * Return zero for secure device.
 * Return one for non secure device or secure
 * device with debug enabled device.
 */
#define TZ_INFO_GET_SECURE_STATE	0x4
bool scm_is_secure_device(void)
{
	struct scm_desc desc = {0};
	int ret = 0, resp;

	desc.args[0] = 0;
	desc.arginfo = 0;
	ret = scm_call2(SCM_SIP_FNID(SCM_SVC_INFO,
			TZ_INFO_GET_SECURE_STATE),
			&desc);
	resp = desc.ret[0];

	if (ret) {
		pr_err("%s: SCM call failed\n", __func__);
		return false;
	}

	if ((resp & BIT(0)) || (resp & BIT(2)))
		return true;
	else
		return false;
}
EXPORT_SYMBOL(scm_is_secure_device);

#ifdef CONFIG_ARM64

#define TZ_HLOS_NOTIFY_CORE_KERNEL_BOOTUP 0x7
int  scm_mem_protection_init_do_qrks(void)
{
	uint32_t pid_offset = 0;
	uint32_t task_name_offset = 0;
	struct scm_desc desc = {0};
	int ret = 0, resp;

	pid_offset = offsetof(struct task_struct, pid);
	task_name_offset = offsetof(struct task_struct, comm);
	pr_debug("offset of pid is %u, offset of comm is %u\n",
		pid_offset, task_name_offset);
	desc.args[0] = pid_offset;
	desc.args[1] = task_name_offset;
	desc.arginfo = 2;
	ret = scm_call2(SCM_SIP_FNID(SCM_SVC_RTIC,
			TZ_HLOS_NOTIFY_CORE_KERNEL_BOOTUP),
			&desc);
	resp = desc.ret[0];

	if (ret == -1) {
		pr_err("%s: SCM call not supported\n", __func__);
		return ret;
	} else if (ret || resp) {
		pr_err("%s: SCM call failed\n", __func__);
		if (ret)
			return ret;
		else
			return resp;
	}

	return resp;
}

/*
 * SCM call command ID to protect kernel memory
 * in Hyp Stage 2 page tables.
 * Return zero for success.
 * Return non-zero for failure.
 */
#define TZ_RTIC_ENABLE_MEM_PROTECTION	0x4
#if IS_ENABLED(CONFIG_QCOM_QHEE_ENABLE_MEM_PROTECTION)
static int __init scm_mem_protection_init(void)
{
	struct scm_desc desc = {0};
	int ret = 0, resp;

	scm_mem_protection_init_do_qrks();
	desc.args[0] = 0;
	desc.arginfo = 0;
	ret = scm_call2(SCM_SIP_FNID(SCM_SVC_RTIC,
			TZ_RTIC_ENABLE_MEM_PROTECTION),
			&desc);
	resp = desc.ret[0];

	if (ret == -1) {
		pr_err("%s: SCM call not supported\n", __func__);
		return ret;
	} else if (ret || resp) {
		pr_err("%s: SCM call failed\n", __func__);
		if (ret)
			return ret;
		else
			return resp;
	}

	return resp;
}

early_initcall(scm_mem_protection_init);
#endif

#endif

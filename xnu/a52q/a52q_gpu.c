/*
 * A52 GPU phase 1 (docs/A52Q-GPU.md): Adreno 618 clock/CX power probe.
 * Included at the end of sweet_rpmh.c on A52 only. Does nothing unless the
 * boot-arg a52qgpu=N (1..8) is set; levels are cumulative:
 *   1  read-only snapshot of the GCC GPU branch clocks; GPUCC registers are
 *      read only if gcc_gpu_cfg_ahb_clk is already running (else stop).
 *   2  enable gcc_gpu_cfg_ahb_clk if needed, then the GPUCC snapshot.
 *   3  CX GDSC on, GMU RCG on CXO, GPUCC ahb/cxo/cx_gmu branches, then the
 *      GPU memory path (DDR AXI, MEMNOC) in the Linux GMU order; snapshot
 *      again. SNOC DVM is never enabled (Linux does not use it for the GPU).
 *   4  read-only GPU SMMU (0x05040000) identification and stream-match /
 *      context-bank occupancy (which banks the hypervisor or bootloader use).
 *   5  phase 2 (GMU boot): GMU memory + page tables, one free GPU SMMU
 *      context bank for the GMU kernel stream (SID 5), RSCC/PDC RPMh
 *      sequencer ucode, legacy TCM load of a618_gmu.bin (delivered in the
 *      ADT node /a52q-gpu-fw by the payload tool, never in git), CM3 start
 *      (gate: CM3_FW_INIT_RESULT 0xBABEFACE), then HFI queues and the first
 *      two legacy HFI messages (INIT, FW_VER) must be acknowledged.
 *   6  phase 3 (GX through the GMU): read-only cmd-db gfx/cx/mx ARC tables and
 *      BCM addresses first; after CM3 boot the kgsl hfi-use-reg GX rail vote
 *      (BOOT_SLUMBER_OPTION, GX/MX vote index, OOB boot_slumber); after
 *      INIT/FW_VER the v1 perf table, the A618 bw table and TEST; then
 *      OOB_GPU (gate: GX GDSC on and kgsl gx_is_on) and the default DCVS
 *      level (180 MHz). GPUCC_GX_GDSCR is only read: the GMU switches GX.
 *   7  phase 4: with OOB_GPU still held after DCVS and GX re-checked on, map the
 *      GPU registers (0x05000000) and read RBBM/CP/GBIF/SECVID state twice, 1 s
 *      apart (gate: the CP always-on counter advances). No GX register writes.
 *   8  phase 5: still under OOB_GPU, hand the pinned a615_zap (ADT zap-mdt/zap-b02)
 *      to TrustZone PAS 13 (is_supported, init_image, mem_setup into the
 *      reserved pil_gpu_mem 0x93b15000, auth_and_reset; gate: TZ accepts it).
 *      5b: first query-only controls (INFO is_call_available, is_supported for
 *      PAS 1/4/9/18/13); is_supported(13) is logged but no longer gates init,
 *      as in Linux adreno zap_shader_load_mdt (V89r8 got rc 0 res 0).
 * Nothing executes on the GPU core yet; SQE, CP and leaving secure mode are later phases. Phase 2 follows kgsl (a6xx_gmu_fw_start, _load_gmu_rpmh_ucode,
 * hfi_init/hfi_start, A618 values) and mainline msm a6xx_gmu.c as register
 * references; SMMU bank and GMU page-table mechanics are modelled on
 * ios-flame sweet_a6xx.c (MIT, Copyright the ios-flame authors). Offsets: LineageOS android_kernel_samsung_sm7125 f6bbda4
 * (gcc-atoll.c, gpucc-sdmmagpie.c, atoll-gdsc.dtsi, sdmmagpie-gpu.dtsi);
 * sequence modelled on ios-flame sweet_a6xx.c power_cx (MIT, A640).
 * Each step that writes hardware is logged first and preceded by a pause
 * longer than the 30 s /var dev-log sync, so a hang still leaves the last
 * step on disk.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <arm/caches_internal.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern ppnum_t pmap_find_phys(pmap_t pmap, addr64_t va);
extern kern_return_t thread_terminate(thread_t);
extern void a52q_devlog(const char *fmt, ...);

int a52q_gpu_probe_start(void);
static void a52g_thread(void *arg, wait_result_t result);
static uint32_t a52g_rd(vm_offset_t base, uint32_t off);
static void a52g_wr(vm_offset_t base, uint32_t off, uint32_t val);
static void a52g_sleep(unsigned ms);
static bool a52g_wait(vm_offset_t base, uint32_t off, uint32_t mask, uint32_t want, unsigned us);
static bool a52g_branch(const char *name, vm_offset_t base, uint32_t off);
static void a52g_gcc_snapshot(const char *when);
static void a52g_gpucc_snapshot(const char *when);
static bool a52g_cx_power(void);
static void a52g_smmu_snapshot(void);
static uint32_t a52g_gmu_rd(uint32_t dw);
static void a52g_gmu_wr(uint32_t dw, uint32_t val);
static bool a52g_gmu_poll(uint32_t dw, uint32_t mask, uint32_t want, unsigned ms);
static void a52g_pw(uint32_t off, uint32_t val);
static uint32_t a52g_pr(uint32_t off);
static void a52g_pw64(uint32_t off, uint64_t val);
static uint32_t a52g_le32(const uint8_t *p);
static const uint8_t *a52g_gmu_firmware(void);
static void a52g_map(uint32_t l3, uint32_t va, uint64_t pa, uint32_t len, bool priv);
static bool a52g_gmu_memory(void);
static void a52g_smmu_fault_log(const char *when);
static bool a52g_smmu_gmu_bank(void);
static void a52g_rpmh_ucode(void);
static void a52g_gmu_state(const char *when);
static bool a52g_gmu_start(const uint8_t *fw);
static void a52g_hfi_table(void);
static int a52g_hfi_drain(uint32_t q, uint32_t seq, uint32_t *ack_err, uint32_t *ack_val);
static int a52g_hfi_send(uint32_t id, uint32_t *msg, uint32_t ndw, uint32_t *ack_val);
static bool a52g_hfi(void);
static bool a52g_phase2(void);
static int a52g_arc(const char *res, uint16_t *val, unsigned *num);
static bool a52g_arc_votes(const char *what, const uint16_t *pri, unsigned npri, const uint16_t *sec, unsigned nsec,
    const uint16_t *vlvl, unsigned n, uint32_t *votes);
static bool a52g_votes(void);
static bool a52g_oob(unsigned req, const char *name);
static void a52g_oob_clear(unsigned req);
static bool a52g_gx_state(const char *when);
static bool a52g_gfx_rail_on(void);
static bool a52g_hfi_tables(void);
static bool a52g_phase3(void);
static void a52g_gx_regs(const char *when);
static uint64_t a52g_gx_always_on(void);
static bool a52g_phase4(void);
static void a52g_smc(uint64_t *x);
static int64_t a52g_scm_fn(uint64_t fn, uint64_t arginfo, uint64_t a, uint64_t b, uint64_t c, uint64_t *res);
static int64_t a52g_scm(uint32_t cmd, uint64_t arginfo, uint64_t a, uint64_t b, uint64_t c, uint64_t *res);
static void a52g_scm_controls(void);
static bool a52g_zap_firmware(const uint8_t **mdt, unsigned *mlen, const uint8_t **b02, unsigned *blen);
static bool a52g_phase5(void);

#define A52G_GCC_PA        0x00100000u
#define A52G_GCC_LEN       0x80000u
#define A52G_GPUCC_PA      0x05090000u
#define A52G_GPUCC_LEN     0x9000u
#define A52G_SMMU_PA       0x05040000u
#define A52G_SMMU_LEN      0x10000u

/* GCC (gcc-atoll.c) branch control registers: bit 31 CLK_OFF, bit 0 enable. */
#define GCC_GPU_CFG_AHB    0x71004u
#define GCC_DDRSS_GPU_AXI  0x4452cu
#define GCC_GPU_MEMNOC_GFX 0x7100cu
#define GCC_GPU_SNOC_DVM   0x71018u

/* GPUCC (gpucc-sdmmagpie.c, atoll-gdsc.dtsi). */
#define GPUCC_GX_GDSCR     0x100cu
#define GPUCC_CX_GDSCR     0x106cu
#define GPUCC_AHB          0x1078u
#define GPUCC_CX_GMU       0x1098u
#define GPUCC_CXO          0x109cu
#define GPUCC_GMU_RCG      0x1120u

#define CLK_OFF            (1u << 31)
#define GDSC_PWR_ON        (1u << 31)

/* ---- phase 2 (GMU) ---- */
#define A52G_GMU_PA        0x0506a000u  /* sdmmagpie-gpu.dtsi kgsl_gmu_reg */
#define A52G_GMU_LEN       0x31000u
#define A52G_PDC_CFG_PA    0x0b290000u  /* kgsl_gmu_pdc_cfg */
#define A52G_PDC_SEQ_PA    0x0b490000u  /* kgsl_gmu_pdc_seq */
#define A52G_PDC_LEN       0x10000u
#define A52G_GMU_DW0       (0x6a000u / 4u)  /* GMU window start, in GPU dwords */
#define A52G_GMU_FW_LEN    0x8000u          /* kgsl MAX_GMUFW_SIZE */

/* GMU and RSCC registers: dword offsets from the GPU base (kgsl a6xx_reg.h). */
#define GMU_ITCM_START          0x1b400u
#define GMU_DTCM_START          0x1c400u
#define GMU_FW_VERSION          0x1d3f8u   /* DTCM + 0xff8 */
#define GMU_ICACHE_CONFIG       0x1f400u
#define GMU_DCACHE_CONFIG       0x1f401u
#define GMU_SYS_BUS_CONFIG      0x1f40fu
#define GMU_CM3_SYSRESET        0x1f800u
#define GMU_CM3_BOOT_CONFIG     0x1f801u
#define GMU_CX_WFI_CONFIG       0x1f802u
#define GMU_CM3_FW_INIT_RESULT  0x1f81cu
#define GMU_CM3_CFG             0x1f82du
#define GMU_PWR_COL_FRAME_CTRL  0x1f8c0u
#define GMU_RPMH_CTRL           0x1f8e8u
#define GMU_RPMH_POWER_STATE    0x1f8ecu
#define GMU_PWR_COL_CP_MSG      0x1f900u
#define GMU_PWR_COL_CP_RESP     0x1f901u
#define GMU_HFI_CTRL_STATUS     0x1f980u
#define GMU_HFI_VERSION_INFO    0x1f981u
#define GMU_HFI_SFR_ADDR        0x1f982u
#define GMU_HFI_QTBL_INFO       0x1f984u
#define GMU_HFI_QTBL_ADDR       0x1f985u
#define GMU_HFI_CTRL_INIT       0x1f986u
#define GMU_G2H_INTR_CLR        0x1f991u
#define GMU_G2H_INTR_INFO       0x1f992u
#define GMU_H2G_INTR_SET        0x1f994u
#define GMU_GENERAL_7           0x1f9ccu
#define GMU_RSCC                0x23400u
#define GMU_AHB_FENCE_RANGE_0   0x23b11u
#define GMU_FENCE_RANGE_MASK    0x80a008a0u  /* kgsl GMU_FENCE_RANGE_MASK */
#define GMU_CHIPID              0x06018000u  /* qcom,chipid 0x06010800, GMU packing */
#define GMU_BOOTED              0xbabeface

/* GMU address space (kgsl_gmu.c gmu_vma, A615 family uncached order). */
#define GVA_ICACHE      0x00004000u
#define GVA_DCACHE      0x00044000u
#define GVA_CACHE_LEN   0x3c000u
#define GVA_DUMMY       0x60000000u
#define GVA_HFI         0x60100000u
#define GVA_DUMP        0x60200000u
#define GVA_LOG         0x60300000u

/* One physically contiguous pool, used only through an uncached alias. */
#define POOL_L1         0x00000u
#define POOL_L2_0       0x01000u   /* GMU VA 0..1 GiB */
#define POOL_L2_1       0x02000u   /* GMU VA 1..2 GiB */
#define POOL_L3_LO      0x03000u   /* 0..2 MiB: caches */
#define POOL_L3_600     0x04000u   /* 0x60000000..0x601fffff: dummy, HFI */
#define POOL_L3_602     0x05000u   /* 0x60200000..0x603fffff: dump, log */
#define POOL_DUMMY      0x06000u
#define POOL_LOG        0x07000u
#define POOL_HFI        0x08000u   /* 0x5000: kgsl HFIMEM_SIZE page aligned */
#define POOL_DUMP       0x10000u   /* 16 KiB */
#define POOL_ZAP_META   0x14000u   /* phase 5: zap .mdt for TrustZone (8 KiB, never GMU-mapped) */
#define POOL_LEN        0x16000u

/* ---- phase 5 (zap shader via TrustZone PAS; Linux qcom_scm / mdt_loader,
 * modelled on ios-flame sweet_gpu.c zap_load, MIT) ---- */
#define SCM_SIP_STD(svc, cmd)   (0x42000000ull | ((uint64_t)(svc) << 8) | (cmd))  /* SMCCC std, SMC64, SiP */
#define SCM_SVC_PIL             2u
#define SCM_SVC_INFO            6u
#define SCM_INFO_IS_CALL_AVAIL  1u
#define SCM_FNID(svc, cmd)      (0x02000000ull | ((uint64_t)(svc) << 8) | (cmd))  /* Linux: SCM_SMC_FNID | OWNER_SIP << 24 */
#define PAS_INIT_IMAGE          1u
#define PAS_MEM_SETUP           2u
#define PAS_AUTH_AND_RESET      5u
#define PAS_SHUTDOWN            6u
#define PAS_IS_SUPPORTED        7u
#define PAS_GPU                 13u        /* sdmmagpie-gpu.dtsi qcom,pas-id */
#define SCM_INTERRUPTED         1
#define SCM_EBUSY               (-12)
#define ZAP_REGION_PA           0x93b15000u  /* atoll.dtsi pil_gpu_mem, no-map, outside XNU RAM */
#define ZAP_REGION_LEN          0x2000u
#define CACHES_LEN      (2u * GVA_CACHE_LEN)

/* HFI (kgsl_hfi.h): 4 queues of 4 KiB after a 16-byte aligned table. */
#define HFI_QHDR(q)     (POOL_HFI + 24u + 48u * (q))
#define HFI_QOFF(q)     (224u + 4096u * (q))
#define HFI_QDW         1024u
#define HFI_CMD_Q       0u
#define HFI_MSG_Q       1u
#define HFI_DBG_Q       2u

/* ARM SMMUv2 (4 KiB pages, NUMPAGE 8 on this SMMU: banks at +0x8000). */
#define SMMU_SMR(n)     (0x800u + 4u * (n))
#define SMMU_S2CR(n)    (0xc00u + 4u * (n))
#define SMMU_CBAR(n)    (0x1000u + 4u * (n))
#define SMMU_CBA2R(n)   (0x1800u + 4u * (n))
#define SMMU_CB(n)      (0x8000u + 0x1000u * (n))
#define CB_SCTLR        0x00u
#define CB_TCR2         0x10u
#define CB_TTBR0        0x20u
#define CB_TCR          0x30u
#define CB_MAIR0        0x38u
#define CB_FSR          0x58u
#define CB_FAR          0x60u
#define CB_FSYNR0       0x68u
#define CB_TLBIALL      0x618u
#define CB_TLBSYNC      0x7f0u
#define CB_TLBSTATUS    0x7f4u
#define GMU_SID         5u
#define GMU_SID_MASK    0x400u

/* ---- phase 3 (GX through the GMU): kgsl a6xx_reg.h, kgsl_gmu.c/hfi.c ---- */
#define GMU_BOOT_SLUMBER_OPTION 0x1cbf8u
#define GMU_GX_VOTE_IDX         0x1cbf9u
#define GMU_MX_VOTE_IDX         0x1cbfau
#define GMU_DCVS_ACK_OPTION     0x1cbfcu
#define GMU_DCVS_PERF_SETTING   0x1cbfdu
#define GMU_DCVS_BW_SETTING     0x1cbfeu
#define GMU_DCVS_RETURN         0x1cbffu
#define GMU_SPTPRAC_PWR_CLK_STATUS 0x1f8d0u
#define GMU_AO_HOST_INTR_STATUS 0x23b05u
#define GMU_CX_BUSY_STATUS      0x23b0cu
#define GPU_CC_GX_DOMAIN_MISC   0x24542u
#define GX_OFF_BITS             0xc0u      /* GX_GDSC_POWER_OFF | GX_CLK_OFF */
#define OOB_GPU                 0u         /* A615 family: set BIT(req+16), ack BIT(req+24) */
#define OOB_BOOT_SLUMBER        6u
#define OOB_DCVS                7u
#define A52G_ARC_SLAVE          3u
#define A52G_GX_LEVELS          9u         /* off + 8 sdmmagpie-gpu.dtsi pwrlevels */
#define A52G_GMU_LEVELS         2u
#define A52G_DEFAULT_PERF       1u         /* kgsl: num_pwrlevels - default_pwrlevel - 1 = 180 MHz */

/* ---- phase 4 (read-only GX registers): sdmmagpie-gpu.dtsi kgsl_3d0_reg_memory, kgsl a6xx_reg.h ---- */
#define A52G_GPU_PA                 0x05000000u
#define A52G_GPU_LEN                0x40000u
#define A6XX_RBBM_GBIF_HALT         0x00016u
#define A6XX_RBBM_GBIF_HALT_ACK     0x00017u
#define A6XX_RBBM_SW_RESET_CMD      0x00043u
#define A6XX_RBBM_CLOCK_CNTL        0x000aeu
#define A6XX_RBBM_INT_0_STATUS      0x00201u
#define A6XX_RBBM_STATUS            0x00210u
#define A6XX_RBBM_STATUS3           0x00213u
#define A6XX_RBBM_PERFCTR_CP_0_LO   0x00400u
#define A6XX_CP_RB_BASE             0x00800u
#define A6XX_CP_SQE_CNTL            0x00808u
#define A6XX_CP_HW_FAULT            0x00821u
#define A6XX_CP_PROTECT_STATUS      0x00824u
#define A6XX_CP_STATUS_1            0x00825u
#define A6XX_CP_SQE_INSTR_BASE_LO   0x00830u
#define A6XX_CP_MISC_CNTL           0x00840u
#define A6XX_CP_ALWAYS_ON_COUNTER_LO 0x00980u
#define A6XX_CP_ALWAYS_ON_COUNTER_HI 0x00981u
#define A6XX_GBIF_HALT              0x03c45u
#define A6XX_GBIF_HALT_ACK          0x03c46u
#define A6XX_RBBM_SECVID_TRUST_CNTL 0x0f400u
#define A6XX_RBBM_SECVID_TSB_CNTL   0x0f803u

static struct {
	vm_offset_t gcc, gpucc, smmu;
	vm_offset_t gmu, pdc_cfg, pdc_seq, pool, gpu;
	uint64_t pool_pa;
	int smr, cb;
	uint32_t hfi_seq, hfi_major;
	uint32_t gx_votes[A52G_GX_LEVELS], cx_votes[A52G_GMU_LEVELS];
	uint32_t bcm_cn0, bcm_mc0, bcm_sh0, bcm_acv;
	unsigned level;
	bool started;
} a52g;

#define a52g_log(...) do { printf(__VA_ARGS__); a52q_devlog(__VA_ARGS__); } while (0)

static uint32_t
a52g_rd(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static void
a52g_wr(vm_offset_t base, uint32_t off, uint32_t val)
{
	__asm__ volatile ("dsb sy" ::: "memory");
	*(volatile uint32_t *)(base + off) = val;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static int a52g_sleep_chan;

static void
a52g_sleep(unsigned ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&a52g_sleep_chan, THREAD_UNINT, deadline);
	(void)thread_block(THREAD_CONTINUE_NULL);
}

static bool
a52g_wait(vm_offset_t base, uint32_t off, uint32_t mask, uint32_t want, unsigned us)
{
	for (unsigned i = 0; i <= us; ++i) {
		if ((a52g_rd(base, off) & mask) == want) {
			return true;
		}
		delay(1);
	}
	return false;
}

/* Enable a branch clock (bit 0) and wait for CLK_OFF to clear. */
static bool
a52g_branch(const char *name, vm_offset_t base, uint32_t off)
{
	uint32_t before = a52g_rd(base, off);
	a52g_wr(base, off, before | 1u);
	bool on = a52g_wait(base, off, CLK_OFF, 0, 200);
	a52g_log("A52GPU: %s %#x -> %#x%s\n", name, before, a52g_rd(base, off), on ? "" : " (still off)");
	return on;
}

static void
a52g_gcc_snapshot(const char *when)
{
	a52g_log("A52GPU: gcc %s cfg_ahb %#x ddrss_gpu_axi %#x memnoc_gfx %#x snoc_dvm %#x\n", when,
	    a52g_rd(a52g.gcc, GCC_GPU_CFG_AHB), a52g_rd(a52g.gcc, GCC_DDRSS_GPU_AXI),
	    a52g_rd(a52g.gcc, GCC_GPU_MEMNOC_GFX), a52g_rd(a52g.gcc, GCC_GPU_SNOC_DVM));
}

static void
a52g_gpucc_snapshot(const char *when)
{
	a52g_log("A52GPU: gpucc %s cx_gdsc %#x gx_gdsc %#x gmu_rcg %#x/%#x ahb %#x cxo %#x cx_gmu %#x\n", when,
	    a52g_rd(a52g.gpucc, GPUCC_CX_GDSCR), a52g_rd(a52g.gpucc, GPUCC_GX_GDSCR),
	    a52g_rd(a52g.gpucc, GPUCC_GMU_RCG), a52g_rd(a52g.gpucc, GPUCC_GMU_RCG + 4),
	    a52g_rd(a52g.gpucc, GPUCC_AHB), a52g_rd(a52g.gpucc, GPUCC_CXO), a52g_rd(a52g.gpucc, GPUCC_CX_GMU));
}

/*
 * Linux order (kgsl GMU / msm a6xx_gmu): the CX GDSC ("vddcx") is enabled
 * first, then gmu_clk, cxo_clk, axi_clk (gcc_ddrss_gpu_axi) and memnoc_clk
 * (gcc_gpu_memnoc_gfx). V89r3 (bus clocks first, GDSC collapsed) observed
 * memnoc_gfx and snoc_dvm staying CLK_OFF. Linux never enables
 * gcc_gpu_snoc_dvm_gfx_clk for the GPU, GMU or GPU SMMU, so it is not touched.
 */
static bool
a52g_cx_power(void)
{
	uint32_t gdsc = a52g_rd(a52g.gpucc, GPUCC_CX_GDSCR);
	a52g_wr(a52g.gpucc, GPUCC_CX_GDSCR, gdsc & ~1u); /* clear SW_COLLAPSE */
	bool on = a52g_wait(a52g.gpucc, GPUCC_CX_GDSCR, GDSC_PWR_ON, GDSC_PWR_ON, 100000);
	a52g_log("A52GPU: cx gdsc %#x -> %#x %s\n", gdsc, a52g_rd(a52g.gpucc, GPUCC_CX_GDSCR), on ? "on" : "TIMEOUT");
	if (!on) {
		return false;
	}
	/* GMU core clock from CXO (src 0), divider 1, then latch (CMD_RCGR bit 0). */
	uint32_t cfg = a52g_rd(a52g.gpucc, GPUCC_GMU_RCG + 4);
	a52g_wr(a52g.gpucc, GPUCC_GMU_RCG + 4, (cfg & ~0x71fu) | 1u);
	a52g_wr(a52g.gpucc, GPUCC_GMU_RCG, a52g_rd(a52g.gpucc, GPUCC_GMU_RCG) | 1u);
	bool latched = a52g_wait(a52g.gpucc, GPUCC_GMU_RCG, 1u, 0, 1000);
	a52g_log("A52GPU: gmu rcg cfg %#x -> %#x %s\n", cfg, a52g_rd(a52g.gpucc, GPUCC_GMU_RCG + 4),
	    latched ? "latched" : "UPDATE TIMEOUT");
	bool ok = a52g_branch("gpucc ahb", a52g.gpucc, GPUCC_AHB) &
	    a52g_branch("gpucc cxo", a52g.gpucc, GPUCC_CXO) &
	    a52g_branch("gpucc cx_gmu", a52g.gpucc, GPUCC_CX_GMU);
	/* GPU memory path last, as the GMU driver does after vddcx. */
	bool bus = a52g_branch("gcc ddrss_gpu_axi", a52g.gcc, GCC_DDRSS_GPU_AXI) &
	    a52g_branch("gcc gpu_memnoc_gfx", a52g.gcc, GCC_GPU_MEMNOC_GFX);
	if (!bus) {
		a52g_log("A52GPU: GPU memory path clock did not start with CX on\n");
	}
	return ok && latched && bus;
}

/* ARM SMMUv2 global space: IDR0..2 at 0x20..0x28, SMR at 0x800, S2CR at 0xc00,
 * context banks after the global pages (page size from IDR1 bit 31). */
static void
a52g_smmu_snapshot(void)
{
	uint32_t idr0 = a52g_rd(a52g.smmu, 0x20), idr1 = a52g_rd(a52g.smmu, 0x24), idr2 = a52g_rd(a52g.smmu, 0x28);
	unsigned nsmr = idr0 & 0xffu, ncb = idr1 & 0xffu;
	unsigned pagesize = (idr1 & (1u << 31)) ? 0x10000u : 0x1000u;
	unsigned numpage = 1u << (((idr1 >> 28) & 7u) + 1u);
	a52g_log("A52GPU: smmu idr0 %#x idr1 %#x idr2 %#x sCR0 %#x smr=%u cb=%u page=%#x numpage=%u\n",
	    idr0, idr1, idr2, a52g_rd(a52g.smmu, 0x0), nsmr, ncb, pagesize, numpage);
	for (unsigned i = 0; i < nsmr && i < 64; ++i) {
		uint32_t smr = a52g_rd(a52g.smmu, 0x800 + 4 * i), s2cr = a52g_rd(a52g.smmu, 0xc00 + 4 * i);
		if (smr || s2cr) {
			a52g_log("A52GPU: smmu smr%u %#x s2cr %#x\n", i, smr, s2cr);
		}
	}
	if (pagesize >= A52G_SMMU_LEN) {
		a52g_log("A52GPU: smmu 64 KiB pages do not fit the DT window; skipping the bank scan\n");
		return;
	}
	uint64_t cb_base = (uint64_t)numpage * pagesize;
	for (unsigned i = 0; i < ncb && i < 32; ++i) {
		uint64_t c = cb_base + (uint64_t)i * pagesize;
		if (c + pagesize > A52G_SMMU_LEN) {
			a52g_log("A52GPU: smmu cb%u outside the mapped 64 KiB; stopping the scan\n", i);
			break;
		}
		uint32_t cbar = a52g_rd(a52g.smmu, pagesize + 4 * i); /* GR1 is global page 1 */
		uint32_t sctlr = a52g_rd(a52g.smmu, (uint32_t)c);
		a52g_log("A52GPU: smmu cb%u cbar %#x sctlr %#x\n", i, cbar, sctlr);
	}
}

/* ---- phase 2: GMU boot (level 5) ---- */

static uint32_t
a52g_gmu_rd(uint32_t dw)
{
	return a52g_rd(a52g.gmu, (dw - A52G_GMU_DW0) * 4u);
}

static void
a52g_gmu_wr(uint32_t dw, uint32_t val)
{
	a52g_wr(a52g.gmu, (dw - A52G_GMU_DW0) * 4u, val);
}

static bool
a52g_gmu_poll(uint32_t dw, uint32_t mask, uint32_t want, unsigned ms)
{
	for (unsigned i = 0; i <= ms; ++i) {
		if ((a52g_gmu_rd(dw) & mask) == want) {
			return true;
		}
		delay(1000);
	}
	return false;
}

/* The pool is only touched through its uncached (Device-GRE) alias, with
 * aligned 32-bit accesses: no memset/memcpy on it. */
static void
a52g_pw(uint32_t off, uint32_t val)
{
	*(volatile uint32_t *)(a52g.pool + off) = val;
}

static uint32_t
a52g_pr(uint32_t off)
{
	return *(volatile uint32_t *)(a52g.pool + off);
}

static void
a52g_pw64(uint32_t off, uint64_t val)
{
	a52g_pw(off, (uint32_t)val);
	a52g_pw(off + 4u, (uint32_t)(val >> 32));
}

static uint32_t
a52g_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* a618_gmu.bin comes from the phone's vendor firmware via the payload tool
 * (ADT /a52q-gpu-fw "gmu"); the tool pins its SHA-256. Legacy image: a raw
 * Cortex-M3 vector table (initial SP in DTCM, Thumb reset vector in ITCM). */
static const uint8_t *
a52g_gmu_firmware(void)
{
	DTEntry node;
	void const *prop = NULL;
	unsigned int size = 0;
	if (SecureDTLookupEntry(NULL, "/a52q-gpu-fw", &node) != kSuccess ||
	    SecureDTGetProperty(node, "gmu", &prop, &size) != kSuccess || size != A52G_GMU_FW_LEN) {
		a52g_log("A52GPU: no GMU firmware in the ADT (/a52q-gpu-fw gmu, %u bytes); phase 2 stops\n", size);
		return NULL;
	}
	const uint8_t *fw = prop;
	uint32_t sp = a52g_le32(fw), reset = a52g_le32(fw + 4);
	a52g_log("A52GPU: gmu firmware %u bytes sp %#x reset %#x\n", size, sp, reset);
	if (sp < 0x40000u || sp > 0x44000u || !(reset & 1u) || reset >= 0x4000u) {
		a52g_log("A52GPU: GMU firmware is not a legacy TCM image; phase 2 stops\n");
		return NULL;
	}
	return fw;
}

/* 4 KiB stage-1 page: AF, inner shareable, AttrIndx 0 (MAIR0 0x44, normal
 * non-cacheable); priv: AP 00 (kgsl IOMMU_PRIV), else AP 01. */
static void
a52g_map(uint32_t l3, uint32_t va, uint64_t pa, uint32_t len, bool priv)
{
	for (uint32_t o = 0; o < len; o += 0x1000u) {
		uint32_t idx = ((va + o) >> 12) & 0x1ffu;
		a52g_pw64(l3 + 8u * idx, (pa + o) | (1u << 10) | (3u << 8) | (priv ? 0u : (1u << 6)) | 3u);
	}
}

static bool
a52g_gmu_memory(void)
{
	vm_offset_t pool = 0, caches = 0;
	if (kmem_alloc_contig(kernel_map, &pool, POOL_LEN, PAGE_MASK, 0, 0,
	    KMA_DATA | KMA_ZERO | KMA_PERMANENT, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS ||
	    kmem_alloc(kernel_map, &caches, CACHES_LEN, KMA_DATA | KMA_ZERO | KMA_PERMANENT,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		a52g_log("A52GPU: GMU memory allocation failed\n");
		return false;
	}
	ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)pool);
	if (!pn) {
		a52g_log("A52GPU: GMU pool has no physical page\n");
		return false;
	}
	a52g.pool_pa = ptoa_64(pn);
	flush_dcache64((addr64_t)a52g.pool_pa, POOL_LEN, TRUE);  /* zeroes reach DRAM */
	a52g.pool = ml_io_map((vm_offset_t)a52g.pool_pa, POOL_LEN);
	if (!a52g.pool) {
		a52g_log("A52GPU: GMU pool uncached mapping failed\n");
		return false;
	}
	uint64_t pa = a52g.pool_pa;
	a52g_pw64(POOL_L1 + 0u, (pa + POOL_L2_0) | 3u);
	a52g_pw64(POOL_L1 + 8u, (pa + POOL_L2_1) | 3u);
	a52g_pw64(POOL_L2_0 + 0u, (pa + POOL_L3_LO) | 3u);
	a52g_pw64(POOL_L2_1 + 8u * ((GVA_DUMMY >> 21) & 0x1ffu), (pa + POOL_L3_600) | 3u);
	a52g_pw64(POOL_L2_1 + 8u * ((GVA_DUMP >> 21) & 0x1ffu), (pa + POOL_L3_602) | 3u);
	a52g_map(POOL_L3_600, GVA_DUMMY, pa + POOL_DUMMY, 0x1000u, true);
	a52g_map(POOL_L3_600, GVA_HFI, pa + POOL_HFI, 0x5000u, false);
	a52g_map(POOL_L3_602, GVA_DUMP, pa + POOL_DUMP, 0x4000u, false);
	a52g_map(POOL_L3_602, GVA_LOG, pa + POOL_LOG, 0x1000u, true);
	/* ICACHE then DCACHE (priv), backed by any physical pages. */
	for (uint32_t off = 0; off < CACHES_LEN; off += PAGE_SIZE) {
		pn = pmap_find_phys(kernel_pmap, (addr64_t)(caches + off));
		if (!pn) {
			a52g_log("A52GPU: GMU cache page %#x has no physical page\n", off);
			return false;
		}
		flush_dcache64((addr64_t)ptoa_64(pn), PAGE_SIZE, TRUE);
		for (uint32_t sub = 0; sub < PAGE_SIZE; sub += 0x1000u) {
			uint32_t g = off + sub;
			uint32_t va = g < GVA_CACHE_LEN ? GVA_ICACHE + g : GVA_DCACHE + (g - GVA_CACHE_LEN);
			a52g_map(POOL_L3_LO, va, ptoa_64(pn) + sub, 0x1000u, true);
		}
	}
	a52g_log("A52GPU: gmu memory pool pa %#llx (%#x) caches %#x; tables: l1 %#llx\n",
	    a52g.pool_pa, POOL_LEN, CACHES_LEN, a52g.pool_pa + POOL_L1);
	return true;
}

static void
a52g_smmu_fault_log(const char *when)
{
	if (a52g.cb < 0) {
		return;
	}
	uint32_t c = SMMU_CB((uint32_t)a52g.cb);
	a52g_log("A52GPU: smmu %s cb%d fsr %#x far %#x%08x fsynr0 %#x; gfsr %#x gfsynr0 %#x\n", when, a52g.cb,
	    a52g_rd(a52g.smmu, c + CB_FSR), a52g_rd(a52g.smmu, c + CB_FAR + 4u), a52g_rd(a52g.smmu, c + CB_FAR),
	    a52g_rd(a52g.smmu, c + CB_FSYNR0), a52g_rd(a52g.smmu, 0x48), a52g_rd(a52g.smmu, 0x50));
}

/* First free stream-match register and context bank (V89r4: all five free),
 * stage 1 with stage 2 bypass, AArch64 tables, 32-bit GMU VA (T0SZ 32,
 * walks from level 1). Table walks are non-cacheable: the tables are
 * written through an uncached alias and the GPU SMMU is not assumed
 * coherent (Linux io-pgtable uses NC walks for non-coherent SMMUs). */
static bool
a52g_smmu_gmu_bank(void)
{
	uint32_t idr0 = a52g_rd(a52g.smmu, 0x20), idr1 = a52g_rd(a52g.smmu, 0x24);
	unsigned nsmr = idr0 & 0xffu, ncb = idr1 & 0xffu;
	if ((idr1 & (1u << 31)) || ((idr1 >> 28) & 7u) != 2u || nsmr > 64 || ncb > 8) {
		a52g_log("A52GPU: smmu geometry idr1 %#x differs from V89r4; phase 2 stops\n", idr1);
		return false;
	}
	a52g.smr = a52g.cb = -1;
	for (unsigned i = 0; i < nsmr && a52g.smr < 0; ++i) {
		if (!(a52g_rd(a52g.smmu, SMMU_SMR(i)) >> 31)) {
			a52g.smr = (int)i;
		}
	}
	for (unsigned i = 0; i < ncb && a52g.cb < 0; ++i) {
		if (!(a52g_rd(a52g.smmu, SMMU_CB(i) + CB_SCTLR) & 1u) && !a52g_rd(a52g.smmu, SMMU_CBAR(i))) {
			a52g.cb = (int)i;
		}
	}
	if (a52g.smr < 0 || a52g.cb < 0) {
		a52g_log("A52GPU: smmu has no free smr/cb (smr %d cb %d)\n", a52g.smr, a52g.cb);
		return false;
	}
	uint32_t cb = (uint32_t)a52g.cb, c = SMMU_CB(cb);
	uint64_t ttbr = a52g.pool_pa + POOL_L1;
	a52g_wr(a52g.smmu, c + CB_SCTLR, 0);
	a52g_wr(a52g.smmu, SMMU_CBA2R(cb), 1u);                                   /* VA64 */
	a52g_wr(a52g.smmu, SMMU_CBAR(cb), (1u << 16) | (0xfu << 12) | (3u << 8) | (cb + 1u));
	a52g_wr(a52g.smmu, c + CB_TCR2, (7u << 15) | 2u);                         /* SEP upstream, 40-bit PA */
	a52g_wr(a52g.smmu, c + CB_TTBR0, (uint32_t)ttbr);
	a52g_wr(a52g.smmu, c + CB_TTBR0 + 4u, (uint32_t)(ttbr >> 32));
	a52g_wr(a52g.smmu, c + CB_TCR, 32u | (2u << 12) | (1u << 23));             /* T0SZ 32, NC walks, OSH, EPD1 */
	a52g_wr(a52g.smmu, c + CB_MAIR0, 0x0000ff44u);
	a52g_wr(a52g.smmu, c + CB_FSR, 0xffffffffu);
	a52g_wr(a52g.smmu, c + CB_SCTLR, 1u | 2u | 4u | 0x20u | 0x40u);           /* M TRE AFE CFRE CFIE */
	a52g_wr(a52g.smmu, c + CB_TLBIALL, 0);
	a52g_wr(a52g.smmu, c + CB_TLBSYNC, 0);
	bool synced = a52g_wait(a52g.smmu, c + CB_TLBSTATUS, 1u, 0, 10000);
	a52g_wr(a52g.smmu, SMMU_S2CR((uint32_t)a52g.smr), cb);
	a52g_wr(a52g.smmu, SMMU_SMR((uint32_t)a52g.smr), (1u << 31) | (GMU_SID_MASK << 16) | GMU_SID);
	a52g_log("A52GPU: smmu smr%d %#x s2cr %#x -> cb%d cbar %#x cba2r %#x sctlr %#x tcr %#x tcr2 %#x ttbr0 %#x%08x %s\n",
	    a52g.smr, a52g_rd(a52g.smmu, SMMU_SMR((uint32_t)a52g.smr)), a52g_rd(a52g.smmu, SMMU_S2CR((uint32_t)a52g.smr)),
	    a52g.cb, a52g_rd(a52g.smmu, SMMU_CBAR(cb)), a52g_rd(a52g.smmu, SMMU_CBA2R(cb)),
	    a52g_rd(a52g.smmu, c + CB_SCTLR), a52g_rd(a52g.smmu, c + CB_TCR), a52g_rd(a52g.smmu, c + CB_TCR2),
	    a52g_rd(a52g.smmu, c + CB_TTBR0 + 4u), a52g_rd(a52g.smmu, c + CB_TTBR0), synced ? "tlb synced" : "TLB SYNC TIMEOUT");
	return (a52g_rd(a52g.smmu, SMMU_SMR((uint32_t)a52g.smr)) >> 31) && (a52g_rd(a52g.smmu, c + CB_SCTLR) & 1u);
}

/* kgsl _load_gmu_rpmh_ucode for the A618 (TCS3 CMD0_DATA+4 = 2, PDC
 * address offset 0x30090); RSCC offsets relative to GMU_RSCC. */
static void
a52g_rpmh_ucode(void)
{
	static const uint32_t rscc[][2] = {
		{ 0x0004, 1u << 24 }, { 0x000b, 1 }, { 0x000e, 0 }, { 0x000d, 0 }, { 0x0010, 0 }, { 0x000f, 0 },
		{ 0x0012, 0x80000000u }, { 0x0011, 0 }, { 0x0100, 0 }, { 0x0008, 0x4520 }, { 0x0009, 0x4510 },
		{ 0x000a, 0x4514 }, { 0x0180, 0xa7a506a0u }, { 0x0181, 0xa1e6a6e7u }, { 0x0182, 0xa2e081e1u },
		{ 0x0183, 0xe9a982e2u }, { 0x0184, 0x0020e8a8u },
	};
	static const uint32_t seq[] = { 0xfebea1e1u, 0xa5a4a3a2u, 0x8382a6e0u, 0xbce3e284u, 0x002081fcu };
	static const uint32_t pdc[][2] = {
		{ 0x1573, 7 }, { 0x1574, 0 }, { 0x1572, 0 }, { 0x1575, 0x10108 }, { 0x1576, 0x30010 },
		{ 0x1577, 1 }, { 0x1579, 0x10108 }, { 0x157a, 0x30000 }, { 0x157b, 0 }, { 0x157d, 0x10108 },
		{ 0x157e, 0x30090 }, { 0x157f, 0 },
		{ 0x15d7, 7 }, { 0x15d8, 0 }, { 0x15d6, 0 }, { 0x15d9, 0x10108 }, { 0x15da, 0x30010 },
		{ 0x15db, 2 }, { 0x15dd, 0x10108 }, { 0x15de, 0x30000 }, { 0x15df, 2 }, { 0x15e1, 0x10108 },
		{ 0x15e2, 0x30090 }, { 0x15e3, 3 },
		{ 0x1148, 0 }, { 0x1140, 0x80000001u },
	};
	a52g_log("A52GPU: rscc status0 %#x seq_busy %#x before ucode\n", a52g_gmu_rd(GMU_RSCC + 0x4u),
	    a52g_gmu_rd(GMU_RSCC + 0x101u));
	for (unsigned i = 0; i < sizeof(rscc) / sizeof(rscc[0]); ++i) {
		a52g_gmu_wr(GMU_RSCC + rscc[i][0], rscc[i][1]);
	}
	for (unsigned i = 0; i < sizeof(seq) / sizeof(seq[0]); ++i) {
		a52g_wr(a52g.pdc_seq, 4u * i, seq[i]);
	}
	for (unsigned i = 0; i < sizeof(pdc) / sizeof(pdc[0]); ++i) {
		a52g_wr(a52g.pdc_cfg, 4u * pdc[i][0], pdc[i][1]);
	}
	a52g_log("A52GPU: rpmh ucode written: rscc seq0 %#x pdc seq0 %#x pdc enable %#x\n",
	    a52g_gmu_rd(GMU_RSCC + 0x180u), a52g_rd(a52g.pdc_seq, 0), a52g_rd(a52g.pdc_cfg, 4u * 0x1140u));
}

static void
a52g_gmu_state(const char *when)
{
	a52g_log("A52GPU: gmu %s init_result %#x fw_version %#x rpmh_state %#x hfi_status %#x hfi_version %#x g2h %#x\n",
	    when, a52g_gmu_rd(GMU_CM3_FW_INIT_RESULT), a52g_gmu_rd(GMU_FW_VERSION), a52g_gmu_rd(GMU_RPMH_POWER_STATE),
	    a52g_gmu_rd(GMU_HFI_CTRL_STATUS), a52g_gmu_rd(GMU_HFI_VERSION_INFO), a52g_gmu_rd(GMU_G2H_INTR_INFO));
	a52g_log("A52GPU: gmu %s log %#x %#x %#x %#x dummy %#x\n", when, a52g_pr(POOL_LOG), a52g_pr(POOL_LOG + 4u),
	    a52g_pr(POOL_LOG + 8u), a52g_pr(POOL_LOG + 12u), a52g_pr(POOL_DUMMY));
	a52g_smmu_fault_log(when);
}

/* kgsl a6xx_gmu_fw_start (cold boot, TCM_BOOT) after the RPMh ucode. */
static bool
a52g_gmu_start(const uint8_t *fw)
{
	a52g_gmu_wr(GMU_GENERAL_7, 1u);                 /* TCM retention */
	for (uint32_t i = 0; i < A52G_GMU_FW_LEN / 4u; ++i) {
		a52g_gmu_wr(GMU_ITCM_START + i, a52g_le32(fw + 4u * i));
	}
	unsigned bad = 0;
	for (uint32_t i = 0; i < A52G_GMU_FW_LEN / 4u; i += 97u) {
		bad += a52g_gmu_rd(GMU_ITCM_START + i) != a52g_le32(fw + 4u * i);
	}
	a52g_log("A52GPU: gmu firmware in TCM: itcm[0] %#x itcm[1] %#x, %u sampled mismatches\n",
	    a52g_gmu_rd(GMU_ITCM_START), a52g_gmu_rd(GMU_ITCM_START + 1u), bad);
	if (bad) {
		return false;
	}
	a52g_hfi_table();
	a52g_gmu_wr(GMU_CM3_FW_INIT_RESULT, 0);
	a52g_gmu_wr(GMU_CM3_BOOT_CONFIG, 2u);           /* TCM_BOOT */
	a52g_gmu_wr(GMU_HFI_QTBL_ADDR, GVA_HFI);
	a52g_gmu_wr(GMU_HFI_QTBL_INFO, 1u);
	a52g_gmu_wr(GMU_AHB_FENCE_RANGE_0, GMU_FENCE_RANGE_MASK);
	a52g_gmu_wr(GMU_CM3_CFG, 0x4052u);
	a52g_gmu_wr(GMU_HFI_SFR_ADDR, GMU_CHIPID);
	a52g_gmu_wr(GMU_PWR_COL_CP_MSG, GVA_LOG | 0u);  /* LOGMEM 4K: (4K / 4K) - 1 */
	/* a6xx_gmu_power_config: no idle level programmed, RPMh client on. */
	a52g_gmu_wr(GMU_SYS_BUS_CONFIG, 1u);
	a52g_gmu_wr(GMU_ICACHE_CONFIG, 1u);
	a52g_gmu_wr(GMU_DCACHE_CONFIG, 1u);
	a52g_gmu_wr(GMU_PWR_COL_FRAME_CTRL, 0x9c40400u);
	a52g_gmu_wr(GMU_RPMH_CTRL, a52g_gmu_rd(GMU_RPMH_CTRL) | 0xf11u);
	/* a6xx_gmu_start */
	a52g_gmu_wr(GMU_CX_WFI_CONFIG, 0);
	a52g_gmu_wr(GMU_CM3_SYSRESET, 1u);
	a52g_gmu_wr(GMU_PWR_COL_CP_RESP, 0);
	a52g_gmu_wr(GMU_CM3_SYSRESET, 0);
	bool booted = a52g_gmu_poll(GMU_CM3_FW_INIT_RESULT, 0xffffffffu, GMU_BOOTED, 2000);
	a52g_gmu_state(booted ? "booted" : "boot-timeout");
	a52g_log("A52GPU: GMU CM3 %s (init result %#x)\n", booted ? "BOOTED" : "DID NOT BOOT",
	    a52g_gmu_rd(GMU_CM3_FW_INIT_RESULT));
	return booted;
}

/* kgsl hfi_init with the legacy (A630/A615 family) queue ids. */
static void
a52g_hfi_table(void)
{
	static const uint32_t type[4] = { 0u | (10u << 8), 4u | (10u << 8), 5u | (40u << 8), 1u | (20u << 8) };
	a52g_pw(POOL_HFI + 0u, 0);           /* version */
	a52g_pw(POOL_HFI + 4u, 216u / 4u);   /* table size (dwords) */
	a52g_pw(POOL_HFI + 8u, 6u);          /* qhdr0 offset */
	a52g_pw(POOL_HFI + 12u, 12u);        /* qhdr size */
	a52g_pw(POOL_HFI + 16u, 4u);         /* num_q */
	a52g_pw(POOL_HFI + 20u, 4u);         /* num_active_q */
	for (uint32_t q = 0; q < 4u; ++q) {
		uint32_t h = HFI_QHDR(q);
		a52g_pw(h + 0u, q < 3u ? 1u : 0u);     /* DSP queue disabled */
		a52g_pw(h + 4u, GVA_HFI + HFI_QOFF(q));
		a52g_pw(h + 8u, type[q]);
		a52g_pw(h + 12u, HFI_QDW);
		for (uint32_t w = 16u; w < 48u; w += 4u) {
			a52g_pw(h + w, (w >= 24u && w <= 32u) ? 1u : 0u);  /* rx_wm tx_wm rx_req = 1 */
		}
	}
}

/* Read every message in queue q; returns the number read, records the ack
 * (V1 type 2, V2 type 1) whose request sequence number is seq. */
static int
a52g_hfi_drain(uint32_t q, uint32_t seq, uint32_t *ack_err, uint32_t *ack_val)
{
	uint32_t h = HFI_QHDR(q), base = POOL_HFI + HFI_QOFF(q);
	int n = 0;
	while (n < 16 && a52g_pr(h + 40u) != a52g_pr(h + 44u)) {
		uint32_t rd = a52g_pr(h + 40u), hdr = a52g_pr(base + 4u * (rd % HFI_QDW));
		uint32_t size = (hdr >> 8) & 0xffu, buf[8] = { 0 };
		if (size == 0 || size > 64u || rd >= HFI_QDW) {
			a52g_log("A52GPU: hfi q%u bad message hdr %#x at %u (write %u)\n", q, hdr, rd, a52g_pr(h + 44u));
			a52g_pw(h + 40u, a52g_pr(h + 44u));
			break;
		}
		for (uint32_t i = 0; i < size; ++i) {
			if (i < 8u) {
				buf[i] = a52g_pr(base + 4u * rd);
			}
			rd = (rd + 1u) % HFI_QDW;
		}
		if (a52g.hfi_major >= 2u) {
			rd = ((rd + 3u) & ~3u) % HFI_QDW;
		}
		a52g_pw(h + 40u, rd);
		++n;
		uint32_t mtype = (hdr >> 16) & 0xfu;
		a52g_log("A52GPU: hfi rx q%u id %u type %u size %u seq %u: %#x %#x %#x %#x\n", q, hdr & 0xffu, mtype, size,
		    hdr >> 20, buf[1], buf[2], buf[3], buf[4]);
		if (ack_err && (mtype == 2u || mtype == 1u) && ((buf[1] >> 20) & 0xfffu) == seq) {
			*ack_err = buf[2];
			*ack_val = size > 3u ? buf[3] : 0;
		}
	}
	return n;
}

/* kgsl hfi_send_cmd: write the command, ring HOST2GMU, wait for the
 * message-queue interrupt bit, then read the ack. Returns the ack's error
 * word, or -1 without an ack. */
static int
a52g_hfi_send(uint32_t id, uint32_t *msg, uint32_t ndw, uint32_t *ack_val)
{
	uint32_t seq = ++a52g.hfi_seq & 0xfffu, h = HFI_QHDR(HFI_CMD_Q), base = POOL_HFI + HFI_QOFF(HFI_CMD_Q);
	msg[0] = (seq << 20) | (ndw << 8) | id;   /* type 0: command */
	uint32_t wr = a52g_pr(h + 44u);
	for (uint32_t i = 0; i < ndw; ++i) {
		a52g_pw(base + 4u * wr, msg[i]);
		wr = (wr + 1u) % HFI_QDW;
	}
	if (a52g.hfi_major >= 2u) {
		for (; wr % 4u; wr = (wr + 1u) % HFI_QDW) {
			a52g_pw(base + 4u * wr, 0xfafafafau);
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	a52g_pw(h + 44u, wr);
	a52g_gmu_wr(GMU_H2G_INTR_SET, 1u);
	bool irq = a52g_gmu_poll(GMU_G2H_INTR_INFO, 1u, 1u, 1000);
	a52g_gmu_wr(GMU_G2H_INTR_CLR, 1u);
	uint32_t err = 0xffffffffu;
	*ack_val = 0;
	int n = a52g_hfi_drain(HFI_MSG_Q, seq, &err, ack_val);
	a52g_log("A52GPU: hfi msg %u seq %u: %s, %d replies, ack err %#x val %#x (cmd read %u write %u)\n", id, seq,
	    irq ? "msgq irq" : "NO MSGQ IRQ", n, err, *ack_val, a52g_pr(h + 40u), a52g_pr(h + 44u));
	return err == 0xffffffffu ? -1 : (int)err;
}

static bool
a52g_hfi(void)
{
	uint32_t msg[5], val = 0;
	a52g.hfi_major = (a52g_gmu_rd(GMU_HFI_VERSION_INFO) >> 28) & 0xfu;
	a52g_gmu_wr(GMU_HFI_CTRL_INIT, 1u);
	bool up = a52g_gmu_poll(GMU_HFI_CTRL_STATUS, 1u, 1u, 2000);
	a52g_log("A52GPU: hfi ctrl status %#x %s, hfi version %#x (major %u)\n", a52g_gmu_rd(GMU_HFI_CTRL_STATUS),
	    up ? "QUEUES UP" : "INIT TIMEOUT", a52g_gmu_rd(GMU_HFI_VERSION_INFO), a52g.hfi_major);
	if (!up) {
		a52g_gmu_state("hfi-timeout");
		return false;
	}
	/* H2F_MSG_INIT: seg 0, GMU dump buffer, GMU_COLD_BOOT (1). */
	msg[1] = 0;
	msg[2] = GVA_DUMP;
	msg[3] = 0x4000u;
	msg[4] = 1u;
	int init = a52g_hfi_send(0u, msg, 5u, &val);
	/* H2F_MSG_FW_VER: supported version 1.10 (mainline a6xx_hfi_get_fw_version). */
	msg[1] = (1u << 28) | (1u << 19) | (1u << 17);
	int ver = a52g_hfi_send(1u, msg, 2u, &val);
	uint32_t fwver = val;
	(void)a52g_hfi_drain(HFI_DBG_Q, 0, NULL, NULL);
	a52g_gmu_state("after-hfi");
	a52g_log("A52GPU: hfi INIT %s (%d), FW_VER %s (%d) gmu fw %#x\n", init == 0 ? "ACKED" : "FAILED", init,
	    ver == 0 ? "ACKED" : "FAILED", ver, fwver);
	return init == 0 && ver == 0;
}

/* Read one ARC (slave 3) rail level table from cmd-db: aux data is a
 * zero-padded little-endian u16 list (kgsl rpmh_arc_cmds counting rule). */
static int
a52g_arc(const char *res, uint16_t *val, unsigned *num)
{
	uint32_t key[2] = { 0, 0 };
	for (unsigned i = 0; i < 8 && res[i]; ++i) {
		key[i / 4] |= (uint32_t)(uint8_t)res[i] << (8u * (i % 4));
	}
	unsigned matches = 0;
	for (unsigned i = 0; i < 8; ++i) {
		uint32_t h = 8u + 16u * i;
		unsigned slave = rh_db16(h);
		if (!slave) {
			break;
		}
		uint32_t entries = RH_DB_HEADER + rh_db16(h + 2), aux = RH_DB_HEADER + rh_db16(h + 4);
		unsigned count = rh_db16(h + 6);
		if (slave < 3 || slave > 5 || (entries & 3u) || !rh_range(entries, count * RH_DB_ENTRY) || !rh_range(aux, 0)) {
			a52g_log("A52GPU: malformed cmd-db slave header %u\n", i);
			return EINVAL;
		}
		if (slave != A52G_ARC_SLAVE) {
			continue;
		}
		for (unsigned j = 0; j < count; ++j) {
			uint32_t e = entries + RH_DB_ENTRY * j;
			if (rh_read(rh_db, e) != key[0] || rh_read(rh_db, e + 4) != key[1]) {
				continue;
			}
			uint32_t addr = rh_read(rh_db, e + 16), off = aux + rh_db16(e + 22), len = rh_db16(e + 20);
			if ((addr >> 16) != A52G_ARC_SLAVE || len < 4u || len > 32u || (len & 1u) || (off & 1u) || !rh_range(off, len)) {
				a52g_log("A52GPU: invalid ARC entry %s addr %#x aux %#x len %u\n", res, addr, off, len);
				return EINVAL;
			}
			for (unsigned k = 0; k < 16u; ++k) {
				val[k] = k < len / 2u ? rh_db16(off + 2u * k) : 0;
			}
			unsigned n = 1;
			for (; n < len / 2u; ++n) {
				if (val[n - 1] != 0 && val[n] == 0) {
					break;
				}
			}
			*num = n;
			++matches;
			a52g_log("A52GPU: arc %s addr %#x %u levels: %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u\n", res, addr, n,
			    val[0], val[1], val[2], val[3], val[4], val[5], val[6], val[7], val[8], val[9], val[10], val[11],
			    val[12], val[13], val[14], val[15]);
		}
	}
	if (matches != 1) {
		a52g_log("A52GPU: arc %s lookup matches=%u; refusing\n", res, matches);
		return ENODEV;
	}
	return 0;
}

/* kgsl setup_volt_dependency_tbl: ARC_VOTE_SET(pri idx, sec idx, pri vlvl). */
static bool
a52g_arc_votes(const char *what, const uint16_t *pri, unsigned npri, const uint16_t *sec, unsigned nsec,
    const uint16_t *vlvl, unsigned n, uint32_t *votes)
{
	if (n > npri || nsec == 0) {
		a52g_log("A52GPU: %s: %u levels but rail has %u (sec %u)\n", what, n, npri, nsec);
		return false;
	}
	for (unsigned i = 0; i < n; ++i) {
		unsigned k = 0, j = 0;
		while (k < npri && pri[k] < vlvl[i]) {
			++k;
		}
		if (k == npri) {
			a52g_log("A52GPU: %s level %u vlvl %u above the rail table\n", what, i, vlvl[i]);
			return false;
		}
		while (j + 1u < nsec && sec[j] < pri[k]) {
			++j;
		}
		votes[i] = ((uint32_t)pri[k] << 16) | (j << 8) | k;
		a52g_log("A52GPU: %s vote[%u] vlvl %u -> %#x\n", what, i, vlvl[i], votes[i]);
	}
	return true;
}

/* Read-only: cmd-db ARC tables and BCM addresses for the perf/bw tables. */
static bool
a52g_votes(void)
{
	/* RPMh VLVL per GPU level (gpucc-sdmmagpie gfx3d rate_max, sdmmagpie-gpu.dtsi
	 * 180..825 MHz) with kgsl's off level first; GMU levels off and 200 MHz. */
	static const uint16_t gx_vlvl[A52G_GX_LEVELS] = { 0, 48, 64, 128, 192, 256, 320, 384, 416 };
	static const uint16_t cx_vlvl[A52G_GMU_LEVELS] = { 0, 48 };
	uint16_t gfx[16], cx[16], mx[16];
	unsigned ngfx = 0, ncx = 0, nmx = 0;
	if (__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
		a52g_log("A52GPU: RPMh busy; no cmd-db read\n");
		return false;
	}
	int err = rh_map();
	if (!err) {
		err = a52g_arc("gfx.lvl", gfx, &ngfx);
	}
	if (!err) {
		err = a52g_arc("cx.lvl", cx, &ncx);
	}
	if (!err) {
		err = a52g_arc("mx.lvl", mx, &nmx);
	}
	if (!err) {
		err = a52bcm_lookup("CN0", &a52g.bcm_cn0);
	}
	if (!err) {
		err = a52bcm_lookup("MC0", &a52g.bcm_mc0);
	}
	if (!err) {
		err = a52bcm_lookup("SH0", &a52g.bcm_sh0);
	}
	if (!err) {
		err = a52bcm_lookup("ACV", &a52g.bcm_acv);
	}
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	a52g_log("A52GPU: cmd-db read %s (errno %d): bcm CN0 %#x MC0 %#x SH0 %#x ACV %#x\n", err ? "FAILED" : "ok", err,
	    a52g.bcm_cn0, a52g.bcm_mc0, a52g.bcm_sh0, a52g.bcm_acv);
	if (err) {
		return false;
	}
	return a52g_arc_votes("gx", gfx, ngfx, mx, nmx, gx_vlvl, A52G_GX_LEVELS, a52g.gx_votes) &&
	       a52g_arc_votes("cx", cx, ncx, mx, nmx, cx_vlvl, A52G_GMU_LEVELS, a52g.cx_votes);
}

/* kgsl a6xx_gmu_oob_set/clear, A615 family encoding. */
static bool
a52g_oob(unsigned req, const char *name)
{
	uint32_t check = 1u << (req + 24u);
	a52g_gmu_wr(GMU_H2G_INTR_SET, 1u << (req + 16u));
	bool ok = a52g_gmu_poll(GMU_G2H_INTR_INFO, check, check, 1000);
	a52g_gmu_wr(GMU_G2H_INTR_CLR, check);
	a52g_log("A52GPU: oob %s set: %s (g2h %#x)\n", name, ok ? "ACKED" : "TIMEOUT", a52g_gmu_rd(GMU_G2H_INTR_INFO));
	return ok;
}

static void
a52g_oob_clear(unsigned req)
{
	a52g_gmu_wr(GMU_H2G_INTR_SET, 1u << (req + 24u));
}

/* kgsl a6xx_gmu_gx_is_on (SPTPRAC_PWR_CLK_STATUS) plus the GX GDSC itself;
 * read only, never written. */
static bool
a52g_gx_state(const char *when)
{
	uint32_t gdscr = a52g_rd(a52g.gpucc, GPUCC_GX_GDSCR), pwr = a52g_gmu_rd(GMU_SPTPRAC_PWR_CLK_STATUS);
	bool on = (gdscr & GDSC_PWR_ON) && !(pwr & GX_OFF_BITS);
	a52g_log("A52GPU: gx %s: %s gx_gdscr %#x sptprac_pwr_clk %#x gx_domain_misc %#x rpmh_state %#x ao_host_intr %#x cx_busy %#x\n",
	    when, on ? "GX ON" : "gx off", gdscr, pwr, a52g_gmu_rd(GPU_CC_GX_DOMAIN_MISC), a52g_gmu_rd(GMU_RPMH_POWER_STATE),
	    a52g_gmu_rd(GMU_AO_HOST_INTR_STATUS), a52g_gmu_rd(GMU_CX_BUSY_STATUS));
	a52g_smmu_fault_log(when);
	return on;
}

/* kgsl a6xx_gmu_gfx_rail_on (qcom,gpu-quirk-hfi-use-reg): right after CM3 boot. */
static bool
a52g_gfx_rail_on(void)
{
	uint32_t vote = a52g.gx_votes[A52G_DEFAULT_PERF];
	a52g_gmu_wr(GMU_BOOT_SLUMBER_OPTION, 0);        /* OOB_BOOT_OPTION */
	a52g_gmu_wr(GMU_GX_VOTE_IDX, vote & 0xffu);
	a52g_gmu_wr(GMU_MX_VOTE_IDX, (vote >> 8) & 0xffu);
	bool ok = a52g_oob(OOB_BOOT_SLUMBER, "boot_slumber");
	if (!ok) {
		a52g_oob_clear(OOB_BOOT_SLUMBER);
	}
	(void)a52g_gx_state("after-rail-on");
	return ok;
}

/* kgsl hfi_start tail for HFI v1: PERF_TBL v1, BW_VOTE_TBL (mainline
 * a618_build_bw_table values, cmd-db BCM addresses), TEST (hfi-use-reg). */
static bool
a52g_hfi_tables(void)
{
	static const uint32_t gx_khz[A52G_GX_LEVELS] = { 0, 180000, 267000, 355000, 430000, 565000, 650000, 800000, 825000 };
	static const uint32_t cx_khz[A52G_GMU_LEVELS] = { 0, 200000 };
	static uint32_t msg[160];
	uint32_t val = 0;
	for (unsigned i = 0; i < 160u; ++i) {
		msg[i] = 0;
	}
	msg[1] = A52G_GX_LEVELS;
	msg[2] = A52G_GMU_LEVELS;
	for (unsigned i = 0; i < A52G_GX_LEVELS; ++i) {
		msg[3 + 2 * i] = a52g.gx_votes[i];
		msg[4 + 2 * i] = gx_khz[i];
	}
	for (unsigned i = 0; i < A52G_GMU_LEVELS; ++i) {
		msg[35 + 2 * i] = a52g.cx_votes[i];
		msg[36 + 2 * i] = cx_khz[i];
	}
	int perf = a52g_hfi_send(4u, msg, 43u, &val);
	for (unsigned i = 0; i < 160u; ++i) {
		msg[i] = 0;
	}
	msg[1] = 1u;                 /* bw_level_num */
	msg[2] = 1u;                 /* cnoc_cmds_num */
	msg[3] = 3u;                 /* ddr_cmds_num */
	msg[4] = 1u;                 /* cnoc_wait_bitmask */
	msg[5] = 1u;                 /* ddr_wait_bitmask */
	msg[6] = a52g.bcm_cn0;       /* cnoc_cmd_addrs[6] */
	msg[12] = 0x40000000u;       /* cnoc_cmd_data[0][0] */
	msg[18] = 0x60000001u;       /* cnoc_cmd_data[1][0] */
	msg[24] = a52g.bcm_mc0;      /* ddr_cmd_addrs[8] */
	msg[25] = a52g.bcm_sh0;
	msg[26] = a52g.bcm_acv;
	msg[32] = msg[33] = msg[34] = 0x40000000u;  /* ddr_cmd_data[0][0..2] */
	int bw = a52g_hfi_send(3u, msg, 160u, &val);
	int test = a52g_hfi_send(5u, msg, 1u, &val);
	(void)a52g_hfi_drain(HFI_DBG_Q, 0, NULL, NULL);
	a52g_log("A52GPU: hfi PERF_TBL %s (%d), BW_TBL %s (%d), TEST %s (%d)\n", perf == 0 ? "ACKED" : "FAILED", perf,
	    bw == 0 ? "ACKED" : "FAILED", bw, test == 0 ? "ACKED" : "FAILED", test);
	return perf == 0 && bw == 0 && test == 0;
}

/* Read-only GX register snapshot (kgsl a6xx_reg.h dword offsets from 0x05000000). */
static void
a52g_gx_regs(const char *when)
{
	static const struct { uint32_t dw; const char *name; } regs[] = {
		{ A6XX_RBBM_STATUS, "rbbm_status" }, { A6XX_RBBM_STATUS3, "rbbm_status3" },
		{ A6XX_RBBM_INT_0_STATUS, "rbbm_int0" }, { A6XX_RBBM_CLOCK_CNTL, "rbbm_clock_cntl" },
		{ A6XX_RBBM_SW_RESET_CMD, "rbbm_sw_reset" }, { A6XX_RBBM_GBIF_HALT, "rbbm_gbif_halt" },
		{ A6XX_RBBM_GBIF_HALT_ACK, "rbbm_gbif_halt_ack" }, { A6XX_GBIF_HALT, "gbif_halt" },
		{ A6XX_GBIF_HALT_ACK, "gbif_halt_ack" }, { A6XX_RBBM_SECVID_TRUST_CNTL, "secvid_trust_cntl" },
		{ A6XX_RBBM_SECVID_TSB_CNTL, "secvid_tsb_cntl" }, { A6XX_CP_SQE_CNTL, "cp_sqe_cntl" },
		{ A6XX_CP_SQE_INSTR_BASE_LO, "cp_sqe_base_lo" }, { A6XX_CP_SQE_INSTR_BASE_LO + 1u, "cp_sqe_base_hi" },
		{ A6XX_CP_RB_BASE, "cp_rb_base" }, { A6XX_CP_HW_FAULT, "cp_hw_fault" },
		{ A6XX_CP_PROTECT_STATUS, "cp_protect_status" }, { A6XX_CP_STATUS_1, "cp_status_1" },
		{ A6XX_CP_MISC_CNTL, "cp_misc_cntl" }, { A6XX_RBBM_PERFCTR_CP_0_LO, "perfctr_cp0_lo" },
	};
	for (unsigned i = 0; i < sizeof(regs) / sizeof(regs[0]); i += 4u) {
		a52g_log("A52GPU: gxreg %s %s %#x %s %#x %s %#x %s %#x\n", when,
		    regs[i].name, a52g_rd(a52g.gpu, regs[i].dw * 4u), regs[i + 1u].name, a52g_rd(a52g.gpu, regs[i + 1u].dw * 4u),
		    regs[i + 2u].name, a52g_rd(a52g.gpu, regs[i + 2u].dw * 4u), regs[i + 3u].name, a52g_rd(a52g.gpu, regs[i + 3u].dw * 4u));
	}
}

static uint64_t
a52g_gx_always_on(void)
{
	uint32_t hi = a52g_rd(a52g.gpu, A6XX_CP_ALWAYS_ON_COUNTER_HI * 4u), lo, hi2;
	for (unsigned i = 0; i < 4u; ++i) {
		lo = a52g_rd(a52g.gpu, A6XX_CP_ALWAYS_ON_COUNTER_LO * 4u);
		hi2 = a52g_rd(a52g.gpu, A6XX_CP_ALWAYS_ON_COUNTER_HI * 4u);
		if (hi2 == hi) {
			break;
		}
		hi = hi2;
	}
	return ((uint64_t)hi << 32) | lo;
}

/* Phase 4 (level 7): with OOB_GPU still held and GX confirmed on, map the GPU
 * register space and read it only (no GX register writes). Gate: the CP
 * always-on counter (19.2 MHz) advances across a 1 s sleep. */
static bool
a52g_phase4(void)
{
	a52g_log("A52GPU: step 12 next: read-only GX register snapshot (OOB_GPU held)\n");
	a52g_sleep(31000);
	if (!a52g_gx_state("before-gx-read")) {
		a52g_log("A52GPU: GX not on; no GX register read\n");
		return false;
	}
	a52g.gpu = ml_io_map(A52G_GPU_PA, A52G_GPU_LEN);
	if (!a52g.gpu) {
		a52g_log("A52GPU: GPU register mapping failed\n");
		return false;
	}
	uint64_t t0 = a52g_gx_always_on();
	a52g_gx_regs("first");
	a52g_sleep(1000);
	uint64_t t1 = a52g_gx_always_on();
	a52g_gx_regs("second");
	(void)a52g_gx_state("after-gx-read");
	a52g_log("A52GPU: gx always-on counter %#llx -> %#llx (+%llu in ~1 s; 19.2 MHz expected ~19200000)\n",
	    (unsigned long long)t0, (unsigned long long)t1, (unsigned long long)(t1 - t0));
	return t1 > t0 && t0 != 0xffffffffffffffffull;
}

/* SMCCC call with the QCOM A6 quirk: x0..x6 in, x0..x3 and x6 out. */
static void
a52g_smc(uint64_t *x)
{
	register uint64_t x0 __asm__("x0") = x[0];
	register uint64_t x1 __asm__("x1") = x[1];
	register uint64_t x2 __asm__("x2") = x[2];
	register uint64_t x3 __asm__("x3") = x[3];
	register uint64_t x4 __asm__("x4") = x[4];
	register uint64_t x5 __asm__("x5") = x[5];
	register uint64_t x6 __asm__("x6") = x[6];
	__asm__ volatile ("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6) : :
	    "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory");
	x[0] = x0;
	x[1] = x1;
	x[2] = x2;
	x[3] = x3;
	x[6] = x6;
}

/* Linux qcom_scm-smc: resubmit on INTERRUPTED (x0 = 1, session in x6), retry
 * EBUSY. Returns x0 (0 = call done); *res = x1 (the service's result). */
static int64_t
a52g_scm_fn(uint64_t fn, uint64_t arginfo, uint64_t a, uint64_t b, uint64_t c, uint64_t *res)
{
	uint64_t x[7];
	for (unsigned busy = 0; busy < 20u; ++busy) {
		uint64_t a0 = fn, a6 = 0;
		for (unsigned i = 0; i < 100000u; ++i) {
			x[0] = a0;
			x[1] = arginfo;
			x[2] = a;
			x[3] = b;
			x[4] = c;
			x[5] = 0;
			x[6] = a6;
			a52g_smc(x);
			if ((int64_t)x[0] != SCM_INTERRUPTED) {
				break;
			}
			a0 = x[0];
			a6 = x[6];
		}
		if ((int64_t)x[0] != SCM_EBUSY) {
			break;
		}
		a52g_sleep(30);
	}
	*res = x[1];
	return (int64_t)x[0];
}

/* PIL (PAS) service call. */
static int64_t
a52g_scm(uint32_t cmd, uint64_t arginfo, uint64_t a, uint64_t b, uint64_t c, uint64_t *res)
{
	return a52g_scm_fn(SCM_SIP_STD(SCM_SVC_PIL, cmd), arginfo, a, b, c, res);
}

/* Phase 5b controls, queries only (V89r8: is_supported(13) rc 0 res 0).
 * INFO is_call_available (Linux __qcom_scm_is_call_available, ARM_64) for the
 * INFO call itself and each PAS command, then is_supported for PAS ids whose
 * images this firmware does load (adsp 1, modem 4, venus 9, cdsp 18). If all
 * answer 0, the caller (EL1 under the hypervisor) is the likely cause; if the
 * others answer 1, TZ only reports PAS 13 as unsupported. Nothing is loaded. */
static void
a52g_scm_controls(void)
{
	static const uint32_t cmds[] = { PAS_INIT_IMAGE, PAS_MEM_SETUP, PAS_AUTH_AND_RESET, PAS_SHUTDOWN, PAS_IS_SUPPORTED };
	static const uint32_t pas[] = { 1u, 4u, 9u, 18u, PAS_GPU };
	uint64_t res = 0;
	int64_t rc = a52g_scm_fn(SCM_SIP_STD(SCM_SVC_INFO, SCM_INFO_IS_CALL_AVAIL), 1u,
	    SCM_FNID(SCM_SVC_INFO, SCM_INFO_IS_CALL_AVAIL), 0, 0, &res);
	a52g_log("A52GPU: scm info is_call_available(info %#llx) rc %lld res %llu\n",
	    (unsigned long long)SCM_FNID(SCM_SVC_INFO, SCM_INFO_IS_CALL_AVAIL), (long long)rc, (unsigned long long)res);
	for (unsigned i = 0; i < sizeof(cmds) / sizeof(cmds[0]); ++i) {
		res = 0;
		rc = a52g_scm_fn(SCM_SIP_STD(SCM_SVC_INFO, SCM_INFO_IS_CALL_AVAIL), 1u, SCM_FNID(SCM_SVC_PIL, cmds[i]), 0, 0, &res);
		a52g_log("A52GPU: scm info is_call_available(pil cmd %u, %#llx) rc %lld res %llu\n", cmds[i],
		    (unsigned long long)SCM_FNID(SCM_SVC_PIL, cmds[i]), (long long)rc, (unsigned long long)res);
	}
	for (unsigned i = 0; i < sizeof(pas) / sizeof(pas[0]); ++i) {
		res = 0;
		rc = a52g_scm(PAS_IS_SUPPORTED, 1u, pas[i], 0, 0, &res);
		a52g_log("A52GPU: scm pas is_supported(%u) rc %lld res %llu\n", pas[i], (long long)rc, (unsigned long long)res);
	}
}

static bool
a52g_zap_firmware(const uint8_t **mdt, unsigned *mlen, const uint8_t **b02, unsigned *blen)
{
	DTEntry node;
	void const *m = NULL, *s = NULL;
	unsigned int ms = 0, ss = 0;
	if (SecureDTLookupEntry(NULL, "/a52q-gpu-fw", &node) != kSuccess ||
	    SecureDTGetProperty(node, "zap-mdt", &m, &ms) != kSuccess ||
	    SecureDTGetProperty(node, "zap-b02", &s, &ss) != kSuccess) {
		a52g_log("A52GPU: no zap shader in the ADT (/a52q-gpu-fw zap-mdt/zap-b02); phase 5 stops\n");
		return false;
	}
	const uint8_t *e = m;
	/* ELF32 header + 3 program headers; segment 2 is the one relocatable load segment. */
	uint32_t phoff = a52g_le32(e + 28), seg_filesz = ms >= 0x94u ? a52g_le32(e + phoff + 2u * 32u + 16u) : 0;
	a52g_log("A52GPU: zap mdt %u bytes b02 %u bytes phoff %#x seg2 filesz %#x\n", ms, ss, phoff, seg_filesz);
	if (ms < 0x94u || ms > 0x2000u || (ms & 3u) || e[0] != 0x7f || e[1] != 'E' || e[4] != 1u || phoff != 0x34u ||
	    ss == 0 || ss > ZAP_REGION_LEN || (ss & 3u) || seg_filesz != ss) {
		a52g_log("A52GPU: zap shader layout unexpected; phase 5 stops\n");
		return false;
	}
	*mdt = m;
	*mlen = ms;
	*b02 = s;
	*blen = ss;
	return true;
}

/* Phase 5 (level 8): with OOB_GPU held and GX on, hand the zap shader to
 * TrustZone the way Linux qcom_mdt_load + qcom_scm_pas_* do for PAS 13:
 * metadata (.mdt) by physical address, the load segment into the reserved
 * pil_gpu_mem region, then auth-and-reset. The CP does not run yet, so the
 * GPU stays in secure mode here (CP_SET_SECURE_MODE is phase 6); the gate is
 * TrustZone accepting the image. On a failure after init, PAS shutdown. */
static bool
a52g_phase5(void)
{
	const uint8_t *mdt, *b02;
	unsigned mlen, blen;
	uint64_t res = 0;
	a52g_log("A52GPU: step 13 next: zap shader through TrustZone PAS 13 (supported, init image, mem setup, auth)\n");
	a52g_sleep(31000);
	if (!a52g_zap_firmware(&mdt, &mlen, &b02, &blen) || !a52g_gx_state("before-zap")) {
		return false;
	}
	a52g_scm_controls();
	/* Phase 5b: like Linux adreno zap_shader_load_mdt, which never calls
	 * qcom_scm_pas_supported: the answer is logged, init_image decides. */
	int64_t rc = a52g_scm(PAS_IS_SUPPORTED, 1u, PAS_GPU, 0, 0, &res);
	a52g_log("A52GPU: scm pas is_supported(13) rc %lld res %llu%s\n", (long long)rc, (unsigned long long)res,
	    res == 1u ? "" : " (not reported; continuing to init_image like Linux)");
	if (rc != 0) {
		return false;
	}
	for (unsigned i = 0; i < mlen; i += 4u) {
		a52g_pw(POOL_ZAP_META + i, a52g_le32(mdt + i));
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	rc = a52g_scm(PAS_INIT_IMAGE, 2u | (2u << 6), PAS_GPU, a52g.pool_pa + POOL_ZAP_META, 0, &res);
	a52g_log("A52GPU: scm pas init_image(13, meta pa %#llx) rc %lld res %#llx\n",
	    (unsigned long long)(a52g.pool_pa + POOL_ZAP_META), (long long)rc, (unsigned long long)res);
	if (rc != 0 || res != 0) {
		return false;
	}
	/* Linux __qcom_mdt_load (relocatable): mem_setup(start, ALIGN(end, 4K) - start), then copy. */
	uint32_t setup_len = (blen + 0xfffu) & ~0xfffu;
	rc = a52g_scm(PAS_MEM_SETUP, 3u, PAS_GPU, ZAP_REGION_PA, setup_len, &res);
	a52g_log("A52GPU: scm pas mem_setup(13, %#x, %#x) rc %lld res %#llx\n", ZAP_REGION_PA, setup_len,
	    (long long)rc, (unsigned long long)res);
	bool ok = rc == 0 && res == 0;
	vm_offset_t zap = ok ? ml_io_map(ZAP_REGION_PA, ZAP_REGION_LEN) : 0;
	if (ok && !zap) {
		a52g_log("A52GPU: zap region mapping failed\n");
		ok = false;
	}
	if (ok) {
		for (unsigned i = 0; i < setup_len; i += 4u) {
			a52g_wr(zap, i, i < blen ? a52g_le32(b02 + i) : 0);
		}
		unsigned bad = 0;
		for (unsigned i = 0; i < blen; i += 4u) {
			bad += a52g_rd(zap, i) != a52g_le32(b02 + i);
		}
		a52g_log("A52GPU: zap segment %u bytes at %#x, %u readback mismatches\n", blen, ZAP_REGION_PA, bad);
		ok = bad == 0;
	}
	if (ok) {
		rc = a52g_scm(PAS_AUTH_AND_RESET, 1u, PAS_GPU, 0, 0, &res);
		a52g_log("A52GPU: scm pas auth_and_reset(13) rc %lld res %#llx\n", (long long)rc, (unsigned long long)res);
		ok = rc == 0 && res == 0;
	}
	if (!ok) {
		rc = a52g_scm(PAS_SHUTDOWN, 1u, PAS_GPU, 0, 0, &res);
		a52g_log("A52GPU: scm pas shutdown(13) rc %lld res %#llx\n", (long long)rc, (unsigned long long)res);
	}
	(void)a52g_gx_state("after-zap");
	a52g_gx_regs("after-zap");
	return ok;
}

/* Phase 3: after phase 2 (GMU booted with the GX rail voted, HFI up). Gate:
 * GX GDSC on and kgsl's gx_is_on after OOB_GPU. GPUCC_GX_GDSCR is only read. */
static bool
a52g_phase3(void)
{
	a52g_log("A52GPU: step 9 next: HFI perf table, bw table, TEST\n");
	a52g_sleep(31000);
	if (!a52g_hfi_tables()) {
		a52g_gmu_state("tables-failed");
		return false;
	}
	(void)a52g_gx_state("after-tables");
	a52g_log("A52GPU: step 10 next: OOB GPU (GMU powers GX)\n");
	a52g_sleep(31000);
	bool acked = a52g_oob(OOB_GPU, "gpu");
	bool gate = acked && a52g_gx_state("after-oob-gpu");
	a52g_gmu_state("after-oob-gpu");
	if (acked) {
		a52g_log("A52GPU: step 11 next: DCVS default level %u (180 MHz), bw 0\n", A52G_DEFAULT_PERF);
		a52g_sleep(31000);
		a52g_gmu_wr(GMU_DCVS_ACK_OPTION, 0);           /* DCVS_ACK_NONBLOCK */
		a52g_gmu_wr(GMU_DCVS_PERF_SETTING, (A52G_DEFAULT_PERF & 0xffu) | (3u << 28));  /* CLKSET_OPTION_ATLEAST */
		a52g_gmu_wr(GMU_DCVS_BW_SETTING, 0);           /* BW_VOTE(0) */
		bool dcvs = a52g_oob(OOB_DCVS, "dcvs");
		a52g_log("A52GPU: dcvs %s return %#x\n", dcvs ? "ACKED" : "TIMEOUT", a52g_gmu_rd(GMU_DCVS_RETURN));
		a52g_oob_clear(OOB_DCVS);
		bool gx_dcvs = a52g_gx_state("after-dcvs");
		if (a52g.level >= 7) {
			bool regs = gx_dcvs && a52g_phase4();
			a52g_log("A52GPU: PHASE 4 %s\n", regs ? "GATE MET: GX registers readable, always-on counter running" :
			    "stopped before the gate");
			if (regs && a52g.level >= 8) {
				bool zap = a52g_phase5();
				a52g_log("A52GPU: PHASE 5 %s\n", zap ? "GATE MET: TrustZone authenticated the zap shader (PAS 13)" :
				    "stopped before the gate");
			}
		}
		a52g_oob_clear(OOB_GPU);
		a52g_sleep(2000);
		(void)a52g_gx_state("after-oob-gpu-clear");
	} else {
		a52g_oob_clear(OOB_GPU);
	}
	(void)a52g_hfi_drain(HFI_DBG_Q, 0, NULL, NULL);
	(void)a52g_hfi_drain(HFI_MSG_Q, 0, NULL, NULL);
	return gate;
}

static bool
a52g_phase2(void)
{
	const uint8_t *fw = a52g_gmu_firmware();
	if (!fw) {
		return false;
	}
	if (a52g.level >= 6 && !a52g_votes()) {
		a52g_log("A52GPU: phase 3 needs the cmd-db rail tables; stopping before any GMU write\n");
		return false;
	}
	a52g.gmu = ml_io_map(A52G_GMU_PA, A52G_GMU_LEN);
	a52g.pdc_cfg = ml_io_map(A52G_PDC_CFG_PA, A52G_PDC_LEN);
	a52g.pdc_seq = ml_io_map(A52G_PDC_SEQ_PA, A52G_PDC_LEN);
	if (!a52g.gmu || !a52g.pdc_cfg || !a52g.pdc_seq) {
		a52g_log("A52GPU: GMU/PDC mapping failed\n");
		return false;
	}
	a52g.smr = a52g.cb = -1;
	a52g_log("A52GPU: phase 2: gmu init_result %#x sysreset %#x rpmh_state %#x hfi_status %#x\n",
	    a52g_gmu_rd(GMU_CM3_FW_INIT_RESULT), a52g_gmu_rd(GMU_CM3_SYSRESET), a52g_gmu_rd(GMU_RPMH_POWER_STATE),
	    a52g_gmu_rd(GMU_HFI_CTRL_STATUS));
	if (!a52g_gmu_memory()) {
		return false;
	}
	a52g_log("A52GPU: step 5 next: GPU SMMU context bank for the GMU kernel stream (SID 5)\n");
	a52g_sleep(31000);
	if (!a52g_smmu_gmu_bank()) {
		return false;
	}
	a52g_smmu_fault_log("after-bank");
	a52g_log("A52GPU: step 6 next: RSCC/PDC RPMh sequencer ucode\n");
	a52g_sleep(31000);
	a52g_rpmh_ucode();
	a52g_log("A52GPU: step 7 next: GMU firmware into TCM and CM3 start\n");
	a52g_sleep(31000);
	if (!a52g_gmu_start(fw)) {
		return false;
	}
	if (a52g.level >= 6) {
		a52g_log("A52GPU: step 7b next: GX rail vote %#x and OOB boot_slumber\n", a52g.gx_votes[A52G_DEFAULT_PERF]);
		a52g_sleep(31000);
		if (!a52g_gfx_rail_on()) {
			return false;
		}
	}
	a52g_log("A52GPU: step 8 next: HFI queues, INIT and FW_VER messages\n");
	a52g_sleep(31000);
	return a52g_hfi();
}

static void
a52g_thread(void *arg, wait_result_t result)
{
	(void)arg;
	(void)result;
	unsigned delay_s = 60;
	(void)PE_parse_boot_argn("a52qgpudelay", &delay_s, sizeof(delay_s));
	a52g_log("A52GPU: phase 1 probe level %u starts in %u s\n", a52g.level, delay_s);
	a52g_sleep(delay_s * 1000u);
	a52g.gcc = ml_io_map(A52G_GCC_PA, A52G_GCC_LEN);
	a52g.gpucc = ml_io_map(A52G_GPUCC_PA, A52G_GPUCC_LEN);
	a52g.smmu = ml_io_map(A52G_SMMU_PA, A52G_SMMU_LEN);
	if (!a52g.gcc || !a52g.gpucc || !a52g.smmu) {
		a52g_log("A52GPU: MMIO mapping failed\n");
		goto out;
	}
	a52g_gcc_snapshot("boot");
	bool ahb_on = !(a52g_rd(a52g.gcc, GCC_GPU_CFG_AHB) & CLK_OFF);
	if (!ahb_on) {
		if (a52g.level < 2) {
			a52g_log("A52GPU: gcc_gpu_cfg_ahb_clk is off; level 1 stops before GPUCC\n");
			goto out;
		}
		a52g_log("A52GPU: step 2 next: enable gcc_gpu_cfg_ahb_clk\n");
		a52g_sleep(31000);
		if (!a52g_branch("gcc gpu_cfg_ahb", a52g.gcc, GCC_GPU_CFG_AHB)) {
			goto out;
		}
	}
	a52g_gpucc_snapshot("boot");
	if (a52g.level >= 3) {
		a52g_log("A52GPU: step 3 next: CX GDSC, GMU clocks, then GPU memory path clocks\n");
		a52g_sleep(31000);
		bool cx = a52g_cx_power();
		a52g_gcc_snapshot("after-cx");
		a52g_gpucc_snapshot("after-cx");
		a52g_log("A52GPU: CX power %s\n", cx ? "UP" : "FAILED");
		if (!cx) {
			goto out;
		}
	}
	if (a52g.level >= 4) {
		a52g_log("A52GPU: step 4 next: read-only GPU SMMU scan\n");
		a52g_sleep(31000);
		a52g_smmu_snapshot();
	}
	if (a52g.level >= 5) {
		bool gate = a52g_phase2();
		a52g_log("A52GPU: PHASE 2 %s\n", gate ? "GATE MET: GMU booted and answered HFI" : "stopped before the gate");
		if (gate && a52g.level >= 6) {
			bool gx = a52g_phase3();
			a52g_log("A52GPU: PHASE 3 %s\n", gx ? "GATE MET: GX powered on by the GMU" : "stopped before the gate");
		}
	}
	a52g_log("A52GPU: probe level %u done\n", a52g.level);
out:
	(void)thread_terminate(current_thread());
	thread_block(THREAD_CONTINUE_NULL);
}

int
a52q_gpu_probe_start(void)
{
	unsigned level = 0;
	thread_t thread;
	if (a52g.started || !PE_parse_boot_argn("a52qgpu", &level, sizeof(level)) || level == 0) {
		return 0;
	}
	a52g.started = true;
	a52g.level = level > 8 ? 8 : level;
	if (kernel_thread_start(a52g_thread, NULL, &thread) != KERN_SUCCESS) {
		printf("A52GPU: thread start failed\n");
		return -1;
	}
	thread_deallocate(thread);
	return 1;
}

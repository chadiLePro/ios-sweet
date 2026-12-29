/*
 * A52 GPU phase 1 (docs/A52Q-GPU.md): Adreno 618 clock/CX power probe.
 * Included at the end of sweet_rpmh.c on A52 only. Does nothing unless the
 * boot-arg a52qgpu=N (1..12) is set; levels are cumulative:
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
 *   9  phase 6: after the zap, still under OOB_GPU: a GPU SMMU bank for SID 0
 *      over the pool (VA 0x40000000 + offset), a630_sqe.fw (ADT sqe) copied,
 *      kgsl A618 hw init, ring registers, SQE start, CP_ME_INIT, then
 *      CP_SET_SECURE_MODE 0 (gate: both consumed, SECVID_TRUST_CNTL 0).
 *      6b: V89r10's GPU SMR read back 0; the bank now tries mask 0, 0x401,
 *      0x400 on up to two free SMRs and keeps the first that sticks.
 *  10  phase 7: the first commands the CP executes for us: CP_MEM_WRITE of a
 *      marker into the scratch page, then CP_EVENT_WRITE CACHE_FLUSH_TS (no
 *      IRQ bit) with timestamp 1 (gate: the CPU reads both back, no GPU SMMU
 *      fault).
 *  11  phase 8: the 2D blit engine (Mesa fd6/turnip r2d sequence, A618 values):
 *      solid fill of a 64x64 RGBA8 buffer, then a copy of it into a second
 *      buffer, each followed by CCU and CACHE_FLUSH_TS fences (gate: every
 *      pixel matches, both fences seen, no GPU SMMU fault). Ring packets only.
 *  12  phase 9 (GPU present): a patterned byte-range copy test (1024-px rows,
 *      4 KiB pitch, plus a tail row), then the AppleCLCD shadow and the panel
 *      buffer are mapped for the GPU and OOB_GPU stays held. push() then has
 *      the GPU copy the whole shadow into the panel (CPU cache clean, 2D copy,
 *      fence) instead of the CPU row copy. The first 3 presents are compared
 *      with the shadow; a mismatch, fault or 100 ms fence timeout switches
 *      back to the CPU push for the rest of the boot.
 *      V89r15: the copy read stale source lines (old phase 8 fill), so every
 *      byte-range copy now starts with CP_EVENT_WRITE CACHE_INVALIDATE (UCHE).
 *      V89r16: that event is 49 (0x31), not 31; the copy was stale again.
 *      V89r16 also stopped logging ~30 s into phase 10, before its first line;
 *      the table pool is now allocated early with the GMU pool.
 *  13  phase 10 (Metal core, the NativeAdreno ABI of SweetAccelerator): after
 *      phase 9, a page-table pool for 39-bit GPU addresses (GPU bank T0SZ 25 at
 *      this level), per-client 4 GiB windows at (i + 1) * 4 GiB, IBs through
 *      CP_INDIRECT_BUFFER with a CACHE_FLUSH_TS fence, one ring lock shared with
 *      present. Self test: an IB mapped above 4 GiB writes a marker there
 *      (gate: fence and marker seen, no GPU SMMU fault). Then A52Accelerator.cpp
 *      publishes the service named by boot-arg sweetmtl (1 Vulkan only, 2 Metal).
 * Up to level 8 nothing executes on the GPU core; level 9 starts the CP. Phase 2 follows kgsl (a6xx_gmu_fw_start, _load_gmu_rpmh_ucode,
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
#include <kern/locks.h>
#include <sys/errno.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);
extern ppnum_t pmap_find_phys(pmap_t pmap, addr64_t va);
extern kern_return_t thread_terminate(thread_t);
extern void a52q_devlog(const char *fmt, ...);
#include "a52q_ui_bridge.h"
#include "a52q_ui_profile.h"

int a52q_gpu_probe_start(void);
static void a52g_thread(void *arg, wait_result_t result);
static uint32_t a52g_rd(vm_offset_t base, uint32_t off);
static void a52g_wr(vm_offset_t base, uint32_t off, uint32_t val);
/* Pause before each probe step, so a hang is attributable from the log. At
 * level 12 the phases already proven on the phone (1-8, V89r11..V89r14) pause
 * A52G_FAST_STEP_MS instead, so phase 9 starts ~2 min after boot, not ~10.
 * V89r37 boot-arg a52qboot=1: every step ran in trials 7-14, so all of them pause
 * A52G_QUICK_STEP_MS and the GPU is ready before iOS starts (A52PlatformExpert.cpp). */
#define A52G_STEP_MS      31000u
#define A52G_FAST_STEP_MS 2000u
#define A52G_QUICK_STEP_MS 50u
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
static uint32_t a52g_pkt7(uint32_t op, uint32_t cnt);
static void a52g_gpu_wr(uint32_t dw, uint32_t val);
static bool a52g_sqe_firmware(const uint8_t **fw, unsigned *len);
static void a52g_gpu_tables(void);
static bool a52g_smmu_gpu_bank(void);
static void a52g_gpu_fault_log(const char *when);
static bool a52g_ring(const uint32_t *dw, uint32_t n, const char *what);
static bool a52g_phase6(void);
static bool a52g_scratch_poll(uint32_t off, uint32_t want, const char *what);
static bool a52g_phase7(void);
static uint32_t a52g_pkt4(uint32_t reg, uint32_t cnt);
static bool a52g_blit_job(bool fill, uint32_t seq, const char *what);
static bool a52g_phase8(void);
static void a52g_r2d_copy(uint32_t *q, uint32_t *n, uint32_t src, uint32_t dst, uint32_t w, uint32_t h);
static uint32_t a52g_copy_bytes(uint32_t *q, uint32_t src, uint32_t dst, uint32_t bytes, uint32_t seq);
static bool a52g_map_gpu_range(uint32_t table, uint32_t gva, uint64_t base, uint64_t bytes, bool kva);
static bool a52g_phase9(void);
static bool a52g_ring_put(const uint32_t *dw, uint32_t n);
static uint64_t a52g_pr64(uint32_t off);
static void a52m_tw64(uint32_t off, uint64_t val);
static uint64_t a52m_tr64(uint32_t off);
static int64_t a52m_next(bool in_pool, uint32_t off, bool alloc);
static bool a52m_map_page(uint64_t iova, uint64_t pa, bool ro);
static bool a52m_tlb(void);
static void a52m_hang(uint32_t fence);
static bool a52m_stalled(void);
static bool a52g_recover(void);
static bool a52g_phase10(void);
/* Phase 10: the NativeAdreno core for A52Accelerator.cpp (SweetAccelerator). */
bool a52q_v2_ready(void);
extern void a52q_kp(unsigned, int); /* a52q_data_proxy.c, V89r25 display-start checkpoints */
int a52q_v2_window(uint64_t *base, uint64_t *size);
void a52q_v2_window_free(uint64_t base);
bool a52q_v2_map(uint64_t iova, const uint64_t *pages, uint32_t n, bool read_only);
void a52q_v2_unmap(uint64_t iova, uint64_t bytes);
uint32_t a52q_v2_submit(const uint64_t *iova, const uint32_t *dwords, uint32_t n, bool *busy);
int a52q_v2_wait(uint32_t fence, uint64_t timeout_ns);
uint32_t a52q_v2_faults(void);
uint64_t a52q_v2_timestamp(void);
extern int a52q_accel_start(void);
extern void a52q_kt_start(void); /* a52q_data_proxy.c, V89r27 */
extern void a52q_km(unsigned method, unsigned step, uint64_t arg);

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
#define POOL_GPU_L1     0x16000u   /* phase 6: GPU (SID 0) page tables, never GPU-mapped */
#define POOL_GPU_L2     0x17000u   /* GPU VA 1..2 GiB */
#define POOL_GPU_L3     0x18000u   /* GPU VA 0x40000000..0x401fffff */
#define POOL_RING       0x19000u   /* phase 6: 4 KiB ring buffer */
#define POOL_SCRATCH    0x1a000u   /* phase 6: RPTR shadow */
#define POOL_SQE        0x1b000u   /* phase 6: a630_sqe.fw minus its first dword (32 KiB) */
#define POOL_BLIT_A     0x23000u   /* phase 8: 64x64 RGBA8 fill target (16 KiB) */
#define POOL_BLIT_B     0x27000u   /* phase 8: copy target (16 KiB) */
#define POOL_GPU_END    0x2b000u   /* GPU-mapped pool range ends here */
#define POOL_PRESENT_L3 0x2b000u   /* phase 9: 16 L3 tables for shadow + panel, never GPU-mapped */
#define POOL_V2_IB      0x3b000u   /* phase 10 self test: IB, mapped at GVA_V2_TEST only */
#define POOL_V2_DST     0x3c000u   /* phase 10 self test: marker target, GVA_V2_TEST + 0x1000 */
#define POOL_LEN        0x3d000u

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

/* ---- phase 6 (level 9): SQE microcode, ring buffer, CP start, leave secure
 * mode. Values: kgsl adreno_a6xx.c a6xx_start (A618 branches), a615_gbif,
 * a6xx_enable_64bit, a6xx_rb_start (LineageOS f6bbda4) and mainline
 * a6xx_cp_init; GPU bank, ring and PM4 packet mechanics modelled on ios-flame
 * sweet_a6xx.c gpu_cp (MIT, Copyright the ios-flame authors). ---- */
#define A6XX_CP_RB_BASE_HI          0x00801u
#define A6XX_CP_RB_CNTL             0x00802u
#define A6XX_CP_RB_RPTR_ADDR_LO     0x00804u
#define A6XX_CP_RB_RPTR_ADDR_HI     0x00805u
#define A6XX_CP_RB_RPTR             0x00806u
#define A6XX_CP_RB_WPTR             0x00807u
#define A6XX_CP_SQE_INSTR_BASE_HI   0x00831u
#define A52G_CP_ME_INIT             0x48u
#define A52G_CP_SET_SECURE_MODE     0x66u
#define A52G_CP_MEM_WRITE           0x3du      /* kgsl adreno_pm4types.h */
#define A52G_CP_WAIT_MEM_WRITES     0x12u
#define A52G_CP_EVENT_WRITE         0x46u
#define A52G_CACHE_FLUSH_TS         4u         /* vgt_event_type; bit 31 (IRQ) left clear */
#define A52G_FENCE_MARK             0xa52f0617u
#define A52G_POISON                 0x5a5a5a5au
#define SCRATCH_MEM                 0x100u     /* phase 7: CP_MEM_WRITE target in the scratch page */
#define SCRATCH_TS                  0x110u     /* phase 7: CACHE_FLUSH_TS timestamp */
/* Phase 8: A6XX 2D engine (Mesa 24.0.0 a6xx.xml / adreno_pm4.xml, fd6_blitter.cc, tu_clear_blit.cc). */
#define A52G_CP_BLIT                0x2cu
#define A52G_CP_WAIT_FOR_IDLE       0x26u
#define A52G_BLIT_OP_SCALE          3u
#define A52G_EV_PC_CCU_INV_COLOR    25u
#define A52G_EV_PC_CCU_FLUSH_COLOR  29u        /* PC_CCU_FLUSH_COLOR_TS */
#define A52G_EV_LABEL               63u
#define A6XX_GRAS_2D_BLIT_CNTL      0x8400u
#define A6XX_GRAS_2D_SRC_TL_X       0x8401u    /* TL_X BR_X TL_Y BR_Y, value << 8 */
#define A6XX_GRAS_2D_DST_TL         0x8405u    /* TL, BR: x | y << 16 */
#define A6XX_RB_2D_BLIT_CNTL        0x8c00u
#define A6XX_RB_2D_UNKNOWN_8C01     0x8c01u
#define A6XX_RB_2D_DST_INFO         0x8c17u    /* INFO, DST lo/hi, PITCH >> 6 */
#define A6XX_RB_2D_SRC_SOLID_C0     0x8c2cu
#define A6XX_RB_DBG_ECO_CNTL        0x8e04u
#define A6XX_RB_CCU_CNTL            0x8e07u
#define A6XX_SP_2D_DST_FORMAT       0xacc0u
#define A6XX_SP_PS_2D_SRC_INFO      0xb4c0u    /* INFO, SIZE, SRC lo/hi, PITCH */
#define A52G_FMT6_8888_UNORM        0x30u
#define A52G_R2D_UNORM8             0x10u
/* Bypass CCU: color offset = 1 CCU x 64 KiB sysmem cache (>> 12 at bit 23),
 * color cache QUARTER (a6xx_base) at bit 21, fast clear allowed. */
#define A52G_RB_CCU_CNTL_BYPASS     ((0x10000u >> 12) << 23 | 2u << 21)
#define A52G_RB_DBG_ECO_CNTL_BLIT   0x04100000u  /* freedreno_devices.py A615..A619 */
#define A52G_BLIT_W                 64u
#define A52G_BLIT_H                 64u
#define A52G_BLIT_PITCH             (A52G_BLIT_W * 4u)
#define A52G_FILL_RGBA              0xff062fa5u  /* R a5 G 2f B 06 A ff, WZYX byte order */
#define SCRATCH_CCU_TS              0x120u
#define SCRATCH_BLIT_TS             0x130u
#define SCRATCH_PRESENT_TS          0x140u
#define A52G_CP_NOP                 0x10u
#define A52G_COPY_PITCH             4096u      /* byte-range copy: 1024 RGBA8 pixels per row */
#define GVA_SHADOW                  0x41000000u  /* phase 9: AppleCLCD shadow (6 x 2 MiB tables) */
#define GVA_PANEL                   0x42000000u  /* phase 9: panel scan-out buffer */
#define A52G_PRESENT_TABLES         6u
/* V89r39 (a52qdisp bit 64): iOS draws 1125x2436, the panel has 1080x2400. The whole picture is
 * scaled in two bands of 1218 -> 1200 rows (exactly 203:200) through this buffer. */
#define GVA_FIT                     0x43000000u
#define A52G_FIT_W                  1125u
#define A52G_FIT_H                  2436u
#define A52G_FIT_PITCH              4352u
#define A52G_FIT_BYTES              (A52G_FIT_PITCH * A52Q_UI_HEIGHT / 2u)
#define A52G_R2D_FILTER             (1u << 16)   /* SP_PS_2D_SRC_INFO.FILTER: linear */
#define A52G_RB_CNTL                0x209u     /* kgsl A6XX_CP_RB_CNTL_DEFAULT for 4 KiB: 4-qword blocks, log2(512 qwords) */
#define A52G_RING_DW                1024u
#define A52G_SQE_MAX                0x8000u
#define GPU_SID                     0u         /* sdmmagpie-gpu.dtsi gfx3d_user: iommus = <&kgsl_smmu 0> */
#define GPU_SID_MASK                0x400u
#define GVA_GPU                     0x40000000u  /* GPU VA = GVA_GPU + pool offset (outside UCHE GMEM 0x100000) */
/* Phase 10 (Mesa adreno_pm4.xml, Linux a6xx_submit). */
#define A52G_EV_CACHE_INVALIDATE    49u        /* vgt_event_type CACHE_INVALIDATE (0x31, A6XX): UCHE */
#define A52G_CP_INDIRECT_BUFFER     0x3fu      /* CP_INDIRECT_BUFFER_PFE: lo, hi, dwords */
#define SCRATCH_V2_TS               0x150u     /* client fences (CACHE_FLUSH_TS) */
#define SCRATCH_FRAME_TS            0x160u     /* V89r36: frames copied by the GPU */
#define GVA_V2_TEST                 0x100000000ull  /* self test, first client window */
#define A52M_WINDOWS                32u        /* window i: (i + 1) * 4 GiB, 4 GiB long */
#define A52M_TCHUNK                 0x100000u  /* 256 tables: an L2 per GiB, an L3 per 2 MiB in use */
#define A52M_TCHUNKS                4u         /* each contiguous on its own; one is enough to run */
#define A52M_TABLES                 (A52M_TCHUNKS * (A52M_TCHUNK >> 12))
#define A52M_WAIT_CAP_NS            (5ull * NSEC_PER_SEC)   /* no fence passed for this long: hung */
#define A52M_WAIT_MAX_NS            (30ull * NSEC_PER_SEC)  /* longest wait while fences still pass */
#define A52M_RECOVERIES             20u

static struct {
	vm_offset_t gcc, gpucc, smmu;
	vm_offset_t gmu, pdc_cfg, pdc_seq, pool, gpu;
	uint64_t pool_pa;
	int smr, cb;
	int gsmr, gcb;                 /* phase 6 GPU stream bank, -1 until set */
	uint32_t wptr;
	uint32_t hfi_seq, hfi_major;
	uint32_t gx_votes[A52G_GX_LEVELS], cx_votes[A52G_GMU_LEVELS];
	uint32_t bcm_cn0, bcm_mc0, bcm_sh0, bcm_acv;
	unsigned level;
	bool started;
	bool fast;	/* level 12: phases 1-8 (proven on the phone) use short step pauses */
	bool quick;	/* V89r37, a52qboot=1: all steps, right after the memory speed vote */
} a52g;

/* Phase 9 present state, shared by the GPU thread (setup) and the
 * framebuffer workloop (present). state: 0 not ready, 1 presenting, 2 off. */
static struct {
	const void *volatile shadow;
	uint64_t bytes;
	volatile int state;
	uint32_t seq, checked, late;
	uint64_t n, ns, max, clean_ns, wait_ns, last_log;
	uint64_t sync_ns, in_time, not_in_time, phase_ns;              /* V89r35 */
	uint64_t settle_n, settle_pending, settle_ns, settle_max, settle_late;
} a52p;

/* Phase 10 state. lock: the ring (present and clients) and the tables.
 * Tables come from the tpool chunks (uncached aliases). A table offset is
 * chunk * A52M_TCHUNK + offset in the chunk. tlive counts a table's valid
 * entries; one that reaches 0 is unhooked and goes to tfree after the TLB is
 * flushed (V89r32: before, no table ever came back, and 256 of them ran out
 * after a few minutes of apps: every client then saw OutOfMemory). */
static struct {
	lck_grp_t *grp;
	lck_mtx_t *lock;
	vm_offset_t tpool[A52M_TCHUNKS];
	uint64_t tpool_pa[A52M_TCHUNKS];
	uint32_t tpool_len, tnext;
	uint16_t tlive[A52M_TABLES], tlink[A52M_TABLES];        /* tlink: next table + 1 */
	uint32_t tfree, tpend, tfrees;                          /* heads: table + 1 */
	bool tfull;
	uint32_t windows;
	uint32_t seq;
	volatile bool ready, hung;
	uint32_t faults;
	/* V89r30: progress of the client fences, recoveries, reported address faults */
	uint32_t seen, recovered, bad_addresses;
	uint64_t seen_at;
} a52m;

/* V89r36: finished frames copied by the GPU. gpu: the shadow's newest picture is the GPU's
 * (changed with the shadow lock held). client: the client work queued before the last copy. */
static struct {
	uint32_t seq, client, good, tries;
	volatile bool bad, gpu, fit;
	uint64_t n, cpu, wait_ns, wait_max;
} a52f;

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

/* V89r37, A52PlatformExpert.cpp */
extern int a52q_boot_fast(void);
extern int a52q_boot_ddr_done(void);
extern void a52q_boot_gpu_done(int);

static int a52g_sleep_chan;

/* quick is asked first: in trial 15 (V89r37) fast came first and turned the step pause into
 * 2 s, so quick never matched and the GPU was ready 40 s after the kernel started, too late. */
static unsigned
a52g_pause(unsigned ms, bool fast, bool quick)
{
	if (ms != A52G_STEP_MS) {
		return ms;
	}
	return quick ? A52G_QUICK_STEP_MS : fast ? A52G_FAST_STEP_MS : ms;
}

static void
a52g_sleep(unsigned ms)
{
	uint64_t deadline;
	ms = a52g_pause(ms, a52g.fast, a52g.quick);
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

/* Level 13: the phase 10 table pool, allocated early next to the GMU pool.
 * V89r16 stopped logging about 30 s into phase 10, where a 4 MiB contiguous
 * allocation ran late in boot (vm_page_find_contiguous scans with the
 * free-page lock held). */
static void
a52m_tpool_alloc(void)
{
	uint32_t n = 0;
	while (n < A52M_TCHUNKS) {
		vm_offset_t c = 0;
		if (kmem_alloc_contig(kernel_map, &c, A52M_TCHUNK, PAGE_MASK, 0, 0, KMA_DATA | KMA_ZERO | KMA_PERMANENT,
		    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			break;
		}
		ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)c);
		if (!pn) {
			break;
		}
		a52m.tpool_pa[n] = ptoa_64(pn);
		flush_dcache64((addr64_t)a52m.tpool_pa[n], A52M_TCHUNK, TRUE);
		/* Not ml_io_map: that takes from an 8 MiB submap all drivers share and panics when it is
		 * full. Trial 9 stopped there, at the GPU register mapping. This one uses kernel_map. */
		a52m.tpool[n] = ml_io_map_unmappable((vm_offset_t)a52m.tpool_pa[n], A52M_TCHUNK, VM_WIMG_IO);
		if (!a52m.tpool[n]) {
			break;
		}
		++n;
	}
	a52m.tpool_len = n * A52M_TCHUNK;
	a52g_log("A52GPU: v2 table pool %s: pa %#llx, %u tables\n", n ? "allocated early" : "ALLOCATION FAILED",
	    (unsigned long long)a52m.tpool_pa[0], a52m.tpool_len >> 12);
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
	if (a52g.level >= 13) {
		a52m_tpool_alloc();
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
	static const uint16_t gx_vlvl[A52G_GX_LEVELS] = { 0, 48, 64, 128, 192, 256, 320, 384, 384 };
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
	static const uint32_t gx_khz[A52G_GX_LEVELS] = { 0, 180000, 267000, 355000, 430000, 565000, 650000, 750000, 750000 };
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

/* PM4 type-7 header with the odd-parity bits (ios-flame a6_pkt7, MIT). */
static uint32_t
a52g_pkt7(uint32_t op, uint32_t cnt)
{
	uint32_t pc = 0x9669u >> (0xfu & (cnt ^ (cnt >> 4) ^ (cnt >> 8) ^ (cnt >> 12) ^ (cnt >> 16) ^ (cnt >> 20) ^
	    (cnt >> 24) ^ (cnt >> 28)));
	uint32_t po = 0x9669u >> (0xfu & (op ^ (op >> 4) ^ (op >> 8) ^ (op >> 12) ^ (op >> 16) ^ (op >> 20) ^
	    (op >> 24) ^ (op >> 28)));
	return 0x70000000u | cnt | ((pc & 1u) << 15) | ((op & 0x7fu) << 16) | ((po & 1u) << 23);
}

/* The only GX register write path (phase 6, level 9). */
static void
a52g_gpu_wr(uint32_t dw, uint32_t val)
{
	a52g_wr(a52g.gpu, dw * 4u, val);
}

/* a630_sqe.fw from the phone's vendor firmware via the payload tool (ADT
 * /a52q-gpu-fw "sqe", SHA-256 pinned there). Its first dword is a header the
 * CP does not execute (kgsl _load_firmware, mainline, ios-flame skip it). */
static bool
a52g_sqe_firmware(const uint8_t **fw, unsigned *len)
{
	DTEntry node;
	void const *prop = NULL;
	unsigned int size = 0;
	if (SecureDTLookupEntry(NULL, "/a52q-gpu-fw", &node) != kSuccess ||
	    SecureDTGetProperty(node, "sqe", &prop, &size) != kSuccess) {
		a52g_log("A52GPU: no SQE microcode in the ADT (/a52q-gpu-fw sqe); phase 6 stops\n");
		return false;
	}
	const uint8_t *f = prop;
	a52g_log("A52GPU: sqe %u bytes: %#x %#x %#x %#x\n", size, size >= 16u ? a52g_le32(f) : 0,
	    size >= 16u ? a52g_le32(f + 4) : 0, size >= 16u ? a52g_le32(f + 8) : 0, size >= 16u ? a52g_le32(f + 12) : 0);
	if (size < 16u || (size & 3u) || size - 4u > A52G_SQE_MAX) {
		a52g_log("A52GPU: SQE microcode size unexpected; phase 6 stops\n");
		return false;
	}
	*fw = f;
	*len = size;
	return true;
}

/* GPU stream page tables (T0SZ 32, walks from level 1): L1[1] -> L2,
 * L2[0] -> L3, then ring, scratch and SQE at GVA_GPU + pool offset (AP 01,
 * normal non-cacheable). The tables themselves are not GPU-mapped. */
static void
a52g_gpu_tables(void)
{
	uint64_t pa = a52g.pool_pa;
	a52g_pw64(POOL_GPU_L1 + 8u * ((GVA_GPU >> 30) & 0x1ffu), (pa + POOL_GPU_L2) | 3u);
	a52g_pw64(POOL_GPU_L2 + 8u * ((GVA_GPU >> 21) & 0x1ffu), (pa + POOL_GPU_L3) | 3u);
	a52g_map(POOL_GPU_L3, GVA_GPU + POOL_RING, pa + POOL_RING, POOL_GPU_END - POOL_RING, false);
	__asm__ volatile ("dsb sy" ::: "memory");
	a52g_log("A52GPU: gpu tables l1 %#llx: va %#x..%#x -> pa %#llx (ring %#x scratch %#x sqe %#x)\n",
	    (unsigned long long)(pa + POOL_GPU_L1), GVA_GPU + POOL_RING, GVA_GPU + POOL_GPU_END - 1u,
	    (unsigned long long)(pa + POOL_RING), GVA_GPU + POOL_RING, GVA_GPU + POOL_SCRATCH, GVA_GPU + POOL_SQE);
}

/* Second free SMR and context bank for the GPU stream (SID 0, kgsl
 * gfx3d_user), set up exactly like the GMU bank (stage 1, AArch64, T0SZ 32,
 * NC walks). The GMU bank is enabled by now, so it is never picked. */
static bool
a52g_smmu_gpu_bank(void)
{
	uint32_t idr0 = a52g_rd(a52g.smmu, 0x20), idr1 = a52g_rd(a52g.smmu, 0x24);
	unsigned nsmr = idr0 & 0xffu, ncb = idr1 & 0xffu;
	a52g.gsmr = a52g.gcb = -1;
	if (nsmr > 64 || ncb > 8) {
		return false;
	}
	for (unsigned i = 0; i < nsmr && a52g.gsmr < 0; ++i) {
		if (!(a52g_rd(a52g.smmu, SMMU_SMR(i)) >> 31)) {
			a52g.gsmr = (int)i;
		}
	}
	for (unsigned i = 0; i < ncb && a52g.gcb < 0; ++i) {
		if (!(a52g_rd(a52g.smmu, SMMU_CB(i) + CB_SCTLR) & 1u) && !a52g_rd(a52g.smmu, SMMU_CBAR(i))) {
			a52g.gcb = (int)i;
		}
	}
	if (a52g.gsmr < 0 || a52g.gcb < 0 || a52g.gcb == a52g.cb || a52g.gsmr == a52g.smr) {
		a52g_log("A52GPU: smmu has no second free smr/cb for the GPU (smr %d cb %d)\n", a52g.gsmr, a52g.gcb);
		a52g.gsmr = a52g.gcb = -1;
		return false;
	}
	uint32_t cb = (uint32_t)a52g.gcb, c = SMMU_CB(cb);
	uint64_t ttbr = a52g.pool_pa + POOL_GPU_L1;
	a52g_wr(a52g.smmu, c + CB_SCTLR, 0);
	a52g_wr(a52g.smmu, SMMU_CBA2R(cb), 1u);                                   /* VA64 */
	a52g_wr(a52g.smmu, SMMU_CBAR(cb), (1u << 16) | (0xfu << 12) | (3u << 8) | (cb + 1u));
	a52g_wr(a52g.smmu, c + CB_TCR2, (7u << 15) | 2u);                         /* SEP upstream, 40-bit PA */
	a52g_wr(a52g.smmu, c + CB_TTBR0, (uint32_t)ttbr);
	a52g_wr(a52g.smmu, c + CB_TTBR0 + 4u, (uint32_t)(ttbr >> 32));
	/* T0SZ 32 (4 GiB) through level 12; level 13 (phase 10) T0SZ 25: 39-bit
	 * addresses for the client windows, same level-1 start and L1 table. */
	a52g_wr(a52g.smmu, c + CB_TCR, (a52g.level >= 13 ? 25u : 32u) | (2u << 12) | (1u << 23)); /* NC walks, OSH, EPD1 */
	a52g_wr(a52g.smmu, c + CB_MAIR0, 0x0000ff44u);
	a52g_wr(a52g.smmu, c + CB_FSR, 0xffffffffu);
	/* V89r30: HUPCF (Linux qcom_adreno_smmu_write_sctlr): after one faulting access
	 * the following ones are still served. Without it a single bad address from one
	 * client ends every later GPU access. */
	a52g_wr(a52g.smmu, c + CB_SCTLR, 1u | 2u | 4u | 0x20u | 0x40u | 0x100u);  /* M TRE AFE CFRE CFIE HUPCF */
	a52g_wr(a52g.smmu, c + CB_TLBIALL, 0);
	a52g_wr(a52g.smmu, c + CB_TLBSYNC, 0);
	bool synced = a52g_wait(a52g.smmu, c + CB_TLBSTATUS, 1u, 0, 10000);
	/* Phase 6b: V89r10's SMR (valid, mask 0x400, id 0) read back 0 while
	 * S2CR and the bank kept their values. Try exact SID 0, ios-flame's mask
	 * 0x401, then the V89r10 value, on up to two free SMRs; log each
	 * readback, clear a refused one, keep the first that sticks. */
	static const uint32_t masks[] = { 0, 0x401u, GPU_SID_MASK };
	bool stuck = false;
	int first = a52g.gsmr;
	for (unsigned i = (unsigned)first, tried = 0; i < nsmr && tried < 2u && !stuck; ++i) {
		if (a52g_rd(a52g.smmu, SMMU_SMR(i)) >> 31) {
			continue;
		}
		++tried;
		for (unsigned m = 0; m < sizeof(masks) / sizeof(masks[0]) && !stuck; ++m) {
			uint32_t want = (1u << 31) | (masks[m] << 16) | GPU_SID;
			a52g_wr(a52g.smmu, SMMU_S2CR(i), cb);
			a52g_wr(a52g.smmu, SMMU_SMR(i), want);
			uint32_t got = a52g_rd(a52g.smmu, SMMU_SMR(i));
			stuck = got == want;
			a52g_log("A52GPU: smmu gpu try smr%u %#x -> read %#x s2cr %#x %s\n", i, want, got,
			    a52g_rd(a52g.smmu, SMMU_S2CR(i)), stuck ? "STUCK" : "refused");
			if (stuck) {
				a52g.gsmr = (int)i;
			} else {
				a52g_wr(a52g.smmu, SMMU_SMR(i), 0);
			}
		}
	}
	a52g_log("A52GPU: smmu gmu smr%d %#x after the gpu tries\n", a52g.smr, a52g_rd(a52g.smmu, SMMU_SMR((uint32_t)a52g.smr)));
	if (!stuck) {
		a52g_log("A52GPU: no stream-match value for GPU SID 0 sticks; phase 6 stops before any GX write\n");
		return false;
	}
	a52g_log("A52GPU: smmu gpu smr%d %#x s2cr %#x -> cb%d cbar %#x sctlr %#x tcr %#x ttbr0 %#x%08x %s\n",
	    a52g.gsmr, a52g_rd(a52g.smmu, SMMU_SMR((uint32_t)a52g.gsmr)), a52g_rd(a52g.smmu, SMMU_S2CR((uint32_t)a52g.gsmr)),
	    a52g.gcb, a52g_rd(a52g.smmu, SMMU_CBAR(cb)), a52g_rd(a52g.smmu, c + CB_SCTLR), a52g_rd(a52g.smmu, c + CB_TCR),
	    a52g_rd(a52g.smmu, c + CB_TTBR0 + 4u), a52g_rd(a52g.smmu, c + CB_TTBR0), synced ? "tlb synced" : "TLB SYNC TIMEOUT");
	return (a52g_rd(a52g.smmu, SMMU_SMR((uint32_t)a52g.gsmr)) >> 31) && (a52g_rd(a52g.smmu, c + CB_SCTLR) & 1u);
}

static void
a52g_gpu_fault_log(const char *when)
{
	if (a52g.gcb < 0) {
		return;
	}
	uint32_t c = SMMU_CB((uint32_t)a52g.gcb);
	a52g_log("A52GPU: smmu gpu %s cb%d fsr %#x far %#x%08x fsynr0 %#x; gfsr %#x gfsynr0 %#x gfsynr1 %#x\n", when,
	    a52g.gcb, a52g_rd(a52g.smmu, c + CB_FSR), a52g_rd(a52g.smmu, c + CB_FAR + 4u), a52g_rd(a52g.smmu, c + CB_FAR),
	    a52g_rd(a52g.smmu, c + CB_FSYNR0), a52g_rd(a52g.smmu, 0x48), a52g_rd(a52g.smmu, 0x50), a52g_rd(a52g.smmu, 0x54));
}

/* Queue dwords at WPTR (no wrap: phases 6-8 use < 160 of 1024 dwords), move
 * WPTR, wait up to 2 s for RPTR == WPTR. */
static bool
a52g_ring(const uint32_t *dw, uint32_t n, const char *what)
{
	if (a52g.wptr + n >= A52G_RING_DW) {
		return false;
	}
	for (uint32_t i = 0; i < n; ++i) {
		a52g_pw(POOL_RING + 4u * (a52g.wptr + i), dw[i]);
	}
	a52g.wptr += n;
	__asm__ volatile ("dsb sy" ::: "memory");
	a52g_gpu_wr(A6XX_CP_RB_WPTR, a52g.wptr);
	unsigned ms = 0;
	while (a52g_rd(a52g.gpu, A6XX_CP_RB_RPTR * 4u) != a52g.wptr && ms < 2000u) {
		delay(1000);
		++ms;
	}
	bool ok = a52g_rd(a52g.gpu, A6XX_CP_RB_RPTR * 4u) == a52g.wptr;
	a52g_log("A52GPU: ring %s: rptr %#x shadow %#x wptr %#x after %u ms; rbbm_status %#x int0 %#x hw_fault %#x cp_status_1 %#x %s\n",
	    what, a52g_rd(a52g.gpu, A6XX_CP_RB_RPTR * 4u), a52g_pr(POOL_SCRATCH), a52g.wptr, ms,
	    a52g_rd(a52g.gpu, A6XX_RBBM_STATUS * 4u), a52g_rd(a52g.gpu, A6XX_RBBM_INT_0_STATUS * 4u),
	    a52g_rd(a52g.gpu, A6XX_CP_HW_FAULT * 4u), a52g_rd(a52g.gpu, A6XX_CP_STATUS_1 * 4u), ok ? "CONSUMED" : "TIMEOUT");
	return ok;
}

/* kgsl A618 hw init, also repeated by a52g_recover. */
static const uint32_t hw_init[][2] = {
	/* a6xx_enable_64bit: CP VSC GRAS RB PC HLSQ VFD VPC UCHE SP TPL1 SECVID_TSB */
	{ 0x0842u, 1u }, { 0x0c01u, 1u }, { 0x8601u, 1u }, { 0x8e05u, 1u }, { 0x9e01u, 1u }, { 0xbe05u, 1u },
	{ 0xa601u, 1u }, { 0x9601u, 1u }, { 0x0e00u, 1u }, { 0xae01u, 1u }, { 0xb601u, 1u }, { 0xf810u, 1u },
	{ 0x0010u, 3u },                                         /* a615_gbif: RBBM_VBIF_CLIENT_QOS_CNTL */
	{ 0x050bu, 0xffffffffu },                                /* RBBM_PERFCTR_GPU_BUSY_MASKED */
	/* UCHE write range max, trap base, write-through base */
	{ 0x0e05u, 0xffffffc0u }, { 0x0e06u, 0x1ffffu }, { 0x0e09u, 0xfffff000u }, { 0x0e0au, 0x1ffffu },
	{ 0x0e07u, 0xfffff000u }, { 0x0e08u, 0x1ffffu },
	{ 0x0e0bu, 0x100000u }, { 0x0e0cu, 0 }, { 0x0e0du, 0x17ffffu }, { 0x0e0eu, 0 },  /* UCHE GMEM: 512 KiB */
	{ 0x0e18u, 0x804u }, { 0x0e17u, 4u },                    /* UCHE_FILTER_CNTL, CACHE_WAYS */
	{ 0x08c2u, 0x010000c0u }, { 0x08c1u, 0x8040362cu }, { 0x08c3u, 128u },  /* ROQ (A618), CP_MEM_POOL_SIZE */
	{ 0x9e00u, 0x300u << 11 },                               /* PC_DBG_ECO_CNTL prim fifo (A618) */
	{ 0x098du, 1u }, { 0x0500u, 1u },                        /* CP_AHB_CNTL, RBBM_PERFCTR_CNTL */
	/* atoll: highest-bank-bit 14, min-access-length 32, ubwc-mode 2 -> bit 1, mal 0, mode 0 */
	{ 0x8e08u, 1u << 1 }, { 0xb604u, 1u << 1 }, { 0xae02u, 1u << 1 }, { 0x0e01u, 1u << 21 },
	{ 0x001fu, (1u << 30) | 0xcfffffu },                     /* RBBM_INTERFACE_HANG_INT_CNTL */
	{ 0x0e19u, 1u },                                         /* UCHE_CLIENT_PF */
};

/* Phase 6 (level 9): after the zap (kgsl loads it before CP start too), still
 * under OOB_GPU with GX on. Step 14: GPU SMMU bank, SQE copy, kgsl A618 hw
 * init and ring registers (CP halted). Step 15: SQE start and CP_ME_INIT
 * (mainline a6xx_cp_init ordinals). Step 16: CP_SET_SECURE_MODE 0, which
 * only the CP may issue once the zap shader is loaded. Gate: both packets
 * consumed and RBBM_SECVID_TRUST_CNTL reads 0. */
static bool
a52g_phase6(void)
{
	const uint8_t *sqe;
	unsigned slen;
	a52g_log("A52GPU: step 14 next: GPU SMMU bank (SID 0), SQE copy, kgsl A618 hw init, ring registers (CP halted)\n");
	a52g_sleep(31000);
	if (!a52g_sqe_firmware(&sqe, &slen) || !a52g_gx_state("before-cp")) {
		return false;
	}
	unsigned bad = 0;
	for (unsigned i = 4u; i < slen; i += 4u) {
		a52g_pw(POOL_SQE + i - 4u, a52g_le32(sqe + i));
	}
	for (unsigned i = 4u; i < slen; i += 4u) {
		bad += a52g_pr(POOL_SQE + i - 4u) != a52g_le32(sqe + i);
	}
	for (unsigned i = 0; i < 0x1000u; i += 4u) {
		a52g_pw(POOL_RING + i, 0);
		a52g_pw(POOL_SCRATCH + i, 0);
	}
	a52g_log("A52GPU: sqe copied %u bytes to %#x, %u readback mismatches\n", slen - 4u, GVA_GPU + POOL_SQE, bad);
	if (bad) {
		return false;
	}
	a52g_gpu_tables();
	if (!a52g_smmu_gpu_bank()) {
		return false;
	}
	for (unsigned i = 0; i < sizeof(hw_init) / sizeof(hw_init[0]); ++i) {
		a52g_gpu_wr(hw_init[i][0], hw_init[i][1]);
	}
	a52g.wptr = 0;
	a52g_gpu_wr(A6XX_CP_RB_RPTR_ADDR_LO, GVA_GPU + POOL_SCRATCH);
	a52g_gpu_wr(A6XX_CP_RB_RPTR_ADDR_HI, 0);
	a52g_gpu_wr(A6XX_CP_RB_CNTL, A52G_RB_CNTL);
	a52g_gpu_wr(A6XX_CP_RB_BASE, GVA_GPU + POOL_RING);
	a52g_gpu_wr(A6XX_CP_RB_BASE_HI, 0);
	a52g_gpu_wr(A6XX_CP_SQE_INSTR_BASE_LO, GVA_GPU + POOL_SQE);
	a52g_gpu_wr(A6XX_CP_SQE_INSTR_BASE_HI, 0);
	a52g_log("A52GPU: hw init %u writes; rb_cntl %#x rb_base %#x sqe_base %#x rptr_addr %#x\n",
	    (unsigned)(sizeof(hw_init) / sizeof(hw_init[0])), a52g_rd(a52g.gpu, A6XX_CP_RB_CNTL * 4u),
	    a52g_rd(a52g.gpu, A6XX_CP_RB_BASE * 4u), a52g_rd(a52g.gpu, A6XX_CP_SQE_INSTR_BASE_LO * 4u),
	    a52g_rd(a52g.gpu, A6XX_CP_RB_RPTR_ADDR_LO * 4u));
	a52g_gx_regs("after-hw-init");
	a52g_gpu_fault_log("after-hw-init");

	a52g_log("A52GPU: step 15 next: SQE start (CP_SQE_CNTL 1) and CP_ME_INIT\n");
	a52g_sleep(31000);
	if (!a52g_gx_state("before-sqe-start")) {
		return false;
	}
	a52g_gpu_wr(A6XX_CP_SQE_CNTL, 1u);
	const uint32_t me_init[] = { a52g_pkt7(A52G_CP_ME_INIT, 8u), 0x2fu, 3u, 0x20000000u, 0, 0, 0, 0, 0 };
	bool init = a52g_ring(me_init, 9u, "me_init");
	a52g_gpu_fault_log("after-me-init");
	if (!init) {
		a52g_gx_regs("me-init-timeout");
		return false;
	}

	a52g_log("A52GPU: step 16 next: CP_SET_SECURE_MODE 0 (leave secure mode after the zap shader)\n");
	a52g_sleep(31000);
	const uint32_t secure[] = { a52g_pkt7(A52G_CP_SET_SECURE_MODE, 1u), 0 };
	bool off = a52g_ring(secure, 2u, "secure mode off");
	uint32_t trust = a52g_rd(a52g.gpu, A6XX_RBBM_SECVID_TRUST_CNTL * 4u);
	a52g_log("A52GPU: secvid_trust_cntl %#x after CP_SET_SECURE_MODE 0\n", trust);
	a52g_gx_regs("after-cp");
	a52g_gpu_fault_log("after-cp");
	(void)a52g_gx_state("after-cp");
	return off && trust == 0;
}

/* Poll a scratch dword (uncached pool mapping) for up to 100 ms. */
static bool
a52g_scratch_poll(uint32_t off, uint32_t want, const char *what)
{
	unsigned ms = 0;
	while (a52g_pr(POOL_SCRATCH + off) != want && ms < 100u) {
		delay(1000);
		++ms;
	}
	uint32_t got = a52g_pr(POOL_SCRATCH + off);
	a52g_log("A52GPU: %s at gva %#x: read %#x want %#x after %u ms %s\n", what, GVA_GPU + POOL_SCRATCH + off, got, want, ms,
	    got == want ? "SEEN" : "NOT SEEN");
	return got == want;
}

/* Phase 7 (level 10): right after phase 6, same OOB_GPU hold. Step 17: CP_MEM_WRITE
 * of a marker over a CPU-poisoned scratch dword, then CP_WAIT_MEM_WRITES.
 * Step 18: CP_EVENT_WRITE CACHE_FLUSH_TS with timestamp 1 (the kgsl/mainline
 * fence; IRQ bit clear, no interrupt handler here). Gate: the CPU reads both
 * values and the GPU bank shows no fault bits. */
static bool
a52g_phase7(void)
{
	uint32_t mem = GVA_GPU + POOL_SCRATCH + SCRATCH_MEM, ts = GVA_GPU + POOL_SCRATCH + SCRATCH_TS;
	a52g_log("A52GPU: step 17 next: CP_MEM_WRITE %#x to gva %#x (first GPU-executed write)\n", A52G_FENCE_MARK, mem);
	a52g_sleep(31000);
	if (!a52g_gx_state("before-mem-write")) {
		return false;
	}
	a52g_pw(POOL_SCRATCH + SCRATCH_MEM, A52G_POISON);
	a52g_pw(POOL_SCRATCH + SCRATCH_TS, A52G_POISON);
	__asm__ volatile ("dsb sy" ::: "memory");
	const uint32_t wr[] = { a52g_pkt7(A52G_CP_MEM_WRITE, 3u), mem, 0, A52G_FENCE_MARK, a52g_pkt7(A52G_CP_WAIT_MEM_WRITES, 0) };
	bool ran = a52g_ring(wr, 5u, "mem_write");
	bool seen = ran && a52g_scratch_poll(SCRATCH_MEM, A52G_FENCE_MARK, "mem_write");
	a52g_gpu_fault_log("after-mem-write");
	if (!seen) {
		a52g_gx_regs("mem-write-missing");
		return false;
	}

	a52g_log("A52GPU: step 18 next: CP_EVENT_WRITE CACHE_FLUSH_TS timestamp 1 to gva %#x\n", ts);
	a52g_sleep(31000);
	const uint32_t ev[] = { a52g_pkt7(A52G_CP_EVENT_WRITE, 4u), A52G_CACHE_FLUSH_TS, ts, 0, 1u };
	bool ev_ran = a52g_ring(ev, 5u, "cache_flush_ts");
	bool ts_seen = ev_ran && a52g_scratch_poll(SCRATCH_TS, 1u, "cache_flush_ts");
	a52g_gpu_fault_log("after-fence");
	a52g_gx_regs("after-fence");
	uint32_t fsr = a52g_rd(a52g.smmu, SMMU_CB((uint32_t)a52g.gcb) + CB_FSR), gfsr = a52g_rd(a52g.smmu, 0x48);
	bool clean = (fsr & 0xc00001feu) == 0 && gfsr == 0;
	a52g_log("A52GPU: gpu bank fault bits fsr %#x gfsr %#x %s\n", fsr & 0xc00001feu, gfsr, clean ? "clean" : "FAULT");
	(void)a52g_gx_state("after-fence");
	return ts_seen && clean;
}

/* PM4 type-4 (register write) header, kgsl cp_type4_packet. */
static uint32_t
a52g_pkt4(uint32_t reg, uint32_t cnt)
{
	uint32_t pc = 0x9669u >> (0xfu & (cnt ^ (cnt >> 4) ^ (cnt >> 8) ^ (cnt >> 12) ^ (cnt >> 16) ^ (cnt >> 20) ^
	    (cnt >> 24) ^ (cnt >> 28)));
	uint32_t pr = 0x9669u >> (0xfu & (reg ^ (reg >> 4) ^ (reg >> 8) ^ (reg >> 12) ^ (reg >> 16) ^ (reg >> 20) ^
	    (reg >> 24) ^ (reg >> 28)));
	return 0x40000000u | cnt | ((pc & 1u) << 7) | ((reg & 0x3ffffu) << 8) | ((pr & 1u) << 27);
}

/* One 2D-engine job in the Mesa order: CCU flush/invalidate, bypass CCU,
 * r2d setup, source (solid colour or buffer A), destination, rectangle,
 * LABEL + WFI, RB_DBG_ECO_CNTL blit magic, CP_BLIT SCALE, WFI, then
 * PC_CCU_FLUSH_COLOR_TS and CACHE_FLUSH_TS fences with value seq. */
static bool
a52g_blit_job(bool fill, uint32_t seq, const char *what)
{
	uint32_t q[80], n = 0;
	uint32_t a = GVA_GPU + POOL_BLIT_A, b = GVA_GPU + POOL_BLIT_B, dst = fill ? a : b;
	uint32_t ccu = GVA_GPU + POOL_SCRATCH + SCRATCH_CCU_TS, ts = GVA_GPU + POOL_SCRATCH + SCRATCH_BLIT_TS;
	uint32_t cntl = (0xfu << 20) | (A52G_FMT6_8888_UNORM << 8) | (A52G_R2D_UNORM8 << 24) | (fill ? 1u << 7 : 0);
	q[n++] = a52g_pkt7(A52G_CP_EVENT_WRITE, 4u); q[n++] = A52G_EV_PC_CCU_FLUSH_COLOR; q[n++] = ccu; q[n++] = 0; q[n++] = seq;
	q[n++] = a52g_pkt7(A52G_CP_EVENT_WRITE, 1u); q[n++] = A52G_EV_PC_CCU_INV_COLOR;
	q[n++] = a52g_pkt7(A52G_CP_WAIT_FOR_IDLE, 0);
	q[n++] = a52g_pkt4(A6XX_RB_CCU_CNTL, 1u); q[n++] = A52G_RB_CCU_CNTL_BYPASS;
	q[n++] = a52g_pkt4(A6XX_RB_2D_BLIT_CNTL, 1u); q[n++] = cntl;
	q[n++] = a52g_pkt4(A6XX_GRAS_2D_BLIT_CNTL, 1u); q[n++] = cntl;
	q[n++] = a52g_pkt4(A6XX_SP_2D_DST_FORMAT, 1u); q[n++] = (A52G_FMT6_8888_UNORM << 3) | (0xfu << 12);
	q[n++] = a52g_pkt4(A6XX_RB_2D_UNKNOWN_8C01, 1u); q[n++] = 0;
	q[n++] = a52g_pkt4(A6XX_SP_PS_2D_SRC_INFO, 5u);
	q[n++] = fill ? 0 : A52G_FMT6_8888_UNORM | (1u << 20) | (1u << 22);         /* linear, WZYX, unk20/22 */
	q[n++] = fill ? 0 : A52G_BLIT_W | (A52G_BLIT_H << 15);
	q[n++] = fill ? 0 : a; q[n++] = 0;
	q[n++] = fill ? 0 : (A52G_BLIT_PITCH >> 6) << 9;
	if (fill) {
		q[n++] = a52g_pkt4(A6XX_RB_2D_SRC_SOLID_C0, 4u);
		q[n++] = A52G_FILL_RGBA & 0xffu; q[n++] = (A52G_FILL_RGBA >> 8) & 0xffu;
		q[n++] = (A52G_FILL_RGBA >> 16) & 0xffu; q[n++] = A52G_FILL_RGBA >> 24;
	}
	q[n++] = a52g_pkt4(A6XX_RB_2D_DST_INFO, 4u); q[n++] = A52G_FMT6_8888_UNORM; q[n++] = dst; q[n++] = 0;
	q[n++] = A52G_BLIT_PITCH >> 6;
	q[n++] = a52g_pkt4(A6XX_GRAS_2D_SRC_TL_X, 4u);
	q[n++] = 0; q[n++] = fill ? 0 : (A52G_BLIT_W - 1u) << 8; q[n++] = 0; q[n++] = fill ? 0 : (A52G_BLIT_H - 1u) << 8;
	q[n++] = a52g_pkt4(A6XX_GRAS_2D_DST_TL, 2u); q[n++] = 0; q[n++] = (A52G_BLIT_W - 1u) | ((A52G_BLIT_H - 1u) << 16);
	q[n++] = a52g_pkt7(A52G_CP_EVENT_WRITE, 1u); q[n++] = A52G_EV_LABEL;
	q[n++] = a52g_pkt7(A52G_CP_WAIT_FOR_IDLE, 0);
	q[n++] = a52g_pkt4(A6XX_RB_DBG_ECO_CNTL, 1u); q[n++] = A52G_RB_DBG_ECO_CNTL_BLIT;
	q[n++] = a52g_pkt7(A52G_CP_BLIT, 1u); q[n++] = A52G_BLIT_OP_SCALE;
	q[n++] = a52g_pkt7(A52G_CP_WAIT_FOR_IDLE, 0);
	q[n++] = a52g_pkt4(A6XX_RB_DBG_ECO_CNTL, 1u); q[n++] = 0;
	q[n++] = a52g_pkt7(A52G_CP_EVENT_WRITE, 4u); q[n++] = A52G_EV_PC_CCU_FLUSH_COLOR; q[n++] = ccu; q[n++] = 0; q[n++] = seq + 1u;
	q[n++] = a52g_pkt7(A52G_CP_EVENT_WRITE, 4u); q[n++] = A52G_CACHE_FLUSH_TS; q[n++] = ts; q[n++] = 0; q[n++] = seq + 1u;
	bool ran = a52g_ring(q, n, what);
	bool done = ran && a52g_scratch_poll(SCRATCH_BLIT_TS, seq + 1u, what);
	a52g_log("A52GPU: %s %u dwords; ccu ts %#x\n", what, n, a52g_pr(POOL_SCRATCH + SCRATCH_CCU_TS));
	a52g_gpu_fault_log(what);
	return done;
}

/* Phase 8 (level 11): right after the phase 7 fence, same OOB_GPU hold.
 * Step 19: 2D solid fill of buffer A (CPU-poisoned). Step 20: 2D copy A -> B
 * (CPU-poisoned). Gate: all 4096 pixels match each time, fences seen, the
 * GPU bank shows no fault bits. No GX register writes: ring packets only. */
static bool
a52g_phase8(void)
{
	const uint32_t px = A52G_BLIT_W * A52G_BLIT_H;
	a52g_log("A52GPU: step 19 next: 2D engine solid fill %ux%u RGBA8 %#x at gva %#x\n", A52G_BLIT_W, A52G_BLIT_H,
	    A52G_FILL_RGBA, GVA_GPU + POOL_BLIT_A);
	a52g_sleep(31000);
	if (!a52g_gx_state("before-blit-fill")) {
		return false;
	}
	for (uint32_t i = 0; i < px; ++i) {
		a52g_pw(POOL_BLIT_A + 4u * i, A52G_POISON);
		a52g_pw(POOL_BLIT_B + 4u * i, A52G_POISON);
	}
	a52g_pw(POOL_SCRATCH + SCRATCH_CCU_TS, 0);
	a52g_pw(POOL_SCRATCH + SCRATCH_BLIT_TS, 0);
	__asm__ volatile ("dsb sy" ::: "memory");
	bool filled = a52g_blit_job(true, 0x10u, "blit_fill");
	uint32_t bad = 0, first = 0;
	for (uint32_t i = 0; i < px; ++i) {
		uint32_t v = a52g_pr(POOL_BLIT_A + 4u * i);
		if (v != A52G_FILL_RGBA && !bad++) {
			first = i;
		}
	}
	a52g_log("A52GPU: blit fill check: %u/%u pixels wrong (first %u: %#x); a[0] %#x a[last] %#x\n", bad, px, first,
	    a52g_pr(POOL_BLIT_A + 4u * first), a52g_pr(POOL_BLIT_A), a52g_pr(POOL_BLIT_A + 4u * (px - 1u)));
	if (!filled || bad) {
		a52g_gx_regs("blit-fill-failed");
		return false;
	}

	a52g_log("A52GPU: step 20 next: 2D engine copy gva %#x -> %#x\n", GVA_GPU + POOL_BLIT_A, GVA_GPU + POOL_BLIT_B);
	a52g_sleep(31000);
	bool copied = a52g_blit_job(false, 0x20u, "blit_copy");
	bad = first = 0;
	for (uint32_t i = 0; i < px; ++i) {
		if (a52g_pr(POOL_BLIT_B + 4u * i) != A52G_FILL_RGBA && !bad++) {
			first = i;
		}
	}
	a52g_log("A52GPU: blit copy check: %u/%u pixels wrong (first %u: %#x); b[0] %#x b[last] %#x\n", bad, px, first,
	    a52g_pr(POOL_BLIT_B + 4u * first), a52g_pr(POOL_BLIT_B), a52g_pr(POOL_BLIT_B + 4u * (px - 1u)));
	a52g_gx_regs("after-blit");
	uint32_t fsr = a52g_rd(a52g.smmu, SMMU_CB((uint32_t)a52g.gcb) + CB_FSR), gfsr = a52g_rd(a52g.smmu, 0x48);
	bool clean = (fsr & 0xc00001feu) == 0 && gfsr == 0;
	a52g_log("A52GPU: gpu bank fault bits after blit fsr %#x gfsr %#x %s\n", fsr & 0xc00001feu, gfsr, clean ? "clean" : "FAULT");
	(void)a52g_gx_state("after-blit");
	return copied && !bad && clean;
}

/* r2d copy of a w x h RGBA8 rectangle between two linear images (the phase 8 copy job
 * without its fences). Addresses and pitches are multiples of 64; sx/sy, dx: first pixel. */
static void
a52g_r2d_scale(uint32_t *q, uint32_t *n, uint64_t src, uint32_t spitch, uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh,
    uint32_t dst, uint32_t dpitch, uint32_t dx, uint32_t w, uint32_t h)
{
	uint32_t filter = sw != w || sh != h ? A52G_R2D_FILTER : 0;
	uint32_t cntl = (0xfu << 20) | (A52G_FMT6_8888_UNORM << 8) | (A52G_R2D_UNORM8 << 24);
	uint32_t k = *n;
	q[k++] = a52g_pkt4(A6XX_RB_2D_BLIT_CNTL, 1u); q[k++] = cntl;
	q[k++] = a52g_pkt4(A6XX_GRAS_2D_BLIT_CNTL, 1u); q[k++] = cntl;
	q[k++] = a52g_pkt4(A6XX_SP_2D_DST_FORMAT, 1u); q[k++] = (A52G_FMT6_8888_UNORM << 3) | (0xfu << 12);
	q[k++] = a52g_pkt4(A6XX_RB_2D_UNKNOWN_8C01, 1u); q[k++] = 0;
	q[k++] = a52g_pkt4(A6XX_SP_PS_2D_SRC_INFO, 5u);
	q[k++] = A52G_FMT6_8888_UNORM | filter | (1u << 20) | (1u << 22); q[k++] = (sx + sw) | ((sy + sh) << 15);
	q[k++] = (uint32_t)src; q[k++] = (uint32_t)(src >> 32); q[k++] = (spitch >> 6) << 9;
	q[k++] = a52g_pkt4(A6XX_RB_2D_DST_INFO, 4u); q[k++] = A52G_FMT6_8888_UNORM; q[k++] = dst; q[k++] = 0;
	q[k++] = dpitch >> 6;
	q[k++] = a52g_pkt4(A6XX_GRAS_2D_SRC_TL_X, 4u); q[k++] = sx << 8; q[k++] = (sx + sw - 1u) << 8; q[k++] = sy << 8; q[k++] = (sy + sh - 1u) << 8;
	q[k++] = a52g_pkt4(A6XX_GRAS_2D_DST_TL, 2u); q[k++] = dx; q[k++] = (dx + w - 1u) | ((h - 1u) << 16);
	q[k++] = a52g_pkt7(A52G_CP_EVENT_WRITE, 1u); q[k++] = A52G_EV_LABEL;
	q[k++] = a52g_pkt7(A52G_CP_WAIT_FOR_IDLE, 0);
	q[k++] = a52g_pkt4(A6XX_RB_DBG_ECO_CNTL, 1u); q[k++] = A52G_RB_DBG_ECO_CNTL_BLIT;
	q[k++] = a52g_pkt7(A52G_CP_BLIT, 1u); q[k++] = A52G_BLIT_OP_SCALE;
	q[k++] = a52g_pkt7(A52G_CP_WAIT_FOR_IDLE, 0);
	q[k++] = a52g_pkt4(A6XX_RB_DBG_ECO_CNTL, 1u); q[k++] = 0;
	*n = k;
}

static void
a52g_r2d_rect(uint32_t *q, uint32_t *n, uint64_t src, uint32_t spitch, uint32_t sx, uint32_t sy, uint32_t dst,
    uint32_t dpitch, uint32_t dx, uint32_t w, uint32_t h)
{
	a52g_r2d_scale(q, n, src, spitch, sx, sy, w, h, dst, dpitch, dx, w, h);
}

static void
a52g_r2d_copy(uint32_t *q, uint32_t *n, uint32_t src, uint32_t dst, uint32_t w, uint32_t h)
{
	a52g_r2d_rect(q, n, src, A52G_COPY_PITCH, 0, 0, dst, A52G_COPY_PITCH, 0, w, h);
}

/* V89r36: a surface's visible part into the shadow. The shadow's 4320-byte rows are not a
 * multiple of 64: even and odd rows go separately with twice the pitch, and the odd ones
 * start 32 bytes (8 pixels) early, at a multiple of 64. */
static void
a52g_rows(uint32_t *q, uint32_t *n, uint64_t src, uint32_t pitch, uint32_t x, uint32_t dst, uint32_t rows)
{
	const uint32_t row = A52Q_UI_STRIDE, w = A52Q_UI_WIDTH, h = rows / 2u;
	a52g_r2d_rect(q, n, src, 2u * pitch, x, 0, dst, 2u * row, 0, w, h);
	a52g_r2d_rect(q, n, src + pitch, 2u * pitch, x, 0, dst + row - 32u, 2u * row, 8u, w, h);
}

static void
a52g_frame_rows(uint32_t *q, uint32_t *n, uint64_t src, uint32_t pitch, uint32_t x, uint32_t y)
{
	a52g_rows(q, n, src + (uint64_t)y * pitch, pitch, x, GVA_SHADOW, A52Q_UI_HEIGHT);
}

/* V89r39: the whole 1125x2436 picture at (x, y), scaled to the panel. Each band is written to
 * the fit buffer, leaves the colour cache, and is then copied into the shadow's rows. */
static void
a52g_fit_rows(uint32_t *q, uint32_t *n, uint64_t src, uint32_t pitch, uint32_t x, uint32_t y, uint32_t ccu, uint32_t seq)
{
	const uint32_t sh = A52G_FIT_H / 2u, dh = A52Q_UI_HEIGHT / 2u;
	for (uint32_t band = 0; band < 2u; ++band) {
		a52g_r2d_scale(q, n, src + (uint64_t)(y + band * sh) * pitch, pitch, x, 0, A52G_FIT_W, sh, GVA_FIT, A52G_FIT_PITCH,
		    0, A52Q_UI_WIDTH, dh);
		q[(*n)++] = a52g_pkt7(A52G_CP_EVENT_WRITE, 4u); q[(*n)++] = A52G_EV_PC_CCU_FLUSH_COLOR;
		q[(*n)++] = ccu; q[(*n)++] = 0; q[(*n)++] = seq;
		q[(*n)++] = a52g_pkt7(A52G_CP_EVENT_WRITE, 1u); q[(*n)++] = A52G_EV_CACHE_INVALIDATE;
		q[(*n)++] = a52g_pkt7(A52G_CP_WAIT_FOR_IDLE, 0);
		a52g_rows(q, n, GVA_FIT, A52G_FIT_PITCH, 0, GVA_SHADOW + band * dh * A52Q_UI_STRIDE, dh);
	}
}

/* Copy a byte range (multiple of 4, both ends 4 KiB aligned) as 1024-px rows
 * with a 4 KiB pitch plus one tail row, whatever the image geometry. Ends with
 * CCU flush and CACHE_FLUSH_TS seq into SCRATCH_PRESENT_TS. Returns dwords. */
static uint32_t
a52g_copy_bytes(uint32_t *q, uint32_t src, uint32_t dst, uint32_t bytes, uint32_t seq)
{
	uint32_t n = 0, rows = bytes / A52G_COPY_PITCH, tail = (bytes % A52G_COPY_PITCH) / 4u;
	uint32_t ccu = GVA_GPU + POOL_SCRATCH + SCRATCH_CCU_TS, ts = GVA_GPU + POOL_SCRATCH + SCRATCH_PRESENT_TS;
	q[n++] = a52g_pkt7(A52G_CP_EVENT_WRITE, 4u); q[n++] = A52G_EV_PC_CCU_FLUSH_COLOR; q[n++] = ccu; q[n++] = 0; q[n++] = seq;
	q[n++] = a52g_pkt7(A52G_CP_EVENT_WRITE, 1u); q[n++] = A52G_EV_PC_CCU_INV_COLOR;
	/* V89r15: without this the 2D source read stale UCHE lines (the phase 8
	 * fill, 3968/3968 words); the shadow changes every frame. */
	q[n++] = a52g_pkt7(A52G_CP_EVENT_WRITE, 1u); q[n++] = A52G_EV_CACHE_INVALIDATE;
	q[n++] = a52g_pkt7(A52G_CP_WAIT_FOR_IDLE, 0);
	q[n++] = a52g_pkt4(A6XX_RB_CCU_CNTL, 1u); q[n++] = A52G_RB_CCU_CNTL_BYPASS;
	if (rows) {
		a52g_r2d_copy(q, &n, src, dst, A52G_COPY_PITCH / 4u, rows);
	}
	if (tail) {
		a52g_r2d_copy(q, &n, src + rows * A52G_COPY_PITCH, dst + rows * A52G_COPY_PITCH, tail, 1u);
	}
	q[n++] = a52g_pkt7(A52G_CP_EVENT_WRITE, 4u); q[n++] = A52G_EV_PC_CCU_FLUSH_COLOR; q[n++] = ccu; q[n++] = 0; q[n++] = seq;
	q[n++] = a52g_pkt7(A52G_CP_EVENT_WRITE, 4u); q[n++] = A52G_CACHE_FLUSH_TS; q[n++] = ts; q[n++] = 0; q[n++] = seq;
	return n;
}

/* Queue without logging (presents, client IBs), with a52m.lock held. The
 * unconsumed span is [RPTR, WPTR) around the ring: wait (up to 2 s) until the
 * new dwords miss it. A wrap waits for the CP to catch up, then pads the ring
 * end with one CP_NOP. */
static bool
a52g_ring_put(const uint32_t *dw, uint32_t n)
{
	uint32_t w = a52g.wptr;
	bool wrap = w + n >= A52G_RING_DW;
	if (n + 2u >= A52G_RING_DW) {
		return false;
	}
	for (unsigned us = 0;; us += 20u) {
		uint32_t r = a52g_rd(a52g.gpu, A6XX_CP_RB_RPTR * 4u);
		if (wrap ? r == w : (r <= w || w + n < r)) {
			break;
		}
		if (us >= 2000000u) {
			return false;
		}
		delay(20);
	}
	if (wrap) {
		a52g_pw(POOL_RING + 4u * w, a52g_pkt7(A52G_CP_NOP, A52G_RING_DW - w - 1u));
		w = 0;
	}
	for (uint32_t i = 0; i < n; ++i) {
		a52g_pw(POOL_RING + 4u * (w + i), dw[i]);
	}
	a52g.wptr = w + n;
	__asm__ volatile ("dsb sy" ::: "memory");
	a52g_gpu_wr(A6XX_CP_RB_WPTR, a52g.wptr);
	return true;
}

/* Map bytes at gva (2 MiB aligned) through consecutive L3 tables from table:
 * kva ? kernel VA resolved per 4 KiB : physically contiguous base. */
static bool
a52g_map_gpu_range(uint32_t table, uint32_t gva, uint64_t base, uint64_t bytes, bool kva)
{
	uint64_t pa0 = a52g.pool_pa;
	uint32_t tables = (uint32_t)((bytes + 0x1fffffu) >> 21);
	if ((gva & 0x1fffffu) || tables > A52G_PRESENT_TABLES || (base & 0xfffu)) {
		return false;
	}
	for (uint32_t t = 0; t < tables; ++t) {
		a52g_pw64(POOL_GPU_L2 + 8u * (((gva >> 21) + t) & 0x1ffu), (pa0 + table + 0x1000u * t) | 3u);
	}
	for (uint64_t o = 0; o < bytes; o += 0x1000u) {
		uint64_t pa = base + o;
		if (kva) {
			ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)(base + o));
			if (!pn) {
				return false;
			}
			pa = ptoa_64(pn) | ((base + o) & PAGE_MASK);
		}
		a52g_map(table + 0x1000u * (uint32_t)(o >> 21), gva + (uint32_t)o, pa, 0x1000u, false);
	}
	return true;
}

/* Phase 9 (level 12): step 21 checks the present copy primitive on a
 * per-word-unique pattern, including the tail row and no overrun. Step 22
 * waits for AppleCLCD to register its shadow, maps it and the panel buffer
 * for the GPU, flushes the GPU TLB, then hands presenting to push(). */
unsigned a52q_gpu_disp(unsigned bit);

static bool
a52g_phase9(void)
{
	uint32_t q[128];
	const uint32_t len = 0x4000u - 0x200u, words = 0x4000u / 4u;
	a52g.fast = false;	/* the new phase 9 steps keep the full pause */
	a52g_log("A52GPU: step 21 next: patterned byte-range copy %#x bytes (%u rows + %u-px tail)\n", len,
	    len / A52G_COPY_PITCH, (len % A52G_COPY_PITCH) / 4u);
	a52g_sleep(31000);
	if (!a52g_gx_state("before-copy-test")) {
		return false;
	}
	for (uint32_t i = 0; i < words; ++i) {
		a52g_pw(POOL_BLIT_A + 4u * i, (i * 0x9e3779b1u) ^ 0x00a52a52u);
		a52g_pw(POOL_BLIT_B + 4u * i, A52G_POISON);
	}
	a52g_pw(POOL_SCRATCH + SCRATCH_PRESENT_TS, 0);
	__asm__ volatile ("dsb sy" ::: "memory");
	uint32_t n = a52g_copy_bytes(q, GVA_GPU + POOL_BLIT_A, GVA_GPU + POOL_BLIT_B, len, 0x30u);
	bool ran = a52g_ring(q, n, "copy_test");
	bool done = ran && a52g_scratch_poll(SCRATCH_PRESENT_TS, 0x30u, "copy_test");
	uint32_t bad = 0, over = 0, first = 0;
	for (uint32_t i = 0; i < words; ++i) {
		uint32_t v = a52g_pr(POOL_BLIT_B + 4u * i);
		if (i < len / 4u ? v != ((i * 0x9e3779b1u) ^ 0x00a52a52u) : v != A52G_POISON) {
			if (!bad++ && !over) {
				first = i;
			}
			over += i >= len / 4u;
		}
	}
	a52g_log("A52GPU: copy test %u dwords: %u/%u words wrong (%u past the end), first %u: %#x\n", n, bad, words, over,
	    first, a52g_pr(POOL_BLIT_B + 4u * first));
	a52g_gpu_fault_log("after-copy-test");
	if (!done || bad) {
		return false;
	}

	a52g_log("A52GPU: step 22 next: map the AppleCLCD shadow and the panel for the GPU\n");
	a52g_sleep(31000);
	uint64_t fb = 0;
	uint32_t w = 0, h = 0, stride = 0;
	for (unsigned s = 0; s < 120u && !a52p.shadow; ++s) {
		a52g_sleep(1000);
	}
	const void *shadow = a52p.shadow;
	uint64_t bytes = (uint64_t)stride * h;
	if (!shadow || !a52q_ui_framebuffer(&fb, &w, &h, &stride) || (bytes = (uint64_t)stride * h) != a52p.bytes ||
	    bytes > (uint64_t)A52G_PRESENT_TABLES << 21 || (bytes & 3u) || fb != A52Q_UI_PHYS) {
		a52g_log("A52GPU: present setup refused: shadow %p bytes %llu fb %#llx %ux%u stride %u\n", shadow,
		    (unsigned long long)a52p.bytes, (unsigned long long)fb, w, h, stride);
		return false;
	}
	if (!a52g_map_gpu_range(POOL_PRESENT_L3, GVA_SHADOW, (uint64_t)(uintptr_t)shadow, bytes, true) ||
	    !a52g_map_gpu_range(POOL_PRESENT_L3 + 0x1000u * A52G_PRESENT_TABLES, GVA_PANEL, fb, bytes, false)) {
		a52g_log("A52GPU: present mapping failed\n");
		return false;
	}
	if (a52q_gpu_disp(64u)) {
		vm_offset_t fit = 0;
		bool ok = kmem_alloc(kernel_map, &fit, round_page(A52G_FIT_BYTES), KMA_DATA | KMA_ZERO | KMA_PERMANENT,
		    VM_KERN_MEMORY_IOKIT) == KERN_SUCCESS;
		if (ok) {
			flush_dcache64((addr64_t)fit, (unsigned)round_page(A52G_FIT_BYTES), FALSE);
			ok = a52g_map_gpu_range(POOL_PRESENT_L3 + 0x2000u * A52G_PRESENT_TABLES, GVA_FIT, fit, round_page(A52G_FIT_BYTES), true);
		}
		a52f.fit = ok;
		a52g_log("A52DISP: whole %ux%u picture scaled to %ux%u: %s\n", A52G_FIT_W, A52G_FIT_H, A52Q_UI_WIDTH,
		    A52Q_UI_HEIGHT, ok ? "GPU" : "NO GPU BUFFER, CPU only");
	}
	uint32_t c = SMMU_CB((uint32_t)a52g.gcb);
	__asm__ volatile ("dsb sy" ::: "memory");
	a52g_wr(a52g.smmu, c + CB_TLBIALL, 0);
	a52g_wr(a52g.smmu, c + CB_TLBSYNC, 0);
	bool synced = a52g_wait(a52g.smmu, c + CB_TLBSTATUS, 1u, 0, 10000);
	a52g_log("A52GPU: present maps shadow %p -> gva %#x, panel %#llx -> gva %#x, %llu bytes (%u rows + %u-px tail) %s\n",
	    shadow, GVA_SHADOW, (unsigned long long)fb, GVA_PANEL, (unsigned long long)bytes,
	    (uint32_t)(bytes / A52G_COPY_PITCH), (uint32_t)(bytes % A52G_COPY_PITCH) / 4u, synced ? "tlb synced" : "TLB SYNC TIMEOUT");
	if (!synced) {
		return false;
	}
	a52p.seq = 0x1000u;
	__atomic_store_n(&a52p.state, 1, __ATOMIC_RELEASE);
	return true;
}

int
a52q_gpu_present_register(const void *shadow, uint64_t bytes)
{
	if (!a52g.started || a52g.level < 12 || a52p.shadow || !shadow) {
		return 0;
	}
	a52p.bytes = bytes;
	__atomic_store_n(&a52p.shadow, shadow, __ATOMIC_RELEASE);
	return 1;
}

static int
a52g_present_off(const char *why, uint32_t a, uint32_t b)
{
	__atomic_store_n(&a52p.state, 2, __ATOMIC_RELEASE);
	a52g_log("A52GPU: present OFF after %llu frames (%s %#x %#x); CPU push resumes\n", (unsigned long long)a52p.n, why, a, b);
	return -1;
}

/* V89r30: a client used an address that is not mapped. Report it (at most 24 per
 * boot), clear the sticky status and carry on: HUPCF keeps the GPU running. */
static void
a52m_bad_address(uint32_t fsr)
{
	uint32_t c = SMMU_CB((uint32_t)a52g.gcb);
	if (a52m.bad_addresses++ < 24u) {
		a52g_log("A52GPU: bad address %u: fsr %#x far %#x%08x fsynr0 %#x (client window %u) done %u issued %u; continuing\n",
		    a52m.bad_addresses, fsr, a52g_rd(a52g.smmu, c + CB_FAR + 4u), a52g_rd(a52g.smmu, c + CB_FAR),
		    a52g_rd(a52g.smmu, c + CB_FSYNR0), a52g_rd(a52g.smmu, c + CB_FAR + 4u),
		    a52g_pr(POOL_SCRATCH + SCRATCH_V2_TS), a52m.seq);
	}
	a52g_wr(a52g.smmu, c + CB_FSR, 0xffffffffu);
}

/* V89r35 boot-arg a52qdisp, one bit per change: 1 wait for the GPU before the CPU copies
 * a finished frame, 2 fixed 60 Hz ticks, 4 start the panel copy while the panel link is
 * idle, 8 refresh the panel at every tick (a52q_ui_refresh_tune). V89r36: 16 the panel's
 * own 60 Hz mode, 32 the GPU copies the finished frame (a52q_gpu_frame). V89r39: 64 the
 * whole iOS picture is scaled to the panel instead of cut off at the edges. */
unsigned a52q_gpu_disp(unsigned bit);
unsigned
a52q_gpu_disp(unsigned bit)
{
	static unsigned bits, known;
	if (!known) {
		unsigned v = 0;
		(void)PE_parse_boot_argn("a52qdisp", &v, sizeof(v));
		bits = v;
		__atomic_store_n(&known, 1u, __ATOMIC_RELEASE);
	}
	return bits & bit;
}

extern int a52q_ui_link_busy(void);
extern int a52q_v2_wait(uint32_t fence, uint64_t timeout_ns);

/* backboardd hands over a frame once its GPU work is queued, not finished; Apple's
 * display hardware waits for it. Without the shadow lock held. */
void a52q_gpu_settle(void);
void
a52q_gpu_settle(void)
{
	if (!a52q_gpu_disp(1u) || !a52m.ready || a52m.hung) {
		return;
	}
	uint32_t fence = __atomic_load_n(&a52m.seq, __ATOMIC_ACQUIRE);
	uint64_t t0 = mach_absolute_time(), ns = 0;
	bool pending = (int32_t)(a52g_pr(POOL_SCRATCH + SCRATCH_V2_TS) - fence) < 0;
	int late = pending ? a52q_v2_wait(fence, 100000000ull) : 0;
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	(void)__atomic_fetch_add(&a52p.settle_n, 1, __ATOMIC_RELAXED);
	(void)__atomic_fetch_add(&a52p.settle_pending, pending, __ATOMIC_RELAXED);
	(void)__atomic_fetch_add(&a52p.settle_ns, ns, __ATOMIC_RELAXED);
	(void)__atomic_fetch_add(&a52p.settle_late, late != 0, __ATOMIC_RELAXED);
	if (ns > a52p.settle_max) {
		a52p.settle_max = ns;
	}
}

/* V89r40: an app that locks a surface to read it waits for the GPU work queued so far, as on
 * an iPhone (surface_lock.py). True if it waited: the caller then drops stale cache lines.
 * Not backboardd (its frames have their own wait) and not locks for writing, only counted.
 * Boot-arg a52qlock=0 turns it off. */
bool a52q_gpu_read_lock(uint32_t id, bool read_only);
bool
a52q_gpu_read_lock(uint32_t id, bool read_only)
{
	extern void proc_selfname(char *buf, int size);
	static uint32_t known, on, waits, writes, lates;
	static uint64_t total;
	char name[32] = "";
	if (!__atomic_load_n(&known, __ATOMIC_ACQUIRE)) {
		uint32_t v = 1u;
		(void)PE_parse_boot_argn("a52qlock", &v, sizeof(v));
		on = v;
		__atomic_store_n(&known, 1u, __ATOMIC_RELEASE);
	}
	if (!on || !a52m.ready || a52m.hung) {
		return false;
	}
	uint32_t fence = __atomic_load_n(&a52m.seq, __ATOMIC_ACQUIRE);
	if ((int32_t)(a52g_pr(POOL_SCRATCH + SCRATCH_V2_TS) - fence) >= 0) {
		return false;
	}
	proc_selfname(name, sizeof(name));
	if (!strcmp(name, "backboardd")) {
		return false;
	}
	if (!read_only) {
		(void)__atomic_fetch_add(&writes, 1u, __ATOMIC_RELAXED);
		return false;
	}
	uint64_t t0 = mach_absolute_time(), ns = 0;
	bool late = a52q_v2_wait(fence, 200000000ull) != 0;
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	uint32_t n = __atomic_add_fetch(&waits, 1u, __ATOMIC_RELAXED);
	uint64_t sum = __atomic_add_fetch(&total, ns, __ATOMIC_RELAXED);
	uint32_t l = __atomic_add_fetch(&lates, late, __ATOMIC_RELAXED);
	if (n <= 8u || !(n & (n - 1u))) {
		a52g_log("A52LOCK: %s read surface %u after %llu us; %u waits %llu ms late %u, %u write locks while the GPU worked\n",
		    name, id, (unsigned long long)(ns / 1000u), n, (unsigned long long)(sum / 1000000u), l,
		    __atomic_load_n(&writes, __ATOMIC_RELAXED));
	}
	return true;
}

/* V89r36: with bit 32 the GPU copies the frame, queued behind the work that draws it. So
 * swap_end neither waits for that work nor copies 10 MB; it waits only until the work of
 * the frame before is done, which keeps at most two frames queued. */
bool a52q_gpu_frame_ready(void);
bool
a52q_gpu_frame_ready(void)
{
	return a52q_gpu_disp(32u) && __atomic_load_n(&a52p.state, __ATOMIC_ACQUIRE) == 1 && a52p.checked >= 3u &&
	       a52m.ready && !a52m.hung && !a52f.bad && (a52f.fit || !a52q_gpu_disp(64u));
}

bool a52q_gpu_frame_done(uint32_t seq);
bool
a52q_gpu_frame_done(uint32_t seq)
{
	return (int32_t)(a52g_pr(POOL_SCRATCH + SCRATCH_FRAME_TS) - seq) >= 0;
}

/* Who writes the shadow next; with the shadow lock held. To the GPU: CPU data leaves the
 * cache first. To the CPU: queued copies end first, then stale cache lines go. */
void a52q_gpu_frame_owner(bool gpu);
void
a52q_gpu_frame_owner(bool gpu)
{
	if (a52f.gpu == gpu) {
		return;
	}
	for (unsigned us = 0; !gpu && us < 200000u && !a52m.hung && !a52q_gpu_frame_done(a52f.seq); us += 20u) {
		delay(20);
	}
	flush_dcache64((addr64_t)(uintptr_t)a52p.shadow, (unsigned)a52p.bytes, FALSE);
	__atomic_store_n(&a52f.gpu, gpu, __ATOMIC_RELEASE);
}

bool a52q_gpu_frame_is_gpu(void);
bool
a52q_gpu_frame_is_gpu(void)
{
	return __atomic_load_n(&a52f.gpu, __ATOMIC_ACQUIRE);
}

/* A scaled pixel mixes neighbours: each colour must lie within those of the 3x3 pixels around
 * its place in the surface (2 steps of rounding allowed). */
static bool
a52g_fit_pixel(uintptr_t cpu, uint32_t pitch, uint32_t x, uint32_t y, uint32_t px, uint32_t py, uint32_t d)
{
	uint32_t cx = (2u * px + 1u) * A52G_FIT_W / (2u * A52Q_UI_WIDTH), cy = (2u * py + 1u) * A52G_FIT_H / (2u * A52Q_UI_HEIGHT);
	for (unsigned c = 0; c < 32u; c += 8u) {
		uint32_t lo = 255u, hi = 0, v = (d >> c) & 255u;
		for (uint32_t j = cy ? cy - 1u : 0; j <= cy + 1u && j < A52G_FIT_H; ++j) {
			for (uint32_t i = cx ? cx - 1u : 0; i <= cx + 1u && i < A52G_FIT_W; ++i) {
				uint32_t s = (*(const volatile uint32_t *)(cpu + (uint64_t)(y + j) * pitch + 4u * (x + i)) >> c) & 255u;
				lo = s < lo ? s : lo;
				hi = s > hi ? s : hi;
			}
		}
		if (v + 2u < lo || v > hi + 2u) {
			return false;
		}
	}
	return true;
}

/* The first pictures are compared with the surface; one wrong pixel ends it for good. */
static bool
a52g_frame_check(uint32_t seq, uintptr_t cpu, uint32_t pitch, uint32_t x, uint32_t y)
{
	unsigned us = 0;
	while (!a52q_gpu_frame_done(seq) && us < 200000u && !a52m.hung) {
		delay(20);
		us += 20u;
	}
	bool done = a52q_gpu_frame_done(seq);
	uint32_t wrong = 0, varied = 0, first = 0;
	flush_dcache64((addr64_t)(uintptr_t)a52p.shadow, (unsigned)a52p.bytes, FALSE);
	flush_dcache64((addr64_t)(cpu + (uint64_t)y * pitch), (a52f.fit ? A52G_FIT_H : A52Q_UI_HEIGHT) * pitch, FALSE);
	for (uint32_t i = 0; i < 4096u; ++i) {
		uint32_t py = (i * 1201u) % A52Q_UI_HEIGHT, px = (i * 769u) % A52Q_UI_WIDTH;
		uint32_t s = *(const volatile uint32_t *)(cpu + (uint64_t)(y + py) * pitch + 4u * (x + px));
		uint32_t d = *(const volatile uint32_t *)((uintptr_t)a52p.shadow + (uint64_t)py * A52Q_UI_STRIDE + 4u * px);
		first = i ? first : s;
		varied += s != first;
		wrong += a52f.fit ? !a52g_fit_pixel(cpu, pitch, x, y, px, py, d) : s != d;
	}
	++a52f.tries;
	a52f.good += done && !wrong && varied > 64u;
	if (!done || wrong || a52f.good == 3u || a52f.tries == 1u) {
		a52g_log("A52DISP: GPU frame check %u: %u/4096 pixels wrong, %u vary, %s after %u us\n", a52f.tries, wrong, varied,
		    done ? "done" : "NOT DONE", us);
	}
	return done && !wrong;
}

/* Queue the copy of a panel-sized part of the surface at GPU address src (cpu: the same
 * bytes for the first checks). 0: not queued, the CPU has to do it. */
uint32_t a52q_gpu_frame(uint64_t src, uintptr_t cpu, uint32_t pitch, uint32_t x, uint32_t y);
uint32_t
a52q_gpu_frame(uint64_t src, uintptr_t cpu, uint32_t pitch, uint32_t x, uint32_t y)
{
	uint32_t q[320], n = 0;
	uint32_t ccu = GVA_GPU + POOL_SCRATCH + SCRATCH_CCU_TS, ts = GVA_GPU + POOL_SCRATCH + SCRATCH_FRAME_TS;
	uint64_t t0 = mach_absolute_time(), ns = 0;
	if (!a52q_gpu_frame_ready() || !a52f.gpu || (src & 63u) || (pitch & 63u) || pitch > 0x4000u ||
	    4u * ((uint64_t)x + (a52f.fit ? A52G_FIT_W : A52Q_UI_WIDTH)) > pitch || y > 0x1000u) {
		return 0;
	}
	(void)a52q_v2_wait(a52f.client, 100000000ull);
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	uint32_t seq = a52f.seq + 1u;
	q[n++] = a52g_pkt7(A52G_CP_EVENT_WRITE, 4u); q[n++] = A52G_EV_PC_CCU_FLUSH_COLOR; q[n++] = ccu; q[n++] = 0; q[n++] = seq;
	q[n++] = a52g_pkt7(A52G_CP_EVENT_WRITE, 1u); q[n++] = A52G_EV_PC_CCU_INV_COLOR;
	q[n++] = a52g_pkt7(A52G_CP_EVENT_WRITE, 1u); q[n++] = A52G_EV_CACHE_INVALIDATE;
	q[n++] = a52g_pkt7(A52G_CP_WAIT_FOR_IDLE, 0);
	q[n++] = a52g_pkt4(A6XX_RB_CCU_CNTL, 1u); q[n++] = A52G_RB_CCU_CNTL_BYPASS;
	if (a52f.fit) {
		a52g_fit_rows(q, &n, src, pitch, x, y, ccu, seq);
	} else {
		a52g_frame_rows(q, &n, src, pitch, x, y);
	}
	q[n++] = a52g_pkt7(A52G_CP_EVENT_WRITE, 4u); q[n++] = A52G_EV_PC_CCU_FLUSH_COLOR; q[n++] = ccu; q[n++] = 0; q[n++] = seq;
	q[n++] = a52g_pkt7(A52G_CP_EVENT_WRITE, 4u); q[n++] = A52G_CACHE_FLUSH_TS; q[n++] = ts; q[n++] = 0; q[n++] = seq;
	lck_mtx_lock(a52m.lock);
	bool queued = !a52m.hung && a52g_ring_put(q, n);
	if (queued) {
		a52f.seq = seq;
		a52f.client = a52m.seq;
	}
	lck_mtx_unlock(a52m.lock);
	if (!queued) {
		return 0;
	}
	++a52f.n;
	a52f.wait_ns += ns;
	a52f.wait_max = ns > a52f.wait_max ? ns : a52f.wait_max;
	if (a52f.good < 3u && a52f.tries < 200u && !a52g_frame_check(seq, cpu, pitch, x, y)) {
		a52f.bad = true;
		a52g_log("A52DISP: GPU frames OFF, the CPU copies them\n");
		return 0;
	}
	return seq;
}

void a52q_gpu_frame_cpu(void);
void
a52q_gpu_frame_cpu(void)
{
	(void)__atomic_fetch_add(&a52f.cpu, 1, __ATOMIC_RELAXED);
}

/* How much later the next display tick should be: the link was still busy at this one. */
uint64_t a52q_gpu_phase_ns(void);
uint64_t
a52q_gpu_phase_ns(void)
{
	uint64_t ns = __atomic_exchange_n(&a52p.phase_ns, 0, __ATOMIC_RELAXED);
	return ns > 1000000u ? 1000000u : ns;
}

/* The copy writes the picture the panel link reads. Started while the link is idle and
 * nothing is queued ahead, it stays ahead of the reader. At most 10 ms, then copy anyway. */
static void
a52g_present_sync(void)
{
	uint64_t t0 = mach_absolute_time(), ns = 0, link = 0;
	bool ok = false;
	while (ns < 10000000u && !a52m.hung) {
		bool idle = a52g_pr(POOL_SCRATCH + SCRATCH_V2_TS) == __atomic_load_n(&a52m.seq, __ATOMIC_ACQUIRE);
		bool busy = a52q_ui_link_busy() != 0;
		if (idle && !busy) {
			ok = true;
			break;
		}
		link += idle ? 20000u : 0u;
		delay(20);
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	}
	a52p.sync_ns += ns;
	a52p.in_time += ok;
	a52p.not_in_time += !ok;
	__atomic_store_n(&a52p.phase_ns, link, __ATOMIC_RELAXED);
}

/* Called by AppleCLCD::push() with the shadow lock held. 1: the GPU copied the
 * whole shadow into the panel; 0: not presenting; -1: just switched off (the
 * caller then repushes everything with the CPU); 2: late, and the shadow is the GPU's:
 * try again at the next tick. */
static int
a52k_a52q_gpu_present(const void *shadow, uint64_t bytes)
{
	uint32_t q[128];
	if (__atomic_load_n(&a52p.state, __ATOMIC_ACQUIRE) != 1) {
		return 0;
	}
	if (shadow != a52p.shadow || bytes != a52p.bytes) {
		return a52g_present_off("shadow changed", (uint32_t)bytes, (uint32_t)a52p.bytes);
	}
	/* V89r30: a late copy is still queued: do not add another one behind it */
	if (a52p.late && a52m.ready && !a52m.hung && a52g_pr(POOL_SCRATCH + SCRATCH_PRESENT_TS) != a52p.seq) {
		if (a52m_stalled()) {
			a52m_hang(a52m.seq);
		}
		return a52q_gpu_frame_is_gpu() ? 2 : -1;
	}
	uint64_t t0 = mach_absolute_time(), t1, t2, ns;
	if (!a52q_gpu_frame_is_gpu()) {
		flush_dcache64((addr64_t)(uintptr_t)shadow, (unsigned)bytes, FALSE);
	}
	if (a52q_gpu_disp(4u) && a52m.ready) {
		a52g_present_sync();
	}
	t1 = mach_absolute_time();
	uint32_t seq = ++a52p.seq;
	uint32_t n = a52g_copy_bytes(q, GVA_SHADOW, GVA_PANEL, (uint32_t)bytes, seq);
	if (a52m.hung) {
		return a52g_present_off("gpu hung", a52m.faults, a52m.seq);
	}
	lck_mtx_lock(a52m.lock);
	bool queued = a52g_ring_put(q, n);
	lck_mtx_unlock(a52m.lock);
	if (!queued) {
		return a52g_present_off("ring", n, a52g.wptr);
	}
	/* Client IBs (phase 10) may be queued ahead of the copy. */
	unsigned us = 0, limit = a52m.ready ? 500000u : 100000u;
	while (a52g_pr(POOL_SCRATCH + SCRATCH_PRESENT_TS) != seq && us < limit) {
		delay(20);
		us += 20u;
	}
	t2 = mach_absolute_time();
	uint32_t ts = a52g_pr(POOL_SCRATCH + SCRATCH_PRESENT_TS);
	uint32_t fsr = a52g_rd(a52g.smmu, SMMU_CB((uint32_t)a52g.gcb) + CB_FSR) & 0xc00001feu;
	if (fsr && a52m.ready) {
		a52m_bad_address(fsr);
		fsr = 0;
	}
	if (ts != seq && a52m.ready && !a52m.hung) {
		/* long client work ahead of the copy: the CPU pushes until it is through */
		if (a52p.late++ == 0) {
			a52g_log("A52GPU: present frame late (%#x, want %#x); CPU push for now\n", ts, seq);
		}
		return a52q_gpu_frame_is_gpu() ? 2 : -1;
	}
	if (ts != seq || fsr) {
		return a52g_present_off(ts != seq ? "fence timeout" : "gpu smmu fault", ts, fsr);
	}
	a52p.late = 0;
	uint64_t cns = 0, wns = 0;
	absolutetime_to_nanoseconds(t2 - t0, &ns);
	absolutetime_to_nanoseconds(t1 - t0, &cns);
	absolutetime_to_nanoseconds(t2 - t1, &wns);
	if (a52p.checked < 3u) {
		const volatile uint32_t *panel = (const volatile uint32_t *)a52q_ui_pixels();
		const uint32_t *sh = (const uint32_t *)shadow;
		uint32_t wrong = 0, nw = (uint32_t)(bytes / 4u);
		for (uint32_t i = 0; panel && i < 64u; ++i) {
			uint32_t k = (uint32_t)((uint64_t)i * (nw - 1u) / 63u);
			wrong += panel[k] != sh[k];
		}
		a52g_log("A52GPU: present check %u: %u/64 sampled words differ (%u dwords, gpu %llu us)\n", a52p.checked + 1u,
		    panel ? wrong : 64u, n, (unsigned long long)(wns / 1000u));
		if (!panel || wrong) {
			return a52g_present_off("readback", wrong, a52p.checked);
		}
		++a52p.checked;
	}
	++a52p.n;
	a52p.ns += ns;
	a52p.clean_ns += cns;
	a52p.wait_ns += wns;
	if (ns > a52p.max) {
		a52p.max = ns;
	}
	uint64_t since = 0;
	absolutetime_to_nanoseconds(t2 - a52p.last_log, &since);
	if (!a52p.last_log || since >= 30ull * NSEC_PER_SEC) {
		a52g_log("A52GPU: present n=%llu avg_us=%llu max_us=%llu clean_us=%llu gpu_us=%llu\n", (unsigned long long)a52p.n,
		    (unsigned long long)(a52p.ns / a52p.n / 1000u), (unsigned long long)(a52p.max / 1000u),
		    (unsigned long long)(a52p.clean_ns / a52p.n / 1000u), (unsigned long long)(a52p.wait_ns / a52p.n / 1000u));
		a52g_log("A52DISP: copies in time %llu not %llu wait avg %llu us; swaps %llu with GPU work pending %llu wait avg %llu max %llu us late %llu\n",
		    a52p.in_time, a52p.not_in_time, a52p.sync_ns / a52p.n / 1000u, a52p.settle_n, a52p.settle_pending,
		    a52p.settle_n ? a52p.settle_ns / a52p.settle_n / 1000u : 0, a52p.settle_max / 1000u, a52p.settle_late);
		a52g_log("A52DISP: frames by GPU %llu CPU %llu, wait for the frame before avg %llu max %llu us\n", a52f.n, a52f.cpu,
		    a52f.n ? a52f.wait_ns / a52f.n / 1000u : 0, a52f.wait_max / 1000u);
		a52p.last_log = t2;
	}
	return 1;
}

int
a52q_gpu_present(const void *shadow, uint64_t bytes)
{
	a52q_kp(2, 1);
	int r = a52k_a52q_gpu_present(shadow, bytes);
	if (r <= 0) {
		a52q_gpu_frame_owner(false);    /* the CPU reads the shadow now */
	}
	a52q_kp(2, 0);
	return r;
}

/* ---- phase 10 (level 13): NativeAdreno core ---- */

static uint64_t
a52g_pr64(uint32_t off)
{
	return (uint64_t)a52g_pr(off) | ((uint64_t)a52g_pr(off + 4u) << 32);
}

static volatile uint32_t *
a52m_tva(uint32_t off)
{
	return (volatile uint32_t *)(a52m.tpool[off / A52M_TCHUNK] + off % A52M_TCHUNK);
}

static void
a52m_tw64(uint32_t off, uint64_t val)
{
	volatile uint32_t *p = a52m_tva(off);
	p[0] = (uint32_t)val;
	p[1] = (uint32_t)(val >> 32);
}

static uint64_t
a52m_tr64(uint32_t off)
{
	volatile uint32_t *p = a52m_tva(off);
	return (uint64_t)p[0] | ((uint64_t)p[1] << 32);
}

/* A zeroed table from the free list or the unused rest of the pool; -1: none. */
static int64_t
a52m_table(void)
{
	uint32_t t;
	if (a52m.tfree) {
		t = a52m.tfree - 1u;
		a52m.tfree = a52m.tlink[t];
		for (uint32_t i = 0; i < 0x1000u; i += 8u) {
			a52m_tw64((t << 12) + i, 0);
		}
		__asm__ volatile ("dsb sy" ::: "memory");       /* zeroes before the entry that points here */
	} else if (a52m.tnext < a52m.tpool_len) {
		t = a52m.tnext >> 12;
		a52m.tnext += 0x1000u;
	} else {
		if (!a52m.tfull) {
			a52m.tfull = true;
			a52g_log("A52GPU: v2 table pool FULL (%u tables in use)\n", a52m.tpool_len >> 12);
		}
		return -1;
	}
	a52m.tlive[t] = 0;
	return (int64_t)t << 12;
}

/* An empty table, already unhooked: not reusable before a52m_tlb. */
static void
a52m_retire(uint32_t off)
{
	a52m.tlink[off >> 12] = (uint16_t)a52m.tpend;
	a52m.tpend = (off >> 12) + 1u;
}

/* After a TLB flush that completed: the retired tables are free. */
static void
a52m_reclaim(void)
{
	while (a52m.tpend) {
		uint32_t t = a52m.tpend - 1u;
		a52m.tpend = a52m.tlink[t];
		a52m.tlink[t] = (uint16_t)a52m.tfree;
		a52m.tfree = t + 1u;
		a52m.tfrees++;
	}
}

/* The next-level table of a table entry (an L1 entry in the pool, an L2 entry
 * in tpool), as a tpool offset; a missing one is taken from tpool if alloc.
 * -1: none, the pool is used up, or the entry points outside tpool. */
static int64_t
a52m_next(bool in_pool, uint32_t off, bool alloc)
{
	uint64_t e = in_pool ? a52g_pr64(off) : a52m_tr64(off);
	if (e & 1u) {
		uint64_t pa = e & 0xfffffff000ull;
		for (uint32_t c = 0; (e & 3u) == 3u && c < a52m.tpool_len / A52M_TCHUNK; ++c) {
			if (pa >= a52m.tpool_pa[c] && pa < a52m.tpool_pa[c] + A52M_TCHUNK) {
				return (int64_t)(c * A52M_TCHUNK + (uint32_t)(pa - a52m.tpool_pa[c]));
			}
		}
		return -1;
	}
	int64_t t = alloc ? a52m_table() : -1;
	if (t < 0) {
		return -1;
	}
	uint64_t ne = (a52m.tpool_pa[(uint32_t)t / A52M_TCHUNK] + (uint32_t)t % A52M_TCHUNK) | 3u;
	if (in_pool) {
		a52g_pw64(off, ne);
	} else {
		a52m_tw64(off, ne);
		a52m.tlive[off >> 12]++;
	}
	return t;
}

/* One 4 KiB page at iova (4 GiB .. 512 GiB: the pool's GiB 1 is never
 * touched), normal non-cacheable, AP 01 read/write or AP 11 read-only. */
static bool
a52m_map_page(uint64_t iova, uint64_t pa, bool ro)
{
	if (iova < (1ull << 32) || (iova >> 39) || (iova & 0xfffu) || (pa & 0xfffu) || (pa >> 40)) {
		return false;
	}
	int64_t t2 = a52m_next(true, POOL_GPU_L1 + 8u * (uint32_t)((iova >> 30) & 0x1ffu), true);
	if (t2 < 0) {
		return false;
	}
	int64_t t3 = a52m_next(false, (uint32_t)t2 + 8u * (uint32_t)((iova >> 21) & 0x1ffu), true);
	if (t3 < 0) {
		return false;
	}
	uint32_t e = (uint32_t)t3 + 8u * (uint32_t)((iova >> 12) & 0x1ffu);
	if (!(a52m_tr64(e) & 1u)) {
		a52m.tlive[(uint32_t)t3 >> 12]++;
	}
	a52m_tw64(e, pa | (1u << 10) | (3u << 8) | ((ro ? 3u : 1u) << 6) | 3u);
	return true;
}

/* Clear one page's entry, and unhook the tables this leaves empty. */
static void
a52m_unmap_page(uint64_t va)
{
	uint32_t l1 = POOL_GPU_L1 + 8u * (uint32_t)((va >> 30) & 0x1ffu);
	int64_t t2 = a52m_next(true, l1, false);
	if (t2 < 0) {
		return;
	}
	uint32_t l2 = (uint32_t)t2 + 8u * (uint32_t)((va >> 21) & 0x1ffu);
	int64_t t3 = a52m_next(false, l2, false);
	if (t3 >= 0) {
		uint32_t e = (uint32_t)t3 + 8u * (uint32_t)((va >> 12) & 0x1ffu);
		if (a52m_tr64(e) & 1u) {
			a52m_tw64(e, 0);
			a52m.tlive[(uint32_t)t3 >> 12]--;
		}
		if (a52m.tlive[(uint32_t)t3 >> 12] == 0) {
			a52m_tw64(l2, 0);
			a52m.tlive[(uint32_t)t2 >> 12]--;
			a52m_retire((uint32_t)t3);
		}
	}
	if (a52m.tlive[(uint32_t)t2 >> 12] == 0) {
		a52g_pw64(l1, 0);
		a52m_retire((uint32_t)t2);
	}
}

static bool
a52m_tlb(void)
{
	uint32_t c = SMMU_CB((uint32_t)a52g.gcb);
	__asm__ volatile ("dsb sy" ::: "memory");
	a52g_wr(a52g.smmu, c + CB_TLBIALL, 0);
	a52g_wr(a52g.smmu, c + CB_TLBSYNC, 0);
	return a52g_wait(a52g.smmu, c + CB_TLBSTATUS, 1u, 0, 10000);
}

bool
a52q_v2_ready(void)
{
	if (!a52m.ready) {
		return false;
	}
	lck_mtx_lock(a52m.lock);        /* waits for a recovery that is under way */
	bool ok = !a52m.hung;
	lck_mtx_unlock(a52m.lock);
	return ok;
}

static int
a52k_a52q_v2_window(uint64_t *base, uint64_t *size)
{
	if (!a52m.ready) {
		return ENXIO;
	}
	lck_mtx_lock(a52m.lock);
	for (uint32_t i = 0; i < A52M_WINDOWS; ++i) {
		if (!(a52m.windows & (1u << i))) {
			a52m.windows |= 1u << i;
			lck_mtx_unlock(a52m.lock);
			*base = (uint64_t)(i + 1u) << 32;
			*size = 1ull << 32;
			return 0;
		}
	}
	lck_mtx_unlock(a52m.lock);
	return ENOSPC;
}

int
a52q_v2_window(uint64_t *base, uint64_t *size)
{
	a52q_kp(10, 1);
	int r = a52k_a52q_v2_window(base, size);
	a52q_kp(10, 0);
	return r;
}

void
a52q_v2_window_free(uint64_t base)
{
	uint64_t i = (base >> 32) - 1u;
	if (!a52m.lock || i >= A52M_WINDOWS) {
		return;
	}
	lck_mtx_lock(a52m.lock);
	a52m.windows &= ~(1u << i);
	lck_mtx_unlock(a52m.lock);
}

static bool
a52k_a52q_v2_map(uint64_t iova, const uint64_t *pages, uint32_t n, bool read_only)
{
	bool ok = a52m.ready;
	if (!ok) {
		return false;
	}
	lck_mtx_lock(a52m.lock);
	for (uint32_t i = 0; ok && i < n; ++i) {
		ok = a52m_map_page(iova + 4096ull * i, pages[i], read_only);
	}
	ok = a52m_tlb() && ok;
	lck_mtx_unlock(a52m.lock);
	return ok;
}

bool
a52q_v2_map(uint64_t iova, const uint64_t *pages, uint32_t n, bool read_only)
{
	a52q_kp(8, 1);
	bool r = a52k_a52q_v2_map(iova, pages, n, read_only);
	a52q_kp(8, 0);
	return r;
}

static void
a52k_a52q_v2_unmap(uint64_t iova, uint64_t bytes)
{
	if (!a52m.ready) {
		return;
	}
	lck_mtx_lock(a52m.lock);
	for (uint64_t o = 0; o < bytes; o += 0x1000u) {
		uint64_t va = iova + o;
		if (va < (1ull << 32) || (va >> 39)) {
			continue;
		}
		a52m_unmap_page(va);
	}
	if (a52m_tlb()) {
		a52m_reclaim();
	}
	lck_mtx_unlock(a52m.lock);
}

void
a52q_v2_unmap(uint64_t iova, uint64_t bytes)
{
	a52q_kp(9, 1);
	a52k_a52q_v2_unmap(iova, bytes);
	a52q_kp(9, 0);
}

/* Up to 16 IBs as one submission (Linux a6xx_submit: CP_INDIRECT_BUFFER_PFE
 * per IB, then CACHE_FLUSH_TS with the fence). 0: not taken (*busy: the ring
 * stayed full for 2 s). */
static uint32_t
a52k_a52q_v2_submit(const uint64_t *iova, const uint32_t *dwords, uint32_t n, bool *busy)
{
	uint32_t q[4u * 16u + 5u], k = 0, seq;
	*busy = false;
	if (n == 0 || n > 16u) {
		return 0;
	}
	for (uint32_t i = 0; i < n; ++i) {
		q[k++] = a52g_pkt7(A52G_CP_INDIRECT_BUFFER, 3u);
		q[k++] = (uint32_t)iova[i];
		q[k++] = (uint32_t)(iova[i] >> 32);
		q[k++] = dwords[i] & 0xfffffu;
	}
	lck_mtx_lock(a52m.lock);
	if (!a52m.ready || a52m.hung) {
		lck_mtx_unlock(a52m.lock);
		return 0;
	}
	seq = a52m.seq + 1u ? a52m.seq + 1u : 1u;
	q[k++] = a52g_pkt7(A52G_CP_EVENT_WRITE, 4u);
	q[k++] = A52G_CACHE_FLUSH_TS;
	q[k++] = GVA_GPU + POOL_SCRATCH + SCRATCH_V2_TS;
	q[k++] = 0;
	q[k++] = seq;
	uint32_t done = a52g_pr(POOL_SCRATCH + SCRATCH_V2_TS);
	if (a52g_ring_put(q, k)) {
		if (done == a52m.seq) {         /* was idle: the 5 s start now */
			a52m.seen = done;
			a52m.seen_at = mach_absolute_time();
		}
		a52m.seq = seq;
	} else {
		seq = 0;
		*busy = true;
	}
	lck_mtx_unlock(a52m.lock);
	return seq;
}

uint32_t
a52q_v2_submit(const uint64_t *iova, const uint32_t *dwords, uint32_t n, bool *busy)
{
	a52q_kp(7, 1);
	uint32_t r = a52k_a52q_v2_submit(iova, dwords, n, busy);
	a52q_kp(7, 0);
	return r;
}

/* Work is queued and no client fence has passed for 5 s. */
static bool
a52m_stalled(void)
{
	uint64_t now = mach_absolute_time(), ns = 0;
	lck_mtx_lock(a52m.lock);
	uint32_t done = a52g_pr(POOL_SCRATCH + SCRATCH_V2_TS);
	if (done != a52m.seen || done == a52m.seq) {
		a52m.seen = done;
		a52m.seen_at = now;
	}
	absolutetime_to_nanoseconds(now - a52m.seen_at, &ns);
	bool stalled = a52m.ready && !a52m.hung && now > a52m.seen_at && ns >= A52M_WAIT_CAP_NS;
	lck_mtx_unlock(a52m.lock);
	return stalled;
}

/* V89r30: restart the GPU core while the GMU keeps it powered (OOB_GPU has been
 * held since phase 3): halt the bus (Linux a6xx_bus_clear_pending_transactions),
 * reset (a6xx_gpu_sw_reset, 100 us), then the phase 6 register values, ring, SQE
 * start, ME_INIT and leaving secure mode. The page tables and client buffers are
 * not touched. Gate: both packets consumed, secure mode off, a fence written by
 * the GPU. With a52m.lock held. */
static bool
a52g_recover(void)
{
	if (!a52g_gx_state("recover")) {
		return false;
	}
	a52g_gpu_wr(A6XX_CP_SQE_CNTL, 0);
	a52g_gpu_wr(A6XX_GBIF_HALT, 1u);
	bool client = a52g_wait(a52g.gpu, A6XX_GBIF_HALT_ACK * 4u, 1u, 1u, 10000);
	a52g_gpu_wr(A6XX_GBIF_HALT, 2u);
	bool arb = a52g_wait(a52g.gpu, A6XX_GBIF_HALT_ACK * 4u, 2u, 2u, 10000);
	a52g_gpu_wr(A6XX_GBIF_HALT, 0);
	a52g_gpu_wr(A6XX_RBBM_SW_RESET_CMD, 1u);
	(void)a52g_rd(a52g.gpu, A6XX_RBBM_SW_RESET_CMD * 4u);
	delay(200);
	a52g_gpu_wr(A6XX_RBBM_SW_RESET_CMD, 0);
	(void)a52g_rd(a52g.gpu, A6XX_RBBM_SW_RESET_CMD * 4u);
	delay(100);
	a52g_gpu_wr(A6XX_RBBM_GBIF_HALT, 0);
	a52g_wr(a52g.smmu, SMMU_CB((uint32_t)a52g.gcb) + CB_FSR, 0xffffffffu);
	bool tlb = a52m_tlb();
	for (unsigned i = 0; i < sizeof(hw_init) / sizeof(hw_init[0]); ++i) {
		a52g_gpu_wr(hw_init[i][0], hw_init[i][1]);
	}
	for (unsigned i = 0; i < 4u * A52G_RING_DW; i += 4u) {
		a52g_pw(POOL_RING + i, 0);
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	a52g.wptr = 0;
	a52g_gpu_wr(A6XX_CP_RB_RPTR_ADDR_LO, GVA_GPU + POOL_SCRATCH);
	a52g_gpu_wr(A6XX_CP_RB_RPTR_ADDR_HI, 0);
	a52g_gpu_wr(A6XX_CP_RB_CNTL, A52G_RB_CNTL);
	a52g_gpu_wr(A6XX_CP_RB_BASE, GVA_GPU + POOL_RING);
	a52g_gpu_wr(A6XX_CP_RB_BASE_HI, 0);
	a52g_gpu_wr(A6XX_CP_RB_WPTR, 0);
	a52g_gpu_wr(A6XX_CP_SQE_INSTR_BASE_LO, GVA_GPU + POOL_SQE);
	a52g_gpu_wr(A6XX_CP_SQE_INSTR_BASE_HI, 0);
	a52g_log("A52GPU: recover: bus halt %d/%d, tlb %d, rptr %#x, trust %#x; SQE start next\n", client, arb, tlb,
	    a52g_rd(a52g.gpu, A6XX_CP_RB_RPTR * 4u), a52g_rd(a52g.gpu, A6XX_RBBM_SECVID_TRUST_CNTL * 4u));
	a52g_gpu_wr(A6XX_CP_SQE_CNTL, 1u);
	const uint32_t me_init[] = { a52g_pkt7(A52G_CP_ME_INIT, 8u), 0x2fu, 3u, 0x20000000u, 0, 0, 0, 0, 0 };
	const uint32_t secure[] = { a52g_pkt7(A52G_CP_SET_SECURE_MODE, 1u), 0 };
	if (!a52g_ring(me_init, 9u, "recover me_init") || !a52g_ring(secure, 2u, "recover secure off") ||
	    a52g_rd(a52g.gpu, A6XX_RBBM_SECVID_TRUST_CNTL * 4u) != 0) {
		return false;
	}
	uint32_t seq = a52m.seq + 1u ? a52m.seq + 1u : 1u;
	const uint32_t fence[] = { a52g_pkt7(A52G_CP_EVENT_WRITE, 4u), A52G_CACHE_FLUSH_TS,
		GVA_GPU + POOL_SCRATCH + SCRATCH_V2_TS, 0, seq };
	if (!a52g_ring(fence, 5u, "recover fence") || !a52g_scratch_poll(SCRATCH_V2_TS, seq, "recover fence")) {
		return false;
	}
	a52m.seq = a52m.seen = seq;             /* every earlier fence counts as passed: that work is dropped */
	a52m.seen_at = mach_absolute_time();
	a52g_pw(POOL_SCRATCH + SCRATCH_PRESENT_TS, a52p.seq);
	a52g_pw(POOL_SCRATCH + SCRATCH_FRAME_TS, a52f.seq);
	__asm__ volatile ("dsb sy" ::: "memory");
	return true;
}

/* No fence has passed for 5 s: log the CP and SMMU state, then restart the GPU
 * core. The queued work is dropped (a wrong frame) and the clients carry on. If
 * that fails, or after A52M_RECOVERIES times, refuse further work: clients see
 * the device lost, present turns itself off and the CPU push takes over. */
static void
a52m_hang(uint32_t fence)
{
	extern void proc_selfname(char *buf, int size);
	char name[32] = "";
	if (!a52m_stalled()) {
		return;                         /* another waiter already dealt with it */
	}
	proc_selfname(name, sizeof(name));
	lck_mtx_lock(a52m.lock);
	if (a52m.hung || a52g_pr(POOL_SCRATCH + SCRATCH_V2_TS) != a52m.seen || a52m.seen == a52m.seq) {
		lck_mtx_unlock(a52m.lock);
		return;
	}
	a52m.hung = true;
	a52g_log("A52GPU: v2 fence %u not reached (done %u, issued %u, seen by %s): rptr %#x wptr %#x rbbm_status %#x hw_fault %#x "
	    "protect_status %#x cp_status_1 %#x\n", fence,
	    a52g_pr(POOL_SCRATCH + SCRATCH_V2_TS), a52m.seq, name, a52g_rd(a52g.gpu, A6XX_CP_RB_RPTR * 4u), a52g.wptr,
	    a52g_rd(a52g.gpu, A6XX_RBBM_STATUS * 4u), a52g_rd(a52g.gpu, A6XX_CP_HW_FAULT * 4u),
	    a52g_rd(a52g.gpu, A6XX_CP_PROTECT_STATUS * 4u), a52g_rd(a52g.gpu, A6XX_CP_STATUS_1 * 4u));
	a52g_gpu_fault_log("v2-hang");
	bool back = a52m.recovered < A52M_RECOVERIES && a52g_recover();
	if (back) {
		++a52m.recovered;
		a52m.hung = false;
	} else {
		++a52m.faults;
	}
	a52g_log("A52GPU: recovery %s (%u so far)\n", back ? "WORKED: the GPU runs again" : "FAILED: GPU work refused from now",
	    a52m.recovered);
	lck_mtx_unlock(a52m.lock);
}

/* 0 once the fence has passed, else ETIMEDOUT. timeout 0 looks once. Waits last at
 * most 30 s, and only while fences keep passing: 5 s without one is a hang. */
int
a52q_v2_wait(uint32_t fence, uint64_t timeout_ns)
{
	uint64_t start = mach_absolute_time(), ns = 0;
	uint64_t limit = timeout_ns > A52M_WAIT_MAX_NS ? A52M_WAIT_MAX_NS : timeout_ns;
	for (unsigned i = 0;; ++i) {
		if ((int32_t)(a52g_pr(POOL_SCRATCH + SCRATCH_V2_TS) - fence) >= 0) {
			return 0;
		}
		absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
		bool last = ns >= limit || a52m.hung;
		if (timeout_ns != 0 && (last || (i & 255u) == 255u) && a52m_stalled()) {
			a52m_hang(fence);
			continue;
		}
		if (last) {
			break;
		}
		if (i < 200u) {
			delay(10);
		} else {
			a52g_sleep(1);
		}
	}
	return ETIMEDOUT;
}

uint32_t
a52q_v2_faults(void)
{
	return a52m.faults;
}

/* CP_ALWAYS_ON_COUNTER (19.2 MHz): hi, lo, hi again. */
uint64_t
a52q_v2_timestamp(void)
{
	if (!a52m.ready) {
		return 0;
	}
	uint32_t hi = a52g_rd(a52g.gpu, A6XX_CP_ALWAYS_ON_COUNTER_HI * 4u);
	uint32_t lo = a52g_rd(a52g.gpu, A6XX_CP_ALWAYS_ON_COUNTER_LO * 4u);
	uint32_t hi2 = a52g_rd(a52g.gpu, A6XX_CP_ALWAYS_ON_COUNTER_HI * 4u);
	if (hi2 != hi) {
		lo = a52g_rd(a52g.gpu, A6XX_CP_ALWAYS_ON_COUNTER_LO * 4u);
	}
	return ((uint64_t)hi2 << 32) | lo;
}

/* a52qgpuperf=N (default 1 = 180 MHz, unchanged): GPU level for running clients,
 * 2 267, 3 355, 4 430, 5 565 MHz, and at most that here (nominal voltage). 6 (650)
 * and 7 (750, this phone's own maximum: kgsl speed bin 5) are only reached by
 * a52g_heat_thread, which reads the temperature. Same DCVS request as step 11, sent after every
 * earlier gate passed at 180 MHz; without an ACK the GMU keeps its level. */
#define A52G_PERF_CAP 5u
static void
a52g_perf_raise(void)
{
	unsigned perf = A52G_DEFAULT_PERF;
	(void)PE_parse_boot_argn("a52qgpuperf", &perf, sizeof(perf));
	if (perf <= A52G_DEFAULT_PERF) {
		return;
	}
	if (perf > A52G_PERF_CAP) {
		perf = A52G_PERF_CAP;
	}
	a52g_gmu_wr(GMU_DCVS_ACK_OPTION, 0);
	a52g_gmu_wr(GMU_DCVS_PERF_SETTING, (perf & 0xffu) | (3u << 28));
	a52g_gmu_wr(GMU_DCVS_BW_SETTING, 0);
	bool ok = a52g_oob(OOB_DCVS, "dcvs-perf");
	a52g_log("A52GPU: perf level %u %s return %#x\n", perf, ok ? "ACKED" : "TIMEOUT", a52g_gmu_rd(GMU_DCVS_RETURN));
	a52g_oob_clear(OOB_DCVS);
	(void)a52g_gx_state("after-perf");
}

/* V89r33: GPU level by temperature. tsens0 (live.dtb: tsens@c222000, TM 0xc263000,
 * qcom,tsens24xx), sensors 13 and 14 = gpuss-0/1; Linux tsens2xxx.c: TM + 0xa0 + 4n,
 * bit 21 valid, bits 11:0 signed 0.1 degC. Read only. Stock Android throttles the GPU
 * at 95 degC; this steps down from 80. */
#define A52G_TSENS_PA   0x0c263000u
#define A52G_HEAT_TOP   7u
static vm_offset_t a52g_tsens;

/* The hotter GPU sensor in 0.1 degC; -1 if either reading is not usable. */
static int
a52g_heat(uint32_t s0, uint32_t s1)
{
	int hot = -1;
	const uint32_t s[2] = { s0, s1 };
	for (unsigned i = 0; i < 2u; ++i) {
		int t = (int)(s[i] & 0xfffu);
		if (!(s[i] & (1u << 21)) || t < 50 || t > 1300) {
			return -1;              /* also negative values: not a running phone */
		}
		hot = t > hot ? t : hot;
	}
	return hot;
}

/* The level for the next second. No reading: never above 565 MHz. */
static unsigned
a52g_heat_level(unsigned level, unsigned top, int heat)
{
	if (heat < 0) {
		return level > A52G_PERF_CAP ? A52G_PERF_CAP : level;
	}
	if (heat >= 950) {
		return 1u;
	}
	if (heat >= 880) {
		return level > 3u ? 3u : level;
	}
	if (heat >= 800) {
		return level > 3u ? level - 1u : level;
	}
	return heat < 720 && level < top ? level + 1u : level;
}

/* V89r34: what the GPU really does, for 30 s reports. The clock: CP performance counter 0
 * counts core clock cycles (its reset selection; at the boot level it advances 180.2 million
 * per second) against the 19.2 MHz always-on counter. Busy: samples of RBBM_STATUS, where only
 * bit 0 (CP AHB, our own read) set means idle, as Linux a6xx_idle checks. All read only. */
extern unsigned int vm_page_free_count, vm_page_wire_count;     /* osfmk/vm/vm_page.h, not exported to bsd */
struct a52g_meter { uint32_t cyc; uint64_t ticks; uint32_t n, busy, missed, secs, lo, hi, sum, peak, sec_n, sec_busy; };

/* Core clock in MHz from cycles (32 bits, wraps after 5 s at 750 MHz) and 19.2 MHz ticks. */
static uint32_t
a52g_clock_mhz(uint32_t cycles, uint64_t ticks)
{
	return ticks ? (uint32_t)(((uint64_t)cycles * 192u / ticks + 5u) / 10u) : 0;
}

static void
a52g_meter_second(struct a52g_meter *m, uint32_t cyc, uint64_t ticks)
{
	uint64_t dt = ticks - m->ticks;
	if (m->ticks && ticks > m->ticks && dt < 4u * 19200000u) {
		uint32_t mhz = a52g_clock_mhz(cyc - m->cyc, dt), busy = m->sec_n ? m->sec_busy * 100u / m->sec_n : 0;
		m->lo = !m->secs || mhz < m->lo ? mhz : m->lo;
		m->hi = mhz > m->hi ? mhz : m->hi;
		m->peak = busy > m->peak ? busy : m->peak;
		m->sum += mhz;
		++m->secs;
	}
	m->cyc = cyc;
	m->ticks = ticks;
	m->n += m->sec_n;
	m->busy += m->sec_busy;
	m->sec_n = m->sec_busy = 0;
}

/* About one second of samples, 20 ms apart. Skips a sample while the lock is taken
 * (submission or recovery): those are counted, not guessed. */
static void
a52g_meter_run(struct a52g_meter *m)
{
	for (unsigned i = 0; i < 50u; ++i) {
		a52g_sleep(20);
		if (!lck_mtx_try_lock(a52m.lock)) {
			++m->missed;
			continue;
		}
		if (a52m.ready && !a52m.hung) {
			++m->sec_n;
			m->sec_busy += (a52g_rd(a52g.gpu, A6XX_RBBM_STATUS * 4u) & ~1u) != 0;
			if (i == 49u) {         /* missed: the next second covers both */
				uint32_t cyc = a52g_rd(a52g.gpu, A6XX_RBBM_PERFCTR_CP_0_LO * 4u);
				a52g_meter_second(m, cyc, a52g_gx_always_on());
			}
		}
		lck_mtx_unlock(a52m.lock);
	}
}

static bool
a52g_perf_request(unsigned level)
{
	uint32_t check = 1u << (OOB_DCVS + 24u);
	lck_mtx_lock(a52m.lock);                /* not during a recovery */
	bool ok = false;
	if (a52m.ready && !a52m.hung) {
		a52g_gmu_wr(GMU_DCVS_ACK_OPTION, 0);
		a52g_gmu_wr(GMU_DCVS_PERF_SETTING, (level & 0xffu) | (3u << 28));
		a52g_gmu_wr(GMU_DCVS_BW_SETTING, 0);    /* sweet_rpmh_bcm_max votes the bandwidth */
		a52g_gmu_wr(GMU_H2G_INTR_SET, 1u << (OOB_DCVS + 16u));
		ok = a52g_gmu_poll(GMU_G2H_INTR_INFO, check, check, 100);
		a52g_gmu_wr(GMU_G2H_INTR_CLR, check);
		ok = ok && a52g_gmu_rd(GMU_DCVS_RETURN) == 0;
		a52g_oob_clear(OOB_DCVS);
	}
	lck_mtx_unlock(a52m.lock);
	return ok;
}

extern void a52q_ui_refresh_tune(void);

static void
a52g_heat_thread(void *arg, wait_result_t result)
{
#pragma unused(arg, result)
	unsigned top = A52G_DEFAULT_PERF, level, refused = 0, logged = 0;
	(void)PE_parse_boot_argn("a52qgpuperf", &top, sizeof(top));
	top = top > A52G_HEAT_TOP ? A52G_HEAT_TOP : top < 1u ? 1u : top;
	level = top > A52G_PERF_CAP ? A52G_PERF_CAP : top;
	struct a52g_meter m = { 0 };
	for (unsigned s = 0;; ++s) {
		a52g_meter_run(&m);             /* about 1 s */
		if (s == 5u) {
			a52q_ui_refresh_tune();
		}
		uint32_t s0 = 0, s1 = 0;
		int heat = -1;
		for (unsigned k = 0; k < 3u && heat < 0; ++k) { /* the valid bit is clear during an update; Linux reads up to 3 times too */
			if (k) {
				a52g_sleep(2);
			}
			s0 = a52g_rd(a52g_tsens, 0xa0u + 4u * 13u);
			s1 = a52g_rd(a52g_tsens, 0xa0u + 4u * 14u);
			heat = a52g_heat(s0, s1);
		}
		unsigned next = a52g_heat_level(level, top, heat);
		if (next != level) {
			bool ok = a52g_perf_request(next);
			if (logged < 100u) {
				++logged;
				a52g_log("A52GPU: heat %d (0.1 degC): level %u -> %u %s\n", heat, level, next, ok ? "ok" : "REFUSED");
			}
			refused = ok ? 0 : refused + 1u;
			level = ok ? next : level;
			if (refused >= 5u && heat >= 950) {
				lck_mtx_lock(a52m.lock);        /* hot and the GMU does not slow down: no more GPU work */
				if (!a52m.hung) {
					a52m.hung = true;
					a52g_log("A52GPU: heat %d and 5 refused requests: GPU work stopped\n", heat);
				}
				lck_mtx_unlock(a52m.lock);
			}
		}
		if (s % 30u == 0) {
			a52g_log("A52GPU: heat %d (0.1 degC, raw %#x %#x) level %u\n", heat, s0, s1, level);
			a52g_log("A52GPU: measured clock %u/%u/%u MHz (min/avg/max of %u s) busy %u%% avg %u%% peak (%u samples, %u missed) free %u wired %u pages\n",
			    m.lo, m.secs ? m.sum / m.secs : 0, m.hi, m.secs, m.n ? m.busy * 100u / m.n : 0, m.peak, m.n, m.missed,
			    vm_page_free_count, vm_page_wire_count);
			m.n = m.busy = m.missed = m.secs = m.lo = m.hi = m.sum = m.peak = 0;
		}
	}
}

static void
a52g_heat_start(void)
{
	thread_t thread;
	a52g_tsens = ml_io_map_unmappable(A52G_TSENS_PA, 0x200u, VM_WIMG_IO);
	if (!a52g_tsens || kernel_thread_start(a52g_heat_thread, NULL, &thread) != KERN_SUCCESS) {
		a52g_log("A52GPU: heat control not started; the GPU stays at 565 MHz or less\n");
		return;
	}
	thread_deallocate(thread);
}

/* Phase 10 (level 13): right after phase 9, same OOB_GPU hold. Step 23: the
 * table pool, then a self test through the client path: an IB (CP_MEM_WRITE
 * of a marker + CP_WAIT_MEM_WRITES) mapped read-only at 4 GiB, its target at
 * 4 GiB + 4 KiB, a52q_v2_submit and a52q_v2_wait. Gate: fence passed, marker
 * seen, GPU bank clean. Then the accelerator service (sweetmtl) is published. */
static bool
a52g_phase10(void)
{
	a52g.fast = false;
	a52g_log("A52GPU: step 23 next: NativeAdreno core: table pool, 39-bit map at %#llx, IB submit with a fence\n",
	    (unsigned long long)GVA_V2_TEST);
	a52g_sleep(31000);
	a52q_kt_start();
	a52q_km(110, 0, 0);
	a52g_log("A52GPU: v2 awake, GX state next\n");
	a52g_perf_raise();
	if (!a52g_gx_state("before-v2")) {
		return false;
	}
	if (!a52m.tpool_len) {
		a52g_log("A52GPU: v2 table pool missing (allocated early with the GMU pool)\n");
		return false;
	}
	a52g_log("A52GPU: v2 table pool pa %#llx, %u tables; gpu bank tcr %#x\n", (unsigned long long)a52m.tpool_pa[0],
	    a52m.tpool_len >> 12, a52g_rd(a52g.smmu, SMMU_CB((uint32_t)a52g.gcb) + CB_TCR));

	uint64_t dst = GVA_V2_TEST + 0x1000u;
	const uint32_t ib[] = { a52g_pkt7(A52G_CP_MEM_WRITE, 3u), (uint32_t)dst, (uint32_t)(dst >> 32), A52G_FENCE_MARK ^ 0x10u,
		a52g_pkt7(A52G_CP_WAIT_MEM_WRITES, 0) };
	for (uint32_t i = 0; i < 0x1000u; i += 4u) {
		a52g_pw(POOL_V2_IB + i, i < sizeof(ib) ? ib[i / 4u] : 0);
		a52g_pw(POOL_V2_DST + i, A52G_POISON);
	}
	a52g_pw(POOL_SCRATCH + SCRATCH_V2_TS, 0);
	__asm__ volatile ("dsb sy" ::: "memory");
	a52m.ready = true;
	uint64_t base = 0, size = 0;
	uint64_t pages[2] = { a52g.pool_pa + POOL_V2_IB, a52g.pool_pa + POOL_V2_DST };
	bool win = a52q_v2_window(&base, &size) == 0 && base == GVA_V2_TEST;
	bool mapped = win && a52q_v2_map(GVA_V2_TEST, &pages[0], 1u, true) && a52q_v2_map(dst, &pages[1], 1u, false);
	bool busy = false;
	uint32_t dws = (uint32_t)(sizeof(ib) / 4u);
	a52g_log("A52GPU: v2 window %s, map %s, tables %u used; IB submit next\n", win ? "ok" : "FAILED",
	    mapped ? "ok" : "FAILED", a52m.tnext >> 12);
	a52q_km(110, 1, mapped);
	uint32_t fence = mapped ? a52q_v2_submit(&base, &dws, 1u, &busy) : 0;
	int waited = fence ? a52q_v2_wait(fence, 100ull * NSEC_PER_MSEC) : -1;
	a52q_km(110, 2, (uint32_t)waited);
	uint32_t got = a52g_pr(POOL_V2_DST);
	a52g_log("A52GPU: v2 self test: window %#llx+%#llx map %s fence %u wait %d (done %u) marker %#x want %#x %s; tables %u used\n",
	    (unsigned long long)base, (unsigned long long)size, mapped ? "ok" : "FAILED", fence, waited,
	    a52g_pr(POOL_SCRATCH + SCRATCH_V2_TS), got, A52G_FENCE_MARK ^ 0x10u,
	    got == (A52G_FENCE_MARK ^ 0x10u) ? "SEEN" : "NOT SEEN", a52m.tnext >> 12);
	a52g_gpu_fault_log("after-v2");
	uint32_t fsr = a52g_rd(a52g.smmu, SMMU_CB((uint32_t)a52g.gcb) + CB_FSR), gfsr = a52g_rd(a52g.smmu, 0x48);
	bool clean = (fsr & 0xc00001feu) == 0 && gfsr == 0;
	if (mapped) {
		a52q_v2_unmap(GVA_V2_TEST, 0x2000u);
	}
	if (win) {
		a52q_v2_window_free(base);
	}
	bool gate = fence && waited == 0 && got == (A52G_FENCE_MARK ^ 0x10u) && clean && !a52m.hung;
	if (!gate) {
		a52m.ready = false;
		a52g_gx_regs("v2-failed");
		return false;
	}
	int published = a52q_accel_start();
	a52g_heat_start();
	a52q_km(110, 9, (uint32_t)published);
	a52g_log("A52GPU: v2 accelerator %s\n", published > 0 ? "published (sweetmtl)" :
	    published == 0 ? "not published (sweetmtl=0)" : "FAILED to publish");
	return true;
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
				if (zap && a52g.level >= 9) {
					bool cp = a52g_phase6();
					a52g_log("A52GPU: PHASE 6 %s\n", cp ?
					    "GATE MET: CP runs the SQE microcode, ME_INIT consumed, secure mode off" : "stopped before the gate");
					if (cp && a52g.level >= 10) {
						bool fence = a52g_phase7();
						a52g_log("A52GPU: PHASE 7 %s\n", fence ?
						    "GATE MET: GPU wrote memory (CP_MEM_WRITE) and a CACHE_FLUSH_TS fence the CPU reads back" :
						    "stopped before the gate");
						if (fence && a52g.level >= 11) {
							bool blit = a52g_phase8();
							a52g_log("A52GPU: PHASE 8 %s\n", blit ?
							    "GATE MET: GPU 2D engine filled and copied a 64x64 buffer, every pixel verified" :
							    "stopped before the gate");
							if (blit && a52g.level >= 12) {
								bool present = a52g_phase9();
								a52g_log("A52GPU: PHASE 9 %s\n", present ?
								    "SETUP MET: byte-range copy verified, shadow and panel mapped; GPU presents frames" :
								    "stopped before the gate (CPU push stays)");
							}
							if (blit && a52g.level >= 13) {
								bool v2 = a52g_phase10();
								a52g_log("A52GPU: PHASE 10 %s\n", v2 ?
								    "GATE MET: IB above 4 GiB ran through the client path, fence and marker seen" :
								    "stopped before the gate");
							}
						}
					}
				}
			}
		}
		if (a52p.state == 1 || a52m.ready) {
			a52g_log("A52GPU: OOB_GPU stays held: the GPU presents frames (%d) / serves clients (%d)\n", a52p.state == 1,
			    a52m.ready);
		} else {
			a52g_oob_clear(OOB_GPU);
			a52g_sleep(2000);
			(void)a52g_gx_state("after-oob-gpu-clear");
		}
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
	a52g.gsmr = a52g.gcb = -1;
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
	unsigned delay_s = a52g.quick ? 0 : 60;
	(void)PE_parse_boot_argn("a52qgpudelay", &delay_s, sizeof(delay_s));
	a52g_log("A52GPU: phase 1 probe level %u starts in %u s\n", a52g.level, delay_s);
	a52g_sleep(delay_s * 1000u);
	/* As in every trial so far, the DDR/LLCC vote comes first (15 s at most). */
	for (unsigned i = 0; a52g.quick && i < 150u && !a52q_boot_ddr_done(); ++i) {
		a52g_sleep(100);
	}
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
	a52q_boot_gpu_done(a52m.ready);	/* also after a failure: iOS then starts with CPU drawing */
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
	a52g.level = level > 13 ? 13 : level;
	a52g.fast = a52g.level >= 12;
	a52g.quick = a52g.level >= 13 && a52q_boot_fast();
	a52m.grp = lck_grp_alloc_init("a52qgpu", LCK_GRP_ATTR_NULL);
	a52m.lock = a52m.grp ? lck_mtx_alloc_init(a52m.grp, LCK_ATTR_NULL) : NULL;
	if (!a52m.lock) {
		printf("A52GPU: lock allocation failed\n");
		return -1;
	}
	if (kernel_thread_start(a52g_thread, NULL, &thread) != KERN_SUCCESS) {
		printf("A52GPU: thread start failed\n");
		return -1;
	}
	thread_deallocate(thread);
	return 1;
}

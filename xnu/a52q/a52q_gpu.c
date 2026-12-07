/*
 * A52 GPU phase 1 (docs/A52Q-GPU.md): Adreno 618 clock/CX power probe.
 * Included at the end of sweet_rpmh.c on A52 only. Does nothing unless the
 * boot-arg a52qgpu=N (1..4) is set; levels are cumulative:
 *   1  read-only snapshot of the GCC GPU branch clocks; GPUCC registers are
 *      read only if gcc_gpu_cfg_ahb_clk is already running (else stop).
 *   2  enable gcc_gpu_cfg_ahb_clk if needed, then the GPUCC snapshot.
 *   3  CX GDSC on, GMU RCG on CXO, GPUCC ahb/cxo/cx_gmu branches, then the
 *      GPU memory path (DDR AXI, MEMNOC) in the Linux GMU order; snapshot
 *      again. SNOC DVM is never enabled (Linux does not use it for the GPU).
 *   4  read-only GPU SMMU (0x05040000) identification and stream-match /
 *      context-bank occupancy (which banks the hypervisor or bootloader use).
 * Nothing executes on the GPU; GX power, GMU firmware, zap and SQE are later
 * phases. Offsets: LineageOS android_kernel_samsung_sm7125 f6bbda4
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

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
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

static struct {
	vm_offset_t gcc, gpucc, smmu;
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
	a52g_log("A52GPU: phase 1 probe level %u done\n", a52g.level);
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
	a52g.level = level > 4 ? 4 : level;
	if (kernel_thread_start(a52g_thread, NULL, &thread) != KERN_SUCCESS) {
		printf("A52GPU: thread start failed\n");
		return -1;
	}
	thread_deallocate(thread);
	return 1;
}

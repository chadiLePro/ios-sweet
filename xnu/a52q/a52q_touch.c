/*
 * A52Q touch: STM FTS5CU56A on QUPv3 wrapper1 SE1 (0x00a84000) I2C, addr 0x49.
 * Included from bsd/dev/sweet_touch.c on A52 only. GENI FIFO I2C transport,
 * GCC clocks and TLMM pin programming are the Redmi sweet_touch.c sequence:
 * the same SE, pins (gpio6/7 qup11, IRQ gpio9) and TLMM NORTH tile
 * (0x03900000). Differences, from LineageOS android_kernel_samsung_sm7125
 * (drivers/clk/qcom/gcc-atoll.c, drivers/pinctrl/qcom/pinctrl-atoll.c,
 * drivers/input/touchscreen/stm/fts5cu56a/fts_ts.[ch]) and the A52 live DT:
 *   - GCC wrapper1 branch vote register is 0x52008 on atoll (bits 18..21,
 *     23 as on the Redmi); RCG 0x18148 and halt registers are unchanged.
 *   - No reset or board-enable GPIO. Rails: avdd PM6150L L7C (3.0 V,
 *     regulator-boot-on) then dvdd PM6150 L10A (1.8 V), voted via RPMh.
 *   - FTS protocol: 0x22 chip ID (5 bytes, ID 48 36 at [2],[3]),
 *     FA 20 00 00 24 81 system reset, 0x60 read one 16-byte event,
 *     30 61 00 touch types, 0x62 clear events, A0 00 01 scan mode.
 *     Coordinate event: byte0 eid:2 tid:4 tchsta:2 (LSB first),
 *     x = b1<<4 | b3>>4, y = b2<<4 | (b3 & 15), byte7 left events.
 * Raw coordinates are on a 4096x4096 grid (DT stm,max_coords 4095 4095);
 * boot-arg a52qtouchgrid=0 treats them as panel pixels instead.
 * No firmware update, calibration or flash writes.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
/* Mach MIG declaration is not included by BSD's exported thread.h. */
extern kern_return_t thread_terminate(thread_t);
extern int sweet_rpmh_vreg_enable(const char *res, unsigned mv);
extern void sweet_hid_touch(int finger, int down, int x, int y);
void a52q_touch_init(void);
size_t a52q_touch_log_pending(const char **start);
void a52q_touch_log_consumed(size_t n);
static void a52t_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static uint32_t a52t_rd(vm_offset_t base, uint32_t off);
static void a52t_wr(vm_offset_t base, uint32_t off, uint32_t val);
static void a52t_wait(unsigned ms);
static void a52t_spin(unsigned us);
static bool a52t_wait_clear(vm_offset_t base, uint32_t off, uint32_t mask);
static void a52t_gpio(unsigned pin, unsigned mux, unsigned pull, unsigned drive);
static bool a52t_clocks(void);
static void a52t_abort(void);
static int a52t_msg(const uint8_t *tx, unsigned nt, uint8_t *rx, unsigned nr, bool stretch);
static int a52t_write(const uint8_t *tx, unsigned nt);
static void a52t_bb_line(unsigned pin, bool release);
static bool a52t_bb_in(unsigned pin);
static bool a52t_bb_scl_high(void);
static void a52t_bb_start(void);
static void a52t_bb_stop(void);
static int a52t_bb_byte_out(uint8_t b);
static uint8_t a52t_bb_byte_in(bool ack);
static int a52t_bb_xfer(const uint8_t *tx, unsigned nt, uint8_t *rx, unsigned nr);
static void a52t_bb_setup(void);
static int a52t_read(uint8_t cmd, uint8_t *buf, unsigned len);
static void a52t_report(uint32_t mask);
static int a52t_poll(void);
static bool a52t_se_init(void);
static bool a52t_fts_init(void);
static void a52t_thread(void *arg, wait_result_t result);
static unsigned a52t_uptime_s(void);
static void a52t_health(unsigned now);

#define A52T_SE_PA       0x00a84000u
#define A52T_GCC_PA      0x00100000u
#define A52T_NORTH_PA    0x03900000u /* DT TLMM 0x03400000 + NORTH 0x500000 */
#define A52T_GCC_VOTE    0x52008u    /* atoll; the Redmi (sm7150) used 0x5200c */
#define A52T_RCG         0x18148u    /* gcc_qupv3_wrap1_s1_clk_src */
#define A52T_GPIO_CFG(n) ((uint32_t)(n) * 0x1000u)
#define A52T_GPIO_IO(n)  (A52T_GPIO_CFG(n) + 4u)
#define A52T_ADDR        0x49u
#define A52T_MAX         10u
#define A52T_EVENT       16u
#define A52T_W           1080
#define A52T_H           2400
#define A52T_SDA         6u
#define A52T_SCL         7u
#define A52T_IRQ_PIN     9u
#define A52T_BB_HALF_US  2u   /* V89r31: at most 250 kHz (the bus allows 400) */
#define A52T_BB_SLOW_US  5u   /* V73..V89r30 timing; used after repeated errors */
#define A52T_TICK_DOWN   2u   /* ms between tsp_int checks, finger down */
#define A52T_TICK_IDLE   5u   /* ms between tsp_int checks, no finger */
#define A52T_FORCE_NS    (200ull * NSEC_PER_MSEC)
#define A52T_REPORT_NS   (6ull * NSEC_PER_MSEC) /* moves reach iOS at least this often */
#define A52T_BB_OE       (1u << 9)

#define SE_STATUS       0x040u
#define SE_MCLK         0x048u
#define SE_FW           0x068u
#define SE_CLK_SEL      0x07cu
#define SE_DMA          0x258u
#define SE_TX_LEN       0x26cu
#define SE_RX_LEN       0x270u
#define SE_SCL          0x278u
#define SE_CMD          0x600u
#define SE_CTRL         0x604u
#define SE_IRQ          0x610u
#define SE_IRQ_EN       0x614u
#define SE_IRQ_CLR      0x618u
#define SE_TX           0x700u
#define SE_RX           0x780u
#define SE_TX_COUNT     0x800u
#define SE_RX_COUNT     0x804u
#define SE_HW_TX        0xe24u
#define SE_HW_RX        0xe28u
#define SE_TX_WM        0x80cu
#define SE_RX_WM_IRQ    (1u << 26)
#define SE_RX_LAST      (1u << 27)
#define SE_TX_WM_IRQ    (1u << 30)
#define SE_DONE         (1u << 0)
#define SE_NACK         (1u << 10)
/* Redmi patch 0063 (proven on hardware there): errors and packing. */
#define SE_ERRORS       (0x3eu | (1u << 9) | (1u << 10) | (1u << 12) | \
                         (1u << 13) | (3u << 24) | (3u << 28))
#define SE_EVENTS       (SE_DONE | SE_ERRORS | SE_RX_WM_IRQ | SE_RX_LAST | SE_TX_WM_IRQ)
/* geni_se_config_packing(8, 4, true, true, true): start bits 7/15/23/31,
 * MSB-to-LSB, length 8, STOP only on vector 3. FIFO bytes remain LSB first. */
#define SE_PACK0        0x0007f8feu
#define SE_PACK1        0x000ffefeu

static struct {
	vm_offset_t se, gcc, gpio;
	bool started, dead, bitbang;
	uint32_t bb_cfg[2]; /* cached TLMM CFG for SDA (gpio6), SCL (gpio7) */
	int grid;
	unsigned tx_words, sent, got, events, polls, read_errors;
	uint32_t irq_status, irq_last, active;
	int x[A52T_MAX], y[A52T_MAX];
	unsigned logged;
	/* V89: delivery counters and the controller health probe. */
	unsigned hid_down, hid_up, status_events, status_logged;
	unsigned probes, echoes, echo_base, reinits, beats;
	bool probe_pending;
	/* V89r21: last coordinate event per contact; stale contacts are released. */
	uint64_t seen[A52T_MAX];
	unsigned stale, full;
	/* V89r31: pin timing, and how long the FIFO reads really take. */
	unsigned half_us, rd_n, rd_max_us;
	uint64_t rd_ns;
} a52t;
/* A finger on the glass reports a coordinate event every 10-20 ms (sensor
 * noise moves it a few raw units). A contact that the driver still holds
 * after this long without one lost its release event (FIFO overflow): V89r20
 * kept one contact down for two minutes and iOS ignored new touches. */
#define A52T_STALE_NS    (300ull * NSEC_PER_MSEC)
static int a52t_sleep_chan;

/*
 * V72: the RAM console holds only the latest boot, so a reboot back into
 * iOS before TWRP loses the trial's touch log (V71). Lines also go to an
 * append-only buffer that the /var sync thread (a52q_data_proxy.c, every
 * 30 s) appends to /private/var/a52q-touch.log. One producer (this thread),
 * one consumer; the published length is the only shared state.
 */
#define A52T_LOG_BYTES (64u * 1024u)
static char a52t_logbuf[A52T_LOG_BYTES];
static size_t a52t_log_len, a52t_log_taken;

static void
a52t_log(const char *fmt, ...)
{
	char line[256];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n < 0) {
		return;
	}
	size_t len = (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1;
	printf("%s", line);
	size_t at = __atomic_load_n(&a52t_log_len, __ATOMIC_RELAXED);
	if (at + len <= A52T_LOG_BYTES) {
		memcpy(a52t_logbuf + at, line, len);
		__atomic_store_n(&a52t_log_len, at + len, __ATOMIC_RELEASE);
	}
}

size_t
a52q_touch_log_pending(const char **start)
{
	size_t len = __atomic_load_n(&a52t_log_len, __ATOMIC_ACQUIRE);
	*start = a52t_logbuf + a52t_log_taken;
	return len - a52t_log_taken;
}

void
a52q_touch_log_consumed(size_t n)
{
	a52t_log_taken += n;
}

static uint32_t
a52t_rd(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
a52t_wr(vm_offset_t base, uint32_t off, uint32_t val)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = val;
	__asm__ volatile("dsb osh" ::: "memory");
}

static void
a52t_wait(unsigned ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&a52t_sleep_chan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

/* V89r31: delay() is far too coarse for single bus edges. Trial 7 spent about
 * 9 ms per 16-byte event, some 18 us per nominal 5 us edge. Spin on the timer. */
static void
a52t_spin(unsigned us)
{
	uint64_t ticks, start = mach_absolute_time();
	nanoseconds_to_absolutetime((uint64_t)us * NSEC_PER_USEC, &ticks);
	while (mach_absolute_time() - start <= ticks) {
		;
	}
}

static bool
a52t_wait_clear(vm_offset_t base, uint32_t off, uint32_t mask)
{
	for (unsigned i = 0; i < 5000; ++i) {
		if (!(a52t_rd(base, off) & mask)) {
			return true;
		}
		delay(1);
	}
	return false;
}

/*
 * V73: on the A52 the boot firmware loads SE1 (touch I2C, 0x00a84000) in
 * GSI-only mode: GENI_IF_DISABLE_RO bit 0 (FIFO_IF_DISABLE) is set and the
 * live DT gives the bus GPI DMA channels (dmas = <&gpi 0 1 3 64 0>, ...).
 * V72 proved it: "need ABL-loaded I2C firmware and 32-bit FIFOs" with
 * proto 3 and 32-bit FIFOs, so only FIFO_IF_DISABLE failed. Rather than a
 * GPI DMA + SMMU driver, take gpio6 (SDA) / gpio7 (SCL) as plain TLMM GPIOs
 * and drive I2C in software. Open drain: OUT stays 0, OE=1 pulls the line
 * low, OE=0 releases it to the pull-ups. SCL stretching is honoured.
 */
static void
a52t_bb_line(unsigned pin, bool release)
{
	uint32_t *cfg = &a52t.bb_cfg[pin == A52T_SCL];
	uint32_t v = release ? (*cfg & ~A52T_BB_OE) : (*cfg | A52T_BB_OE);
	*cfg = v;
	a52t_wr(a52t.gpio, A52T_GPIO_CFG(pin), v);
	a52t_spin(a52t.half_us);
}

static bool
a52t_bb_in(unsigned pin)
{
	return a52t_rd(a52t.gpio, A52T_GPIO_IO(pin)) & 1u;
}

/* Release SCL and wait (up to 2 ms) for any clock stretching to end. */
static bool
a52t_bb_scl_high(void)
{
	a52t_bb_line(A52T_SCL, true);
	for (unsigned i = 0; i < 2000; ++i) {
		if (a52t_bb_in(A52T_SCL)) {
			return true;
		}
		delay(1);
	}
	return false;
}

/* START (or repeated START): SDA falls while SCL is high. */
static void
a52t_bb_start(void)
{
	a52t_bb_line(A52T_SDA, true);
	(void)a52t_bb_scl_high();
	a52t_bb_line(A52T_SDA, false);
	a52t_bb_line(A52T_SCL, false);
}

/* STOP: SDA rises while SCL is high. */
static void
a52t_bb_stop(void)
{
	a52t_bb_line(A52T_SDA, false);
	(void)a52t_bb_scl_high();
	a52t_bb_line(A52T_SDA, true);
}

/* 0 on ACK, -1 on NACK, -3 if SCL is held low. SCL low on entry and exit. */
static int
a52t_bb_byte_out(uint8_t b)
{
	for (int bit = 7; bit >= 0; --bit) {
		a52t_bb_line(A52T_SDA, (b >> bit) & 1u);
		if (!a52t_bb_scl_high()) {
			return -3;
		}
		a52t_bb_line(A52T_SCL, false);
	}
	a52t_bb_line(A52T_SDA, true);
	if (!a52t_bb_scl_high()) {
		return -3;
	}
	bool nack = a52t_bb_in(A52T_SDA);
	a52t_bb_line(A52T_SCL, false);
	return nack ? -1 : 0;
}

static uint8_t
a52t_bb_byte_in(bool ack)
{
	uint8_t b = 0;
	a52t_bb_line(A52T_SDA, true);
	for (int bit = 7; bit >= 0; --bit) {
		(void)a52t_bb_scl_high();
		b = (uint8_t)((b << 1) | (a52t_bb_in(A52T_SDA) ? 1u : 0u));
		a52t_bb_line(A52T_SCL, false);
	}
	a52t_bb_line(A52T_SDA, !ack);
	(void)a52t_bb_scl_high();
	a52t_bb_line(A52T_SCL, false);
	a52t_bb_line(A52T_SDA, true);
	return b;
}

/* Write nt bytes, then (repeated START) read nr bytes, then STOP. */
static int
a52t_bb_xfer(const uint8_t *tx, unsigned nt, uint8_t *rx, unsigned nr)
{
	int err = 0;
	a52t_bb_start();
	if (nt) {
		err = a52t_bb_byte_out((uint8_t)(A52T_ADDR << 1));
		for (unsigned i = 0; !err && i < nt; ++i) {
			err = a52t_bb_byte_out(tx[i]);
			if (err == -1) {
				err = -2; /* data NACK */
			}
		}
		if (!err && nr) {
			a52t_bb_start();
		}
	}
	if (!err && nr) {
		err = a52t_bb_byte_out((uint8_t)((A52T_ADDR << 1) | 1u));
		for (unsigned i = 0; !err && i < nr; ++i) {
			rx[i] = a52t_bb_byte_in(i + 1 < nr);
		}
	}
	a52t_bb_stop();
	if (!err) {
		a52t.sent += nt;
		a52t.got += nr;
	}
	return err;
}

/* Take gpio6/7 as GPIO (func 0), pull-up, 2 mA, OUT=0, released; recover bus. */
static void
a52t_bb_setup(void)
{
	static const unsigned pins[2] = {A52T_SDA, A52T_SCL};
	for (unsigned i = 0; i < 2; ++i) {
		uint32_t off = A52T_GPIO_CFG(pins[i]);
		a52t_wr(a52t.gpio, A52T_GPIO_IO(pins[i]), 0); /* OUT low when enabled */
		uint32_t cfg = a52t_rd(a52t.gpio, off) & ~0x3ffu;
		cfg |= 3u; /* pull-up (bus has external pull-ups too) */
		a52t.bb_cfg[i] = cfg;
		a52t_wr(a52t.gpio, off, cfg);
	}
	delay(50);
	unsigned pulses = 0;
	/* A slave left mid-byte holds SDA low: clock it out (max 9 pulses). */
	while (!a52t_bb_in(A52T_SDA) && pulses < 9) {
		a52t_bb_line(A52T_SCL, false);
		(void)a52t_bb_scl_high();
		pulses++;
	}
	a52t_bb_stop();
	a52t_log("A52Q TOUCH: bitbang I2C on gpio6/7: sda=%u scl=%u recovery-pulses=%u cfg=%#x/%#x\n",
	    a52t_bb_in(A52T_SDA), a52t_bb_in(A52T_SCL), pulses,
	    a52t_rd(a52t.gpio, A52T_GPIO_CFG(A52T_SDA)), a52t_rd(a52t.gpio, A52T_GPIO_CFG(A52T_SCL)));
}

/* Input-only pin configuration: no output GPIO exists on this board path. */
static void
a52t_gpio(unsigned pin, unsigned mux, unsigned pull, unsigned drive)
{
	uint32_t off = A52T_GPIO_CFG(pin);
	uint32_t cfg = a52t_rd(a52t.gpio, off);
	cfg &= ~0x3ffu;
	cfg |= (mux << 2) | pull | (drive << 6);
	a52t_wr(a52t.gpio, off, cfg);
}

static bool
a52t_clocks(void)
{
	/* Vote on only wrapper1 core/core2x/m-ahb/s-ahb and SE1 (gcc-atoll.c). */
	uint32_t mask = (0x0fu << 18) | (1u << 23);
	a52t_wr(a52t.gcc, A52T_GCC_VOTE, a52t_rd(a52t.gcc, A52T_GCC_VOTE) | mask);
	uint32_t dfs = a52t_rd(a52t.gcc, A52T_RCG + 0x14u);
	uint32_t cfg = a52t_rd(a52t.gcc, A52T_RCG + 4u);
	a52t_log("A52Q TOUCH: gcc vote=%#x rcg=%#x cfg=%#x dfs=%#x\n",
	    a52t_rd(a52t.gcc, A52T_GCC_VOTE), a52t_rd(a52t.gcc, A52T_RCG), cfg, dfs);
	if (dfs & 1u) {
		/* SE CLK_SEL=0 selects DFS performance level 0. Do not alter tables. */
		cfg = a52t_rd(a52t.gcc, A52T_RCG + 0x1cu);
		if ((cfg & 0x371fu) != 1u) {
			a52t_log("A52Q TOUCH: DFS level0=%#x is not XO/1; need clock integration\n", cfg);
			return false;
		}
	} else {
		/* XO parent 0, HID divider 1 => 19.2 MHz. No PLL or voltage change. */
		cfg = (cfg & ~(0x371fu | (1u << 20))) | 1u;
		a52t_wr(a52t.gcc, A52T_RCG + 4u, cfg);
		a52t_wr(a52t.gcc, A52T_RCG, a52t_rd(a52t.gcc, A52T_RCG) | 1u);
		if (!a52t_wait_clear(a52t.gcc, A52T_RCG, 1u)) {
			a52t_log("A52Q TOUCH: RCG update timeout\n");
			return false;
		}
	}
	const uint32_t branches[] = {0x18004, 0x18008, 0x1800c, 0x18010, 0x18144};
	for (unsigned i = 0; i < sizeof(branches) / sizeof(branches[0]); ++i) {
		/*
		 * V70 hardware: wrap_1_s_ahb (0x18010) read 0x8000000a. Bit 1 is
		 * HW_CTL (gcc-atoll.c hwcg_bit 1): hardware clock gating reports
		 * CLK_OFF while idle, and Linux skips the halt check in that mode.
		 */
		uint32_t cbcr = a52t_rd(a52t.gcc, branches[i]);
		if (cbcr & 2u) {
			a52t_log("A52Q TOUCH: GCC branch %#x hw-gated (%#x); halt check skipped\n",
			    branches[i], cbcr);
			continue;
		}
		if (!a52t_wait_clear(a52t.gcc, branches[i], 1u << 31)) {
			a52t_log("A52Q TOUCH: GCC branch %#x halted (%#x)\n", branches[i],
			    a52t_rd(a52t.gcc, branches[i]));
			return false;
		}
	}
	return true;
}

/* Called only for a transfer started by this driver, including a stretched TX. */
static void
a52t_abort(void)
{
	a52t_wr(a52t.se, SE_CTRL, 2); /* abort M command, release held bus */
	bool done = false;
	for (unsigned i = 0; i < 5000; ++i) {
		if (a52t_rd(a52t.se, SE_IRQ) & (1u << 5)) {
			done = true;
			break;
		}
		delay(1);
	}
	if (!done || !a52t_wait_clear(a52t.se, SE_STATUS, 1u)) {
		a52t.dead = true;
		a52t_log("A52Q TOUCH: abort failed status=%#x irq=%#x; stopping\n",
		    a52t_rd(a52t.se, SE_STATUS), a52t_rd(a52t.se, SE_IRQ));
	}
	for (unsigned i = 0; i < 64 && (a52t_rd(a52t.se, SE_RX_COUNT) & 0x1ffffffu); ++i) {
		(void)a52t_rd(a52t.se, SE_RX);
	}
	a52t_wr(a52t.se, SE_IRQ_CLR, 0xffffffffu);
	if (a52t_rd(a52t.se, SE_TX_COUNT) & 0xfffffffu) {
		a52t.dead = true;
		a52t_log("A52Q TOUCH: TX FIFO not empty after abort; stopping\n");
	}
}

/*
 * One Linux-style FIFO message. TX is at most 4 bytes per FIFO word and at
 * most a52t.tx_words words (all queued on the first watermark); RX <= 90.
 */
static int
a52t_msg(const uint8_t *tx, unsigned nt, uint8_t *rx, unsigned nr, bool stretch)
{
	if (a52t.dead || nt > 4u * a52t.tx_words || nr > 90 || (nt && nr) || (!nt && !nr)) {
		return EIO;
	}
	if (!a52t_wait_clear(a52t.se, SE_STATUS, 1u)) {
		a52t.dead = true; /* no other SE owner is supported */
		return EBUSY;
	}
	a52t.irq_status = a52t.irq_last = 0;
	a52t.sent = a52t.got = 0;
	a52t_wr(a52t.se, SE_IRQ_CLR, 0xffffffffu);
	a52t_wr(a52t.se, SE_TX_WM, nt ? 1u : 0u);
	a52t_wr(a52t.se, nr ? SE_RX_LEN : SE_TX_LEN, nr ? nr : nt);
	a52t_wr(a52t.se, SE_CMD, ((nr ? 2u : 1u) << 27) |
	    ((uint32_t)A52T_ADDR << 9) | (stretch ? 4u : 0u));
	int err = ETIMEDOUT;
	for (unsigned i = 0; i < 20000; ++i) {
		uint32_t irq = a52t.irq_last = a52t_rd(a52t.se, SE_IRQ);
		a52t.irq_status |= irq;
		if (irq & SE_ERRORS) {
			err = (irq & SE_NACK) ? ENXIO : EIO;
			for (unsigned j = 0; j < 5000 && !(irq & SE_DONE); ++j) {
				delay(1);
				irq = a52t.irq_last = a52t_rd(a52t.se, SE_IRQ);
				a52t.irq_status |= irq;
			}
			if ((irq & SE_DONE) && !(a52t_rd(a52t.se, SE_STATUS) & 1u) &&
			    !(a52t_rd(a52t.se, SE_TX_COUNT) & 0xfffffffu) &&
			    !(a52t_rd(a52t.se, SE_RX_COUNT) & 0x1ffffffu)) {
				a52t_wr(a52t.se, SE_IRQ_CLR, irq);
				return err;
			}
			break;
		}
		if (nt && !a52t.sent && (irq & SE_TX_WM_IRQ)) {
			/* At most tx_words (<= FIFO depth, checked at init) words at once. */
			for (unsigned w = 0; w < nt; w += 4) {
				uint32_t word = 0;
				for (unsigned j = 0; j < 4 && w + j < nt; ++j) {
					word |= (uint32_t)tx[w + j] << (8u * j);
				}
				a52t_wr(a52t.se, SE_TX, word);
			}
			a52t.sent = nt;
			a52t_wr(a52t.se, SE_TX_WM, 0);
		}
		uint32_t count = a52t_rd(a52t.se, SE_RX_COUNT) & 0x1ffffffu;
		if (count > 64 || count > (nr - a52t.got + 3u) / 4u) {
			err = EIO;
			break;
		}
		while (count--) {
			uint32_t word = a52t_rd(a52t.se, SE_RX);
			for (unsigned j = 0; j < 4 && a52t.got < nr; ++j) {
				rx[a52t.got++] = (uint8_t)(word >> (8u * j));
			}
		}
		/* DONE is checked after draining RX, so final short words aren't lost. */
		if (irq & SE_DONE) {
			/* Re-sample after the final drain; a late error must beat DONE. */
			irq = a52t.irq_last = a52t_rd(a52t.se, SE_IRQ);
			a52t.irq_status |= irq;
			if (irq & SE_ERRORS) {
				continue;
			}
			a52t_wr(a52t.se, SE_IRQ_CLR, irq);
			if (a52t.got == nr && a52t.sent == nt) {
				return 0;
			}
			err = EIO;
			break;
		}
		a52t_wr(a52t.se, SE_IRQ_CLR, irq & (SE_RX_WM_IRQ | SE_RX_LAST | SE_TX_WM_IRQ));
		delay(1);
	}
	a52t_abort();
	return err;
}

static int
a52t_write(const uint8_t *tx, unsigned nt)
{
	if (a52t.bitbang) {
		return a52t_bb_xfer(tx, nt, NULL, 0);
	}
	return a52t_msg(tx, nt, NULL, 0, false);
}

/* fts_read_reg: command write, repeated START, read. */
static int
a52t_read(uint8_t cmd, uint8_t *buf, unsigned len)
{
	if (a52t.bitbang) {
		return a52t_bb_xfer(&cmd, 1, buf, len);
	}
	int err = a52t_msg(&cmd, 1, NULL, 0, true);
	if (err) {
		return err;
	}
	return a52t_msg(NULL, 0, buf, len, false);
}

/* V89r39: with a52qdisp bit 64 the whole 1125x2436 picture is on the panel, so a finger's
 * place is scaled too. SweetHID adds half of the size difference back to what it gets. */
extern unsigned a52q_gpu_disp(unsigned bit);
static int
a52t_fit(int v, int panel, int picture)
{
	return a52q_gpu_disp(64u) ? ((2 * v + 1) * picture) / (2 * panel) - (picture - panel) / 2 : v;
}

static void
a52t_report(uint32_t mask)
{
	for (unsigned id = 0; id < A52T_MAX; ++id) {
		uint32_t bit = 1u << id;
		if (mask & bit) {
			a52t.hid_down++;
			sweet_hid_touch((int)id, 1, a52t_fit(a52t.x[id], A52T_W, 1125), a52t_fit(a52t.y[id], A52T_H, 2436));
		} else if (a52t.active & bit) {
			a52t.hid_up++;
			sweet_hid_touch((int)id, 0, a52t_fit(a52t.x[id], A52T_W, 1125), a52t_fit(a52t.y[id], A52T_H, 2436));
		}
	}
	a52t.active = mask;
}

/* Drain up to two FIFOs' worth of events. V89r31: a finger landing or lifting
 * is reported at once and moves every A52T_REPORT_NS. Before, only the state
 * after the whole drain was: 362 reports for 17,513 events in trial 7, and a
 * tap that began and ended inside one drain never reached iOS.
 * Returns 1 when the controller still has events queued (poll again at once),
 * 0 when drained, or an I2C error. */
static int
a52t_poll(void)
{
	uint8_t ev[A52T_EVENT];
	uint32_t mask = a52t.active;
	bool changed = false;
	bool more = false;
	uint64_t now_ns = 0, sent_ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
	for (unsigned n = 0; n < 62; ++n) {
		int err = a52t_read(0x60, ev, sizeof(ev));
		if (err) {
			return err;
		}
		unsigned eid = ev[0] & 3u, left = ev[7] & 0x1fu;
		if (ev[0] == 0 && ev[1] == 0 && ev[2] == 0 && ev[3] == 0) {
			break; /* empty FIFO */
		}
		a52t.events++;
		absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
		if (eid == 0) {
			unsigned tid = (ev[0] >> 2) & 15u, sta = ev[0] >> 6;
			unsigned rx = ((unsigned)ev[1] << 4) | (ev[3] >> 4);
			unsigned ry = ((unsigned)ev[2] << 4) | (ev[3] & 15u);
			int px = a52t.grid ? (int)((rx * A52T_W) >> 12) : (int)rx;
			int py = a52t.grid ? (int)((ry * A52T_H) >> 12) : (int)ry;
			if (a52t.logged < 40) {
				a52t.logged++;
				a52t_log("A52Q TOUCH: ev tid=%u sta=%u raw=%u,%u px=%d,%d type=%u left=%u\n",
				    tid, sta, rx, ry, px, py, ((ev[6] >> 6) << 2) | (ev[7] >> 6), left);
			}
			if (left >= 30u) {
				a52t.full++; /* controller FIFO (31 events) about to overflow */
			}
			if (tid < A52T_MAX && (sta == 1u || sta == 2u)) {
				a52t.x[tid] = px < 0 ? 0 : (px >= A52T_W ? A52T_W - 1 : px);
				a52t.y[tid] = py < 0 ? 0 : (py >= A52T_H ? A52T_H - 1 : py);
				a52t.seen[tid] = now_ns;
				mask |= 1u << tid;
				changed = true;
			} else if (tid < A52T_MAX && sta == 3u) {
				mask &= ~(1u << tid);
				changed = true;
			}
		} else {
			/* Status/echo events: counted always, logged (first 80) apart
			 * from the coordinate cap so a late controller reset shows. */
			a52t.status_events++;
			if (ev[0] == 0x43 && ev[1] == 0x01 && ev[2] == 0xa0) {
				a52t.echoes++;
			}
			if (a52t.status_logged < 80) {
				a52t.status_logged++;
				a52t_log("A52Q TOUCH: t=%us event %02x %02x %02x %02x %02x %02x %02x %02x\n",
				    a52t_uptime_s(), ev[0], ev[1], ev[2], ev[3], ev[4], ev[5], ev[6], ev[7]);
			}
		}
		if (changed && (mask != a52t.active || now_ns - sent_ns >= A52T_REPORT_NS)) {
			a52t_report(mask);
			sent_ns = now_ns;
			changed = false;
		}
		more = left != 0;
		if (!left) {
			break;
		}
	}
	/* Release contacts that stopped reporting (their release event was lost). */
	for (unsigned id = 0; id < A52T_MAX; ++id) {
		if ((mask & (1u << id)) && now_ns - a52t.seen[id] > A52T_STALE_NS) {
			mask &= ~(1u << id);
			changed = true;
			if (a52t.stale++ < 40) {
				a52t_log("A52Q TOUCH: t=%us stale contact %u released (no event for %llu ms)\n",
				    a52t_uptime_s(), id, (now_ns - a52t.seen[id]) / NSEC_PER_MSEC);
			}
		}
	}
	if (changed) {
		a52t_report(mask);
	}
	return more ? 1 : 0;
}

static bool
a52t_se_init(void)
{
	uint32_t fw = a52t_rd(a52t.se, SE_FW);
	uint32_t tx = a52t_rd(a52t.se, SE_HW_TX), rx = a52t_rd(a52t.se, SE_HW_RX);
	a52t_log("A52Q TOUCH: se fw=%#x proto=%u status=%#x tx=%#x rx=%#x ios=%#x\n",
	    fw, (fw >> 8) & 0xffu, a52t_rd(a52t.se, SE_STATUS), tx, rx,
	    a52t_rd(a52t.se, 0x908));
	uint32_t ifdis = a52t_rd(a52t.se, 0x64);
	if (((fw >> 8) & 0xffu) == 3u && (ifdis & 1u)) {
		a52t_log("A52Q TOUCH: SE1 is GSI-only (if-disable=%#x); using bitbang I2C on gpio6/7\n", ifdis);
		a52t.bitbang = true;
		return true;
	}
	if (((fw >> 8) & 0xffu) != 3u || (ifdis & 1u) ||
	    ((tx >> 24) & 0x3fu) != 32u || ((rx >> 24) & 0x3fu) != 32u ||
	    ((tx >> 16) & 0x3fu) < 2u || ((rx >> 16) & 0x3fu) < 2u) {
		a52t_log("A52Q TOUCH: need ABL-loaded I2C firmware and 32-bit FIFOs; probes skipped\n");
		return false;
	}
	if (a52t_rd(a52t.se, SE_STATUS) & 0x1001u) {
		a52t_log("A52Q TOUCH: SE already busy; probes skipped\n");
		return false;
	}
	/* The 6-byte system reset is the longest write: two FIFO words. */
	a52t.tx_words = 2;
	a52t_wr(a52t.se, 0xe18, 0); /* no GSI events */
	a52t_wr(a52t.se, 0xe1c, 0); /* mask external IRQ routing; poll local status */
	a52t_wr(a52t.se, 0x644, 0);
	a52t_wr(a52t.se, SE_IRQ_CLR, 0xffffffffu);
	a52t_wr(a52t.se, 0x648, 0xffffffffu);
	a52t_wr(a52t.se, SE_DMA, 0);
	a52t_wr(a52t.se, 0x28, a52t_rd(a52t.se, 0x28) | 0x7fu);
	a52t_wr(a52t.se, 0xe30, a52t_rd(a52t.se, 0xe30) | 0x0fu);
	a52t_wr(a52t.se, 0x24, 0x7f);
	a52t_wr(a52t.se, 0x20, 1);
	a52t_wr(a52t.se, SE_CLK_SEL, 0);
	a52t_wr(a52t.se, SE_MCLK, (7u << 4) | 1u);
	a52t_wr(a52t.se, SE_SCL, (10u << 20) | (11u << 10) | 26u); /* 100 kHz */
	/* Linux 8-bit I2C packing: MSB on the wire, LSB byte first in FIFO. */
	a52t_wr(a52t.se, 0x254, 0);
	a52t_wr(a52t.se, 0x260, SE_PACK0);
	a52t_wr(a52t.se, 0x264, SE_PACK1);
	a52t_wr(a52t.se, 0x284, SE_PACK0);
	a52t_wr(a52t.se, 0x288, SE_PACK1);
	a52t_wr(a52t.se, SE_TX_WM, 0);
	a52t_wr(a52t.se, 0x810, 0);
	a52t_wr(a52t.se, 0x814, ((rx >> 16) & 0x3fu) - 1u);
	a52t_wr(a52t.se, SE_IRQ_EN, SE_EVENTS);
	if (a52t_rd(a52t.se, 0x260) != SE_PACK0 || a52t_rd(a52t.se, 0x264) != SE_PACK1 ||
	    a52t_rd(a52t.se, 0x284) != SE_PACK0 || a52t_rd(a52t.se, 0x288) != SE_PACK1 ||
	    a52t_rd(a52t.se, 0x254) != 0) {
		a52t_log("A52Q TOUCH: packing readback mismatch; probes skipped\n");
		return false;
	}
	if ((a52t_rd(a52t.se, SE_TX_COUNT) & 0xfffffffu) ||
	    (a52t_rd(a52t.se, SE_RX_COUNT) & 0x1ffffffu)) {
		a52t_log("A52Q TOUCH: inherited FIFO data; probes skipped\n");
		return false;
	}
	return true;
}

static bool
a52t_fts_init(void)
{
	uint8_t id[5] = {0}, ev[A52T_EVENT];
	int err = a52t_read(0x22, id, sizeof(id));
	a52t_log("A52Q TOUCH: probe 0x49 err=%d id=%02x %02x %02x %02x %02x irq=%#x\n",
	    err, id[0], id[1], id[2], id[3], id[4], a52t.irq_status);
	if (err || (id[2] != 0x48 && id[3] != 0x36)) {
		a52t_log("A52Q TOUCH: no FTS5CU56A (expected 48 36); stopping\n");
		return false;
	}
	static const uint8_t reset[6] = {0xfa, 0x20, 0x00, 0x00, 0x24, 0x81};
	err = a52t_write(reset, sizeof(reset));
	a52t_log("A52Q TOUCH: system reset err=%d\n", err);
	if (err) {
		return false;
	}
	a52t_wait(30);
	bool ready = false;
	for (unsigned i = 0; i < 30 && !ready; ++i) {
		err = a52t_read(0x60, ev, sizeof(ev));
		if (!err && (ev[0] & 3u) == 1u && ((ev[0] >> 2) & 15u) == 2u && ev[1] == 0) {
			ready = true;
		} else if (!err && ev[0]) {
			a52t_log("A52Q TOUCH: init event %02x %02x %02x %02x %02x %02x %02x %02x\n",
			    ev[0], ev[1], ev[2], ev[3], ev[4], ev[5], ev[6], ev[7]);
		}
		if (!ready) {
			a52t_wait(20);
		}
	}
	a52t_log("A52Q TOUCH: controller ready=%d err=%d\n", ready, err);
	static const uint8_t types[3] = {0x30, 0x61, 0x00};
	static const uint8_t clear[1] = {0x62};
	static const uint8_t scan[3] = {0xa0, 0x00, 0x01};
	int e1 = a52t_write(types, sizeof(types));
	a52t_wait(10);
	int e2 = a52t_write(clear, sizeof(clear));
	a52t_wait(10);
	int e3 = a52t_write(scan, sizeof(scan));
	a52t_wait(20);
	a52t_log("A52Q TOUCH: touchtype=%d clear=%d scan-on=%d\n", e1, e2, e3);
	if (a52t.bitbang) {
		static const uint8_t irq_on[3] = {0xa4, 0x01, 0x01}; /* fts_ic_interrupt_set */
		int e4 = a52t_write(irq_on, sizeof(irq_on));
		a52t_wait(10);
		a52t_log("A52Q TOUCH: ic-irq-on=%d tsp_int=%u sent=%u got=%u\n", e4,
		    a52t_bb_in(A52T_IRQ_PIN), a52t.sent, a52t.got);
	}
	return !e3;
}

static void
a52t_thread(void *arg, wait_result_t result)
{
	unsigned delay_s = 45;
	(void)arg;
	(void)result;
	/* Start late: if bus access hangs the SoC, the logs and GUI got there first. */
	(void)PE_parse_boot_argn("a52qtouchdelay", &delay_s, sizeof(delay_s));
	a52t_log("A52Q TOUCH: starting in %u s (grid=%d)\n", delay_s, a52t.grid);
	a52t_wait(delay_s * 1000u);
	a52t.gcc = ml_io_map(A52T_GCC_PA, 0x60000);
	a52t.gpio = ml_io_map(A52T_NORTH_PA, 0x5b000);
	a52t.se = ml_io_map(A52T_SE_PA, 0x4000);
	if (!a52t.gcc || !a52t.gpio || !a52t.se) {
		a52t_log("A52Q TOUCH: MMIO mapping failed\n");
		goto out;
	}
	if (!a52t_clocks() || !a52t_se_init()) {
		goto out;
	}
	a52t_log("A52Q TOUCH: TLMM sda=%#x scl=%#x irq=%#x; voting L7C then L10A\n",
	    a52t_rd(a52t.gpio, A52T_GPIO_CFG(6)), a52t_rd(a52t.gpio, A52T_GPIO_CFG(7)),
	    a52t_rd(a52t.gpio, A52T_GPIO_IO(9)));
	a52t_gpio(9, 0, 0, 0); /* tsp_int: input, bias-disable (DT) */
	int perr = sweet_rpmh_vreg_enable("ldoc7", 3000);
	if (!perr) {
		a52t_wait(1); /* fts_power_ctrl: avdd, 1 ms, dvdd */
		perr = sweet_rpmh_vreg_enable("ldoa10", 1800);
	}
	if (perr) {
		a52t_log("A52Q TOUCH: rail vote failed %d; probing anyway (rails may be on)\n", perr);
	}
	a52t_wait(10);
	if (a52t.bitbang) {
		a52t_wait(50);
		a52t_bb_setup();
	} else {
		a52t_gpio(6, 1, 0, 0); /* qup11 SDA/SCL, 2 mA, bias-disable (DT) */
		a52t_gpio(7, 1, 0, 0);
		a52t_wait(50);
	}
	if (!a52t_fts_init() || a52t.dead) {
		goto out;
	}
	a52t_log("A52Q TOUCH: polling FTS5CU56A every %u/%u ms, half-bit %u us\n",
	    A52T_TICK_DOWN, A52T_TICK_IDLE, a52t.half_us);
	unsigned errors = 0;
	uint64_t last_read = 0;
	unsigned burst = 0;
	unsigned next_beat = a52t_uptime_s() + 30;
	while (!a52t.dead) {
		unsigned now = a52t_uptime_s();
		if (now >= next_beat) {
			next_beat = now + 30;
			a52t_health(now);
		}
		/* Bitbang reads cost CPU time: read only while tsp_int (level low)
		 * is asserted, plus every 200 ms in case the IRQ is never driven. */
		uint64_t t0 = 0, t1 = 0;
		unsigned tick = a52t.active ? A52T_TICK_DOWN : A52T_TICK_IDLE;
		absolutetime_to_nanoseconds(mach_absolute_time(), &t0);
		if (a52t.bitbang && a52t_bb_in(A52T_IRQ_PIN) && t0 - last_read < A52T_FORCE_NS) {
			++a52t.polls;
			a52t_wait(tick);
			continue;
		}
		last_read = t0;
		int err = a52t_poll();
		absolutetime_to_nanoseconds(mach_absolute_time(), &t1);
		a52t.rd_n++;
		a52t.rd_ns += t1 - t0;
		if ((t1 - t0) / 1000u > a52t.rd_max_us) {
			a52t.rd_max_us = (unsigned)((t1 - t0) / 1000u);
		}
		++a52t.polls;
		if (err == 1 && ++burst < 4) {
			errors = 0; /* V89r21: FIFO not empty yet; read again without waiting */
			continue;
		}
		burst = 0;
		if (err == 1) {
			err = 0;
		}
		if (err) {
			a52t.read_errors++;
			if ((errors++ % 100u) == 0) {
				a52t_log("A52Q TOUCH: read err=%d irq=%#x\n", err, a52t.irq_status);
			}
			if (errors == 5 && a52t.half_us < A52T_BB_SLOW_US) {
				a52t.half_us = A52T_BB_SLOW_US;
				a52t_log("A52Q TOUCH: repeated read errors; back to half-bit %u us\n", a52t.half_us);
			}
			if (errors == 10) {
				a52t_report(0); /* release after persistent bad reads */
			}
		} else {
			errors = 0;
		}
		a52t_wait(a52t.active ? A52T_TICK_DOWN : A52T_TICK_IDLE);
	}
	a52t_report(0);
out:
	(void)thread_terminate(current_thread());
	thread_block(THREAD_CONTINUE_NULL);
}

static unsigned
a52t_uptime_s(void)
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return (unsigned)(ns / NSEC_PER_SEC);
}

/*
 * V89. V88: touch input stopped about 10 min after boot while the reads kept
 * succeeding (read-errors=0, FIFO empty, tsp_int high). Every 30 s: a
 * heartbeat line (uncapped for two hours) and, while no finger is down, a
 * controller health probe. The scan-on command A0 00 01 (already sent at
 * init) makes the FTS echo "43 01 a0 ..." into its event FIFO. If the
 * previous probe got no echo, the controller stopped responding: run the
 * same system reset + init sequence again (no flash or calibration writes).
 */
static void
a52t_health(unsigned now)
{
	if (a52t.beats < 240) {
		a52t.beats++;
		a52t_log("A52Q TOUCH: alive t=%us polls=%u events=%u status=%u hid=%u/%u read-errors=%u active=%#x irq-pin=%d probes=%u echoes=%u reinits=%u stale=%u fifo-full=%u half-us=%u poll-us=%u/%u\n",
		    now, a52t.polls, a52t.events, a52t.status_events, a52t.hid_down, a52t.hid_up,
		    a52t.read_errors, a52t.active, a52t.bitbang ? (int)a52t_bb_in(A52T_IRQ_PIN) : -1,
		    a52t.probes, a52t.echoes, a52t.reinits, a52t.stale, a52t.full, a52t.half_us,
		    a52t.rd_n ? (unsigned)(a52t.rd_ns / a52t.rd_n / 1000u) : 0, a52t.rd_max_us);
		a52t.rd_n = a52t.rd_max_us = 0;
		a52t.rd_ns = 0;
	}
	if (a52t.active) {
		return; /* never disturb a touch in progress */
	}
	if (a52t.probe_pending && a52t.echoes == a52t.echo_base) {
		a52t.reinits++;
		a52t.probe_pending = false;
		bool ok = a52t_fts_init() && !a52t.dead;
		a52t_log("A52Q TOUCH: t=%us no echo to scan-on probe; controller re-init %d (#%u)\n",
		    now, ok, a52t.reinits);
		return;
	}
	static const uint8_t scan[3] = {0xa0, 0x00, 0x01};
	a52t.echo_base = a52t.echoes;
	int err = a52t_write(scan, sizeof(scan));
	a52t.probes++;
	a52t.probe_pending = !err;
	if (err) {
		a52t_log("A52Q TOUCH: t=%us scan-on probe write err=%d\n", now, err);
	}
}

void
a52q_touch_init(void)
{
	int enabled = 1;
	thread_t thread;
	if (a52t.started) {
		return;
	}
	a52t.started = true;
	a52t.grid = 1;
	a52t.half_us = A52T_BB_HALF_US;
	(void)PE_parse_boot_argn("a52qtouch", &enabled, sizeof(enabled));
	(void)PE_parse_boot_argn("a52qtouchgrid", &a52t.grid, sizeof(a52t.grid));
	(void)PE_parse_boot_argn("a52qtouchhalf", &a52t.half_us, sizeof(a52t.half_us));
	if (a52t.half_us < 2u || a52t.half_us > 10u) {
		a52t.half_us = A52T_BB_SLOW_US;
	}
	if (!enabled) {
		a52t_log("A52Q TOUCH: disabled (a52qtouch=0)\n");
		return;
	}
	kern_return_t kr = kernel_thread_start(a52t_thread, NULL, &thread);
	if (kr == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		a52t_log("A52Q TOUCH: kernel_thread_start failed %d\n", kr);
	}
}

/* V89r20 heartbeat: controller events and finger-down count so far. */
void a52q_touch_hb(unsigned *events, unsigned *down);
void
a52q_touch_hb(unsigned *events, unsigned *down)
{
	*events = a52t.events;
	*down = a52t.hid_down;
}

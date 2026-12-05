/*
 * A52Q polled keys, included from bsd/dev/sweet_keys.c on A52 only.
 * Derived from the Redmi sweet_keys.c (same SM71x5 SPMI PMIC arbiter at
 * 0x0c440000, same PM6150 PON at SID0 0x800). A52 live DT (TWRP, 2026-11-11):
 *   power      PM6150 PON KPDPWR (pon_1, linux,code 116)   PON RT_STS bit 0
 *   volume-    PM6150 PON RESIN  (pon_2, linux,code 114)   PON RT_STS bit 1
 *   volume+    PM6150L GPIO8 (gpio-keys vol_up, pull-up, active low)
 *              = SID4 peripheral 0xc7, PPID 0x4c7 (Redmi used GPIO2, 0x4c1)
 * The A52 has no Home button. Holding volume+ and volume- together sends
 * Home (Menu) to iOS, released when either key is released.
 * PMIC access is READ ONLY: the sole MMIO write issues EXT_READL on an
 * observer channel. No PMIC configuration, IRQ acknowledge or reset writes.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern void sweet_hid_key(int key, int down);
void a52q_keys_init(void);
static uint32_t a52k_rd(vm_offset_t base, uint32_t off);
static uint16_t a52k_find_apid(uint16_t ppid, uint32_t count);
static bool a52k_read(uint16_t apid, uint16_t addr, uint8_t *out);
static void a52k_wait(void);
static void a52k_thread(void *arg, wait_result_t result);

#define A52K_CORE_PA     0x0c440000u
#define A52K_OBS_PA      0x0e600000u
#define A52K_CNFG_PA     0x0c40a000u
#define A52K_PON_PPID    0x008u
#define A52K_VOLUP_PPID  0x4c7u
#define A52K_PON_RT      0x0810u
#define A52K_GPIO_RT     0xc710u
#define A52K_NO_APID     0xffffu
/* sweet_hid_key(): 0 power, 1 volume up, 2 volume down, 3 home */
#define A52K_HOME        3

static vm_offset_t a52k_core, a52k_obs, a52k_cnfg;
static uint16_t a52k_pon_apid = A52K_NO_APID, a52k_gpio_apid = A52K_NO_APID;
static uint32_t a52k_version, a52k_last_status;
static bool a52k_started;
static int a52k_sleep_chan;

static uint32_t
a52k_rd(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

/* v5 can map one PPID more than once; prefer the apps-owned entry. */
static uint16_t
a52k_find_apid(uint16_t ppid, uint32_t count)
{
	uint16_t found = A52K_NO_APID;
	for (uint32_t i = 0; i < count; ++i) {
		uint32_t map = a52k_rd(a52k_core, 0x900u + 4u * i);
		if (map == 0 || ((map >> 8) & 0xfffu) != ppid) {
			continue;
		}
		uint32_t owner = a52k_rd(a52k_cnfg, 0x700u + 4u * i) & 7u;
		if (found == A52K_NO_APID || owner == 0) {
			found = (uint16_t)i;
		}
	}
	return found;
}

static bool
a52k_read(uint16_t apid, uint16_t addr, uint8_t *out)
{
	if (apid == A52K_NO_APID) {
		return false;
	}
	uint32_t off = 0x80u * apid; /* obs + EE(0)*0x10000 */
	uint32_t cmd = (1u << 27) | ((uint32_t)(addr & 0xffu) << 4);
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(a52k_obs + off) = cmd; /* EXT_READL, one byte */
	__asm__ volatile("dsb osh" ::: "memory");
	for (unsigned i = 0; i < 1000; ++i) {
		a52k_last_status = a52k_rd(a52k_obs, off + 0x08u);
		if (a52k_last_status & 1u) {
			if (a52k_last_status & 0x0eu) {
				return false;
			}
			*out = (uint8_t)a52k_rd(a52k_obs, off + 0x18u);
			return true;
		}
		delay(1);
	}
	return false;
}

static void
a52k_wait(void)
{
	uint64_t deadline;
	clock_interval_to_deadline(20, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&a52k_sleep_chan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

static void
a52k_thread(void *arg, wait_result_t result)
{
	int state[3] = {0, 0, 0}, home = 0;
	unsigned errors = 0;
	(void)arg;
	(void)result;
	for (;;) {
		uint8_t pon = 0, gpio = 0;
		bool pok = a52k_read(a52k_pon_apid, A52K_PON_RT, &pon);
		bool gok = a52k_read(a52k_gpio_apid, A52K_GPIO_RT, &gpio);
		int now[3] = {!!(pon & 1u), !(gpio & 1u), !!(pon & 2u)};
		if (!pok || (!gok && a52k_gpio_apid != A52K_NO_APID)) {
			if ((errors++ % 250u) == 0) {
				printf("A52Q KEYS: read error pon-ok=%d gpio-ok=%d arb-status=%#x\n",
				    pok, gok, a52k_last_status);
			}
		} else {
			errors = 0;
		}
		for (int k = 0; k < 3; ++k) {
			if ((k == 1 ? gok : pok) && now[k] != state[k]) {
				state[k] = now[k];
				printf("A52Q KEYS: key=%d down=%d pon=%#x gpio8=%#x\n",
				    k, state[k], pon, gpio);
				sweet_hid_key(k, state[k]);
			}
		}
		int chord = state[1] && state[2];
		if (chord != home) {
			home = chord;
			printf("A52Q KEYS: home (volume+ and volume-) down=%d\n", home);
			sweet_hid_key(A52K_HOME, home);
		}
		a52k_wait();
	}
}

void
a52q_keys_init(void)
{
	int enabled = 1;
	thread_t thread;
	if (a52k_started) {
		return;
	}
	a52k_started = true;
	(void)PE_parse_boot_argn("a52qkeys", &enabled, sizeof(enabled));
	if (!enabled) {
		printf("A52Q KEYS: disabled (a52qkeys=0)\n");
		return;
	}
	a52k_core = ml_io_map(A52K_CORE_PA, 0x2000);
	a52k_cnfg = ml_io_map(A52K_CNFG_PA, 0x1000);
	a52k_obs = ml_io_map(A52K_OBS_PA, 0x10000);
	if (!a52k_core || !a52k_cnfg || !a52k_obs) {
		printf("A52Q KEYS: MMIO mapping failed\n");
		return;
	}
	a52k_version = a52k_rd(a52k_core, 0);
	uint32_t count = a52k_rd(a52k_core, 4) & 0x7ffu;
	if (a52k_version < 0x50000000u || a52k_version >= 0x70000000u ||
	    count == 0 || count > 512) {
		printf("A52Q KEYS: unsupported arbiter version=%#x apids=%u\n",
		    a52k_version, count);
		return;
	}
	a52k_pon_apid = a52k_find_apid(A52K_PON_PPID, count);
	a52k_gpio_apid = a52k_find_apid(A52K_VOLUP_PPID, count);
	uint8_t pon = 0, gpio = 0, mode = 0, en = 0, subtype = 0;
	bool pok = a52k_read(a52k_pon_apid, A52K_PON_RT, &pon);
	bool gok = a52k_read(a52k_gpio_apid, A52K_GPIO_RT, &gpio);
	bool mok = a52k_read(a52k_gpio_apid, 0xc740, &mode);
	bool eok = a52k_read(a52k_gpio_apid, 0xc746, &en);
	bool sok = a52k_read(a52k_gpio_apid, 0xc705, &subtype);
	printf("A52Q KEYS: arb=%#x apids=%u pon-apid=%u gpio8-apid=%u pon=%#x/%d gpio=%#x/%d mode=%#x/%d en=%#x/%d subtype=%#x/%d\n",
	    a52k_version, count, a52k_pon_apid, a52k_gpio_apid,
	    pon, pok, gpio, gok, mode, mok, en, eok, subtype, sok);
	/* GPIO configuration belongs to firmware. Diagnose, never repair it here. */
	unsigned dir = subtype >= 0x10u && subtype <= 0x13u ?
	    mode & 3u : (mode >> 4) & 7u;
	if (!eok || !mok || !sok || !(en & 0x80u) || (dir != 0 && dir != 2)) {
		printf("A52Q KEYS: GPIO8 not confirmed enabled as input; volume-up withheld, PMIC unchanged\n");
		a52k_gpio_apid = A52K_NO_APID;
	}
	if (!pok && !gok) {
		printf("A52Q KEYS: no readable keys; polling retained for recovery\n");
	}
	kern_return_t kr = kernel_thread_start(a52k_thread, NULL, &thread);
	if (kr == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		printf("A52Q KEYS: kernel_thread_start failed %d\n", kr);
	}
}

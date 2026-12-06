/*
 * A52Q USB networking (CDC-NCM device), included from bsd/dev/sweet_usb.c on
 * A52 only. Derived from the Redmi stack (xnu/patches/0072-0081: probe,
 * device mode + ep0, VBUS override, ECM ifnet, rx mbuf, live log, link
 * state), which reached ping over USB on the Redmi. Changes for the A52:
 *
 *   - CDC-NCM (a52q_ncm.h) instead of ECM, so Windows binds its in-box
 *     UsbNcm driver; MS OS 1.0 compatible ID "WINNCM" as well.
 *   - The Redmi ran after `fastboot boot` (ABL's fastboot left the DWC3
 *     powered, clocked and the PHY up). The A52 boots its flashed BOOT, so
 *     the controller may be cold: when the probe finds the USB30_PRIM GDSC,
 *     the master clock or the QUSB2 PLL off, a cold bring-up powers it
 *     (GDSC, RCGs 66.67 MHz / 19.2 MHz, branch clocks, PHY rails L4A/L11A/
 *     L17A, QUSB2 v2 DT init sequence, controller reset, UTMI as pipe
 *     clock, GCTL device mode). Every register/value is from the A52 live
 *     DT (ssusb@a600000, qusb@88e3000) and gcc-atoll.c.
 *   - IPv4 for Windows Internet Connection Sharing: 192.168.137.2/24,
 *     default route via 192.168.137.1. The kernel console (msgbuf) is sent
 *     as UDP to the gateway, port 5140 (tools/a52q_usb_log.py).
 *
 * Boot-args: a52qusb=0 off, 1 probe only, 2 (default) device;
 * a52qusbcold=0 never powers a cold controller; a52qusbip/a52qusbgw (IPv4
 * as a 32-bit number); a52qusbroute=0 no default route; a52qusblog=0 no
 * UDP console; a52qusbdelay seconds after the root mount (default 3).
 * The event buffer is polled from a kernel thread (no interrupt); DMA is
 * not cache coherent (qcom,gsi-disable-io-coherency).
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <sys/msgbuf.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <kern/locks.h>
#include <machine/machine_routines.h>
#include <arm/caches_internal.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <pexpert/pexpert.h>
#include <sys/kpi_mbuf.h>
#include <sys/kpi_socket.h>
#include <sys/sockio.h>
#include <net/if.h>
#include <net/if_types.h>
#include <net/ethernet.h>
#include <net/if_ether.h>
#include <net/ether_if_module.h>
#include <net/kpi_interface.h>
#include <net/kpi_protocol.h>
#include <net/route.h>
#include <netinet/in.h>
#include <net/if_media.h>
#include <net/dlil.h>
#include <net/bpf.h>
#include <sys/kern_event.h>
#include "a52q_ncm.h"

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern ppnum_t pmap_find_phys(pmap_t pmap, addr64_t va);
extern int sweet_rpmh_vreg_enable(const char *res, unsigned mv);
extern vnode_t rootvnode;
struct rtentry;
extern int rtrequest(int, struct sockaddr *, struct sockaddr *, struct sockaddr *, int, struct rtentry **);

void a52q_usb_init(void);
static void a52u_main(void *arg, wait_result_t wr);
static bool a52u_power(void);
static void a52u_gadget_start(void);
static void a52u_rx_arm(void);
static void a52u_tx_kick_locked(void);
static void a52u_link_event(bool up);
static void a52u_if_create(void);
static void a52u_log_thread(void *arg, wait_result_t wr);

#define GCC_PA                  0x00100000u
#define GCC_SIZE                0x00090000u
#define GCC_USB30_PRIM_BCR      0x0f000u
#define GCC_USB30_PRIM_GDSCR    0x0f004u        /* bit 31 PWR_ON, bit 0 SW_COLLAPSE */
#define GCC_MASTER_RCG          0x0f01cu        /* CMD; CFG at +4 */
#define GCC_UTMI_RCG            0x0f034u
#define GCC_QUSB2PHY_PRIM_BCR   0x26000u
#define CBCR_CLK_OFF            (1u << 31)
#define CBCR_EN                 (1u << 0)

static const struct {
	const char *name;
	uint32_t    off;
	bool        halt_check;
} a52u_cbcr[] = {
	{ "master", 0x0f010, true },
	{ "sleep", 0x0f014, true },
	{ "utmi", 0x0f018, true },
	{ "cfg-noc-axi", 0x0502c, true },
	{ "aggre-axi", 0x8201c, true },
	{ "ahb2phy", 0x6a004, false },          /* hwcg: halt status not reliable */
	{ "clkref", 0x8c010, false },
};
#define NCBCR (sizeof(a52u_cbcr) / sizeof(a52u_cbcr[0]))

#define DWC3_PA                 0x0a600000u
#define DWC3_SIZE               0x0000d000u
#define QSCRATCH_PA             0x0a6f8800u
#define QSCRATCH_GENERAL_CFG    0x08
#define   PIPE_UTMI_CLK_SEL     (1u << 0)
#define   PIPE3_PHYSTATUS_SW    (1u << 3)
#define   PIPE_UTMI_CLK_DIS     (1u << 8)
#define QSCRATCH_HS_PHY_CTRL    0x10
#define   UTMI_OTG_VBUS_VALID   (1u << 20)
#define   SW_SESSVLD_SEL        (1u << 28)
#define QSCRATCH_SS_PHY_CTRL    0x30
#define   LANE0_PWR_PRESENT     (1u << 24)

#define QUSB2_PA                0x088e3000u
#define QUSB2_SIZE              0x00000400u
#define QUSB2_PLL_STATUS        0x1a0           /* bit 0 core ready */
#define QUSB2_PWR_CTRL1         0x210           /* bit 0 power down */
#define QUSB2_INTR_CTRL         0x230
#define QUSB2_PLL_CORE_INPUT_OVERRIDE 0x0a8

/* qcom,qusb-phy-init-seq of qusb@88e3000: (value, offset); the last write powers it up. */
static const uint16_t a52u_qusb_seq[][2] = {
	{ 0x23, 0x210 }, { 0x03, 0x004 }, { 0x7c, 0x18c }, { 0x80, 0x02c }, { 0x0a, 0x184 },
	{ 0x19, 0x0b4 }, { 0x40, 0x194 }, { 0x18, 0x198 }, { 0x21, 0x214 }, { 0x08, 0x220 },
	{ 0x58, 0x224 }, { 0x46, 0x240 }, { 0x2b, 0x244 }, { 0xca, 0x248 }, { 0x00, 0x24c },
	{ 0x03, 0x250 }, { 0x30, 0x23c }, { 0x22, 0x210 },
};

#define GCTL            0xc110
#define   GCTL_DSBLCLKGTNG      (1u << 0)
#define   GCTL_CORESOFTRESET    (1u << 11)
#define   GCTL_PRTCAPDIR(x)     ((uint32_t)(x) << 12)
#define GSNPSID         0xc120
#define GUSB2PHYCFG     0xc200
#define   GUSB2_SUSPHY          (1u << 6)
#define   GUSB2_ENBLSLPM        (1u << 8)
#define   GUSB2_PHYSOFTRST      (1u << 31)
#define GUSB3PIPECTL    0xc2c0
#define   GUSB3_SUSPHY          (1u << 17)
#define   GUSB3_PHYSOFTRST      (1u << 31)
#define GEVNTADRLO      0xc400
#define GEVNTADRHI      0xc404
#define GEVNTSIZ        0xc408
#define GEVNTCOUNT      0xc40c
#define DCFG            0xc700
#define DCTL            0xc704
#define DEVTEN          0xc708
#define DSTS            0xc70c
#define DALEPENA        0xc720
#define DEPCMDPAR2(n)   (0xc800 + 0x10 * (n))
#define DEPCMDPAR1(n)   (0xc804 + 0x10 * (n))
#define DEPCMDPAR0(n)   (0xc808 + 0x10 * (n))
#define DEPCMD(n)       (0xc80c + 0x10 * (n))

#define DCTL_RUN_STOP   (1u << 31)
#define DCTL_CSFTRST    (1u << 30)
#define DSTS_DEVCTRLHLT (1u << 22)

#define DEPCMD_SETEPCONFIG      1
#define DEPCMD_SETTRANSFRESOURCE 2
#define DEPCMD_SETSTALL         4
#define DEPCMD_CLEARSTALL       5
#define DEPCMD_STARTTRANSFER    6
#define DEPCMD_DEPSTARTCFG      9
#define DEPCMD_CMDACT           (1u << 10)

#define TRB_HWO         (1u << 0)
#define TRB_LST         (1u << 1)
#define TRB_ISP_IMI     (1u << 10)
#define TRB_IOC         (1u << 11)
#define TRBCTL_NORMAL   (1u << 4)
#define TRBCTL_SETUP    (2u << 4)
#define TRBCTL_STATUS2  (3u << 4)
#define TRBCTL_STATUS3  (4u << 4)
#define TRBCTL_DATA     (5u << 4)

/* DMA area layout */
#define UD_EVT          0x0000          /* event buffer, 4 KiB */
#define UD_EVT_SIZE     0x1000
#define UD_TRB_OUT      0x1000          /* ep0 OUT */
#define UD_TRB_IN       0x1010          /* ep0 IN */
#define UD_TRB_RX       0x1020          /* bulk OUT 0x01 */
#define UD_TRB_TX       0x1030          /* bulk IN 0x81 */
#define UD_SETUP        0x1040          /* 8-byte setup packet */
#define UD_TRB_INT      0x1050          /* interrupt IN 0x82 */
#define UD_DATA         0x1100          /* ep0 data stage, 512 bytes */
#define UD_NOTIFY       0x1300          /* SPEED_CHANGE, 16 bytes */
#define UD_NOTIFY2      0x1310          /* NETWORK_CONNECTION, 8 bytes */
#define UD_TX           0x2000          /* one NTB to send */
#define UD_RX           0x8000          /* one received NTB */
#define UD_SIZE         0x10000

/* Physical endpoints: 2n = OUT, 2n+1 = IN (same mapping as the Redmi ECM). */
#define EP_RX           2               /* 0x01 bulk OUT */
#define EP_TX           3               /* 0x81 bulk IN */
#define EP_INT          5               /* 0x82 interrupt IN */

#define UD_TXQ          64

static struct {
	vm_offset_t gcc, dwc, phy;
	vm_offset_t dma;
	uint64_t    dma_pa;
	uint32_t    evt_pos;
	int         sleep_chan;
	enum { EP0_SETUP, EP0_DATA, EP0_WAIT_STATUS2, EP0_WAIT_STATUS3, EP0_STATUS } state;
	bool        data_in;
	uint8_t     out_req;        /* class OUT request whose data stage is pending */
	uint32_t    events;
	bool        configured;
	uint8_t     data_alt;
	bool        notify_connect; /* NETWORK_CONNECTION follows SPEED_CHANGE */
	uint32_t    ntb_in_max;
	uint16_t    tx_seq;
	uint32_t    ip, gw;
	/* network */
	ifnet_t     ifp;
	lck_mtx_t  *lock;           /* TX ring and TX endpoint */
	mbuf_t      txq[UD_TXQ];
	unsigned    txq_head, txq_count;
	bool        tx_busy;
	uint64_t    rx_frames, tx_frames, rx_ntbs, rx_bad;
} ud;

static uint32_t
usb_rd(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile ("dmb oshld" ::: "memory");
	return v;
}

static void
usb_wr(vm_offset_t base, uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(base + off) = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static inline void dwc_wr(uint32_t off, uint32_t v) { usb_wr(ud.dwc, off, v); }
static inline uint32_t dwc_rd(uint32_t off) { return usb_rd(ud.dwc, off); }

static void
ud_sync(uint32_t off, uint32_t len)
{
	flush_dcache64((addr64_t)(ud.dma_pa + off), len, TRUE);
}

static void
ud_sleep_ms(unsigned ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&ud.sleep_chan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

/* Wait until (reg & mask) == want, up to us microseconds. */
static bool
usb_wait(vm_offset_t base, uint32_t off, uint32_t mask, uint32_t want, unsigned us)
{
	for (unsigned i = 0; i <= us; i += 10) {
		if ((usb_rd(base, off) & mask) == want) {
			return true;
		}
		delay(10);
	}
	return false;
}

/* ---- power ---- */

static bool
a52u_rcg(uint32_t cmd, uint32_t cfg)
{
	usb_wr(ud.gcc, cmd + 4, cfg);
	usb_wr(ud.gcc, cmd, usb_rd(ud.gcc, cmd) | 1u);
	return usb_wait(ud.gcc, cmd, 1u, 0, 1000);
}

/*
 * Report the state ABL left and, if a52qusbcold allows, bring a cold
 * controller up. Returns true when the DWC3 registers may be accessed.
 */
static bool
a52u_power(void)
{
	uint32_t gdscr, cbcr[NCBCR];
	int cold_ok = 1;
	bool warm;

	(void)PE_parse_boot_argn("a52qusbcold", &cold_ok, sizeof(cold_ok));
	ud.gcc = ml_io_map(GCC_PA, GCC_SIZE);
	ud.phy = ml_io_map(QUSB2_PA, QUSB2_SIZE);
	if (ud.gcc == 0 || ud.phy == 0) {
		printf("A52Q USB: GCC/PHY map failed\n");
		return false;
	}
	gdscr = usb_rd(ud.gcc, GCC_USB30_PRIM_GDSCR);
	printf("A52Q USB: GDSC usb30_prim 0x%08x (%s)\n", gdscr, (gdscr & (1u << 31)) ? "on" : "off");
	for (unsigned i = 0; i < NCBCR; i++) {
		cbcr[i] = usb_rd(ud.gcc, a52u_cbcr[i].off);
		printf("A52Q USB: clk %-12s CBCR 0x%08x (%s)\n", a52u_cbcr[i].name, cbcr[i],
		    (cbcr[i] & CBCR_CLK_OFF) ? "off" : "on");
	}
	printf("A52Q USB: master RCG 0x%08x cfg 0x%08x, utmi RCG 0x%08x cfg 0x%08x\n",
	    usb_rd(ud.gcc, GCC_MASTER_RCG), usb_rd(ud.gcc, GCC_MASTER_RCG + 4),
	    usb_rd(ud.gcc, GCC_UTMI_RCG), usb_rd(ud.gcc, GCC_UTMI_RCG + 4));
	warm = (gdscr & (1u << 31)) && !(cbcr[0] & CBCR_CLK_OFF) && !(cbcr[3] & CBCR_CLK_OFF) &&
	    (cbcr[5] & CBCR_EN);
	if (warm) {
		uint32_t pll = usb_rd(ud.phy, QUSB2_PLL_STATUS), pwr = usb_rd(ud.phy, QUSB2_PWR_CTRL1);
		printf("A52Q USB: QUSB2 PLL_STATUS 0x%08x PWR_CTRL1 0x%08x TUNE 0x%x 0x%x 0x%x\n",
		    pll, pwr, usb_rd(ud.phy, 0x240), usb_rd(ud.phy, 0x244), usb_rd(ud.phy, 0x248));
		ud.dwc = ml_io_map(DWC3_PA, DWC3_SIZE);
		if (ud.dwc == 0) {
			return false;
		}
		printf("A52Q USB: DWC3 GSNPSID 0x%08x GCTL 0x%08x GUSB2PHYCFG 0x%08x DCTL 0x%08x DSTS 0x%08x\n",
		    dwc_rd(GSNPSID), dwc_rd(GCTL), dwc_rd(GUSB2PHYCFG), dwc_rd(DCTL), dwc_rd(DSTS));
		if ((pll & 1u) && !(pwr & 1u) && ((dwc_rd(GCTL) >> 12) & 3) == 2) {
			printf("A52Q USB: warm (ABL left device mode and PHY up)\n");
			return true;
		}
	}
	if (!cold_ok) {
		printf("A52Q USB: cold controller and a52qusbcold=0; not powering\n");
		return false;
	}
	printf("A52Q USB: cold bring-up\n");

	/* 1. Power domain. */
	if (!(gdscr & (1u << 31))) {
		usb_wr(ud.gcc, GCC_USB30_PRIM_GDSCR, gdscr & ~1u);
		if (!usb_wait(ud.gcc, GCC_USB30_PRIM_GDSCR, 1u << 31, 1u << 31, 10000)) {
			printf("A52Q USB: GDSC did not power on (0x%08x)\n", usb_rd(ud.gcc, GCC_USB30_PRIM_GDSCR));
			return false;
		}
	}
	/* 2. Clock sources (only when the master branch was off): 66.67 MHz =
	 * GPLL0_OUT_EVEN (src 6) / 4.5 (hid 8); mock UTMI 19.2 MHz = TCXO / 1. */
	if (cbcr[0] & CBCR_CLK_OFF) {
		bool m = a52u_rcg(GCC_MASTER_RCG, (6u << 8) | 8u);
		bool u = a52u_rcg(GCC_UTMI_RCG, (0u << 8) | 1u);
		printf("A52Q USB: RCG update master %s utmi %s\n", m ? "ok" : "TIMEOUT", u ? "ok" : "TIMEOUT");
	}
	/* 3. Branch clocks. */
	for (unsigned i = 0; i < NCBCR; i++) {
		uint32_t off = a52u_cbcr[i].off;
		usb_wr(ud.gcc, off, usb_rd(ud.gcc, off) | CBCR_EN);
		if (a52u_cbcr[i].halt_check && !usb_wait(ud.gcc, off, CBCR_CLK_OFF, 0, 2000)) {
			printf("A52Q USB: clk %s still off (0x%08x)\n", a52u_cbcr[i].name, usb_rd(ud.gcc, off));
			if (i == 0 || i == 3) {
				return false;
			}
		}
	}
	/* 4. QUSB2 PHY: rails (DT vdd 0.88-0.9 V L4A, vdda18 L11A, vdda33 L17A),
	 * reset, DT init sequence, PLL ready. */
	int e4 = sweet_rpmh_vreg_enable("ldoa4", 880);
	int e11 = sweet_rpmh_vreg_enable("ldoa11", 1800);
	int e17 = sweet_rpmh_vreg_enable("ldoa17", 3075);
	printf("A52Q USB: PHY rails L4A %d L11A %d L17A %d\n", e4, e11, e17);
	delay(1000);
	usb_wr(ud.gcc, GCC_QUSB2PHY_PRIM_BCR, 1);
	delay(100);
	usb_wr(ud.gcc, GCC_QUSB2PHY_PRIM_BCR, 0);
	delay(100);
	for (unsigned i = 0; i < sizeof(a52u_qusb_seq) / sizeof(a52u_qusb_seq[0]); i++) {
		usb_wr(ud.phy, a52u_qusb_seq[i][1], a52u_qusb_seq[i][0]);
	}
	usb_wr(ud.phy, QUSB2_INTR_CTRL, 0);
	usb_wr(ud.phy, QUSB2_PLL_CORE_INPUT_OVERRIDE, 0);
	delay(200);
	printf("A52Q USB: QUSB2 PLL_STATUS 0x%08x PWR_CTRL1 0x%08x after init\n",
	    usb_rd(ud.phy, QUSB2_PLL_STATUS), usb_rd(ud.phy, QUSB2_PWR_CTRL1));

	/* 5. Controller: block reset, UTMI as pipe clock (high-speed only), core reset, device mode. */
	usb_wr(ud.gcc, GCC_USB30_PRIM_BCR, 1);
	delay(100);
	usb_wr(ud.gcc, GCC_USB30_PRIM_BCR, 0);
	delay(1000);
	vm_offset_t qs = ml_io_map(QSCRATCH_PA, 0x100);
	if (ud.dwc == 0) {
		ud.dwc = ml_io_map(DWC3_PA, DWC3_SIZE);
	}
	if (qs == 0 || ud.dwc == 0) {
		return false;
	}
	usb_wr(qs, QSCRATCH_GENERAL_CFG, usb_rd(qs, QSCRATCH_GENERAL_CFG) | PIPE_UTMI_CLK_DIS);
	delay(500);
	usb_wr(qs, QSCRATCH_GENERAL_CFG, usb_rd(qs, QSCRATCH_GENERAL_CFG) | PIPE_UTMI_CLK_SEL | PIPE3_PHYSTATUS_SW);
	delay(500);
	usb_wr(qs, QSCRATCH_GENERAL_CFG, usb_rd(qs, QSCRATCH_GENERAL_CFG) & ~PIPE_UTMI_CLK_DIS);
	printf("A52Q USB: DWC3 GSNPSID 0x%08x GCTL 0x%08x after reset\n", dwc_rd(GSNPSID), dwc_rd(GCTL));
	if ((dwc_rd(GSNPSID) & 0xffff0000u) != 0x55330000u) {
		printf("A52Q USB: no DWC3 ID; stopping\n");
		return false;
	}
	dwc_wr(GCTL, dwc_rd(GCTL) | GCTL_CORESOFTRESET);
	dwc_wr(GUSB3PIPECTL, dwc_rd(GUSB3PIPECTL) | GUSB3_PHYSOFTRST);
	dwc_wr(GUSB2PHYCFG, dwc_rd(GUSB2PHYCFG) | GUSB2_PHYSOFTRST);
	delay(100);
	dwc_wr(GUSB3PIPECTL, dwc_rd(GUSB3PIPECTL) & ~GUSB3_PHYSOFTRST);
	dwc_wr(GUSB2PHYCFG, dwc_rd(GUSB2PHYCFG) & ~GUSB2_PHYSOFTRST);
	delay(100);
	dwc_wr(GCTL, dwc_rd(GCTL) & ~GCTL_CORESOFTRESET);
	/* DT: snps,disable-clk-gating, dis_u2_susphy_quirk, dis_enblslpm_quirk. */
	dwc_wr(GUSB2PHYCFG, dwc_rd(GUSB2PHYCFG) & ~(GUSB2_SUSPHY | GUSB2_ENBLSLPM));
	dwc_wr(GUSB3PIPECTL, dwc_rd(GUSB3PIPECTL) | GUSB3_SUSPHY);
	dwc_wr(GCTL, (dwc_rd(GCTL) & ~(GCTL_PRTCAPDIR(3) | (3u << 4))) | GCTL_PRTCAPDIR(2) | GCTL_DSBLCLKGTNG);
	printf("A52Q USB: device mode GCTL 0x%08x GUSB2PHYCFG 0x%08x GUSB3PIPECTL 0x%08x\n",
	    dwc_rd(GCTL), dwc_rd(GUSB2PHYCFG), dwc_rd(GUSB3PIPECTL));
	return true;
}

/* ---- endpoints ---- */

static int
ud_epcmd(unsigned ep, uint32_t cmd, uint32_t p0, uint32_t p1, uint32_t p2)
{
	dwc_wr(DEPCMDPAR0(ep), p0);
	dwc_wr(DEPCMDPAR1(ep), p1);
	dwc_wr(DEPCMDPAR2(ep), p2);
	dwc_wr(DEPCMD(ep), cmd | DEPCMD_CMDACT);
	for (int i = 0; i < 1000; i++) {
		uint32_t v = dwc_rd(DEPCMD(ep));
		if (!(v & DEPCMD_CMDACT)) {
			uint32_t status = (v >> 12) & 0xf;
			if (status) {
				printf("A52Q USB: ep%u cmd 0x%x status %u\n", ep, cmd & 0xf, status);
				return -1;
			}
			return 0;
		}
		delay(1);
	}
	printf("A52Q USB: ep%u cmd 0x%x timeout\n", ep, cmd & 0xf);
	return -1;
}

static void
ud_start_trb(unsigned ep, uint32_t trb, uint32_t buf, uint32_t len, uint32_t ctl)
{
	volatile uint32_t *t = (volatile uint32_t *)(ud.dma + trb);
	uint64_t bpa = ud.dma_pa + buf;

	t[0] = (uint32_t)bpa;
	t[1] = (uint32_t)(bpa >> 32);
	t[2] = len;
	t[3] = ctl | TRB_HWO | TRB_LST | TRB_ISP_IMI | TRB_IOC;
	ud_sync(trb, 16);
	if (len) {
		ud_sync(buf, len);
	}
	uint64_t tpa = ud.dma_pa + trb;
	ud_epcmd(ep, DEPCMD_STARTTRANSFER, (uint32_t)(tpa >> 32), (uint32_t)tpa, 0);
}

static void
ud_start(unsigned ep, uint32_t buf, uint32_t len, uint32_t ctl)
{
	ud_start_trb(ep, ep ? UD_TRB_IN : UD_TRB_OUT, buf, len, ctl);
}

static void
ud_start_setup(void)
{
	ud.state = EP0_SETUP;
	ud_start(0, UD_SETUP, 8, TRBCTL_SETUP);
}

static void
ud_stall(void)
{
	ud_epcmd(0, DEPCMD_SETSTALL, 0, 0, 0);
	ud_start_setup();
}

/* SPEED_CHANGE (480 Mb/s both ways), then NETWORK_CONNECTION, as Linux f_ncm. */
static void
ud_notify_link(void)
{
	uint8_t *n = (uint8_t *)(ud.dma + UD_NOTIFY);
	memset(n, 0, 16);
	n[0] = 0xa1; n[1] = 0x2a;       /* CONNECTION_SPEED_CHANGE */
	n[6] = 8;                       /* wLength */
	a52n_wr32(n + 8, 480000000u);
	a52n_wr32(n + 12, 480000000u);
	ud.notify_connect = true;
	ud_start_trb(EP_INT, UD_TRB_INT, UD_NOTIFY, 16, TRBCTL_NORMAL);
}

static void
ud_notify_connected(void)
{
	uint8_t *n = (uint8_t *)(ud.dma + UD_NOTIFY2);
	memset(n, 0, 8);
	n[0] = 0xa1; n[1] = 0x00;       /* NETWORK_CONNECTION */
	n[2] = 1;                       /* connected */
	ud.notify_connect = false;
	ud_start_trb(EP_INT, UD_TRB_INT, UD_NOTIFY2, 8, TRBCTL_NORMAL);
}

/* SET_CONFIGURATION(1): bulk IN/OUT and the interrupt endpoint. */
static void
ud_configure(void)
{
	if (ud.configured) {
		return;
	}
	if (ud_epcmd(0, DEPCMD_DEPSTARTCFG | (2u << 16), 0, 0, 0) ||
	    ud_epcmd(EP_RX, DEPCMD_SETEPCONFIG, (2u << 1) | (512u << 3), (1u << 8) | ((uint32_t)EP_RX << 25), 0) ||
	    ud_epcmd(EP_RX, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) ||
	    ud_epcmd(EP_TX, DEPCMD_SETEPCONFIG, (2u << 1) | (512u << 3) | (1u << 17), (1u << 8) | ((uint32_t)EP_TX << 25), 0) ||
	    ud_epcmd(EP_TX, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) ||
	    ud_epcmd(EP_INT, DEPCMD_SETEPCONFIG, (3u << 1) | (16u << 3) | (2u << 17),
	    (1u << 8) | (8u << 16) | ((uint32_t)EP_INT << 25), 0) ||
	    ud_epcmd(EP_INT, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0)) {
		printf("A52Q USB: data endpoints setup failed\n");
		return;
	}
	dwc_wr(DALEPENA, dwc_rd(DALEPENA) | (1u << EP_RX) | (1u << EP_TX) | (1u << EP_INT));
	ud.configured = true;
	a52u_rx_arm();
	printf("A52Q USB: NCM endpoints configured\n");
}

/* Class requests to the NCM communication interface. Returns false to stall. */
static bool
ud_class(uint8_t type, uint8_t req, uint16_t value, uint16_t length, uint8_t *data, uint32_t *n)
{
	if (type & 0x80) {
		switch (req) {
		case 0x80: *n = a52n_ntb_parameters(data); return true;   /* GET_NTB_PARAMETERS */
		case 0x83: case 0x89:                                     /* GET_NTB_FORMAT, GET_CRC_MODE */
			data[0] = 0; data[1] = 0; *n = 2; return true;
		case 0x85:                                                /* GET_NTB_INPUT_SIZE */
			memset(data, 0, 8);
			a52n_wr32(data, ud.ntb_in_max);
			*n = length >= 8 ? 8 : 4;
			return true;
		case 0x87:                                                /* GET_MAX_DATAGRAM_SIZE */
			a52n_wr16(data, 1514); *n = 2; return true;
		default:
			return false;
		}
	}
	switch (req) {
	case 0x84: case 0x8a:           /* SET_NTB_FORMAT / SET_CRC_MODE: NTB16, no CRC only */
		return value == 0;
	default:                        /* packet filter, NTB input size, datagram size, ... */
		ud.out_req = length ? req : 0;
		return true;
	}
}

static void
ud_class_out_done(void)
{
	const uint8_t *data = (const uint8_t *)(ud.dma + UD_DATA);
	ud_sync(UD_DATA, 64);
	if (ud.out_req == 0x86) {       /* SET_NTB_INPUT_SIZE */
		uint32_t size = a52n_rd32(data);
		if (size >= A52N_NTB_MIN) {
			ud.ntb_in_max = size < A52N_NTB_MAX ? size : A52N_NTB_MAX;
		}
		printf("A52Q USB: NTB input size %u -> %u\n", size, ud.ntb_in_max);
	}
	ud.out_req = 0;
}

static void
ud_setup(void)
{
	const uint8_t *st = (const uint8_t *)(ud.dma + UD_SETUP);
	uint8_t *data = (uint8_t *)(ud.dma + UD_DATA);
	uint8_t type = st[0], req = st[1];
	uint16_t value = (uint16_t)(st[2] | st[3] << 8);
	uint16_t index = (uint16_t)(st[4] | st[5] << 8);
	uint16_t length = (uint16_t)(st[6] | st[7] << 8);
	uint32_t n = 0;
	bool ok = true;

	printf("A52Q USB: setup %02x %02x %04x %04x len %u\n", type, req, value, index, length);
	ud.data_in = (type & 0x80) != 0;
	ud.out_req = 0;
	if ((type & 0x60) == 0x20) {
		ok = ud_class(type, req, value, length, data, &n);
	} else if ((type & 0x60) == 0x40) {     /* vendor: MS OS 1.0 compatible ID */
		ok = type == 0xc0 && req == A52N_VENDOR_CODE && index == 4;
		if (ok) {
			n = a52n_ms_compat(data);
		}
	} else if ((type & 0x60) != 0) {
		ok = false;
	} else if (req == 6) {          /* GET_DESCRIPTOR */
		switch (value >> 8) {
		case 1: memcpy(data, a52n_dev_desc, sizeof(a52n_dev_desc)); n = sizeof(a52n_dev_desc); break;
		case 2: memcpy(data, a52n_cfg_desc, sizeof(a52n_cfg_desc)); n = sizeof(a52n_cfg_desc); break;
		case 3: n = a52n_string(value & 0xff, data); ok = n != 0; break;
		case 6: memcpy(data, a52n_qualifier_desc, sizeof(a52n_qualifier_desc)); n = sizeof(a52n_qualifier_desc); break;
		default: ok = false; break;
		}
	} else if (req == 5) {          /* SET_ADDRESS */
		uint32_t dcfg = dwc_rd(DCFG) & ~(0x7fu << 3);
		dwc_wr(DCFG, dcfg | ((uint32_t)(value & 0x7f) << 3));
		printf("A52Q USB: address %u\n", value & 0x7f);
	} else if (req == 9) {          /* SET_CONFIGURATION */
		if (value == 1) {
			ud_configure();
		}
		printf("A52Q USB: configured (%u)\n", value);
	} else if (req == 8) {          /* GET_CONFIGURATION */
		data[0] = ud.configured ? 1 : 0; n = 1;
	} else if (req == 0) {          /* GET_STATUS */
		data[0] = 0; data[1] = 0; n = 2;
	} else if (req == 11) {         /* SET_INTERFACE */
		if (index == 1) {
			ud.data_alt = (uint8_t)value;
			ud.tx_seq = 0;
			if (value == 1 && ud.configured) {
				ud_notify_link();
				a52u_link_event(true);
			} else if (value == 0) {
				a52u_link_event(false);
			}
		}
	} else if (req == 10) {         /* GET_INTERFACE */
		data[0] = index == 1 ? ud.data_alt : 0; n = 1;
	} else if (req == 1 && (type & 0x1f) == 2 && value == 0 && (index & 0x7f)) {
		/* CLEAR_FEATURE(ENDPOINT_HALT): reset the data toggle as the host does. */
		unsigned ep = (index & 0xf) * 2 + ((index & 0x80) ? 1 : 0);
		if (ep == EP_RX || ep == EP_TX || ep == EP_INT) {
			(void)ud_epcmd(ep, DEPCMD_CLEARSTALL, 0, 0, 0);
		}
	} else if (req == 1 || req == 3) {
	} else {
		ok = false;
	}
	if (!ok) {
		ud_stall();
		return;
	}
	if (length == 0) {
		ud.state = EP0_WAIT_STATUS2;
		return;
	}
	ud.state = EP0_DATA;
	if (ud.data_in) {
		if (n > length) {
			n = length;
		}
		ud_start(1, UD_DATA, n, TRBCTL_DATA);
	} else {
		ud_start(0, UD_DATA, 64, TRBCTL_DATA);
	}
}

/* ---- network interface ---- */

static void
a52u_rx_arm(void)
{
	ud_start_trb(EP_RX, UD_TRB_RX, UD_RX, A52N_NTB_MAX, TRBCTL_NORMAL);
}

static void
a52u_deliver(void *ctx __unused, const uint8_t *frame, uint32_t len)
{
	mbuf_t m = NULL;

	if (ud.ifp == NULL) {
		return;
	}
	/* One mbuf with a 2 KiB cluster (Redmi 0076: a zero-length first mbuf panicked). */
	if (mbuf_gethdr(MBUF_DONTWAIT, MBUF_TYPE_DATA, &m) == 0 &&
	    mbuf_mclget(MBUF_DONTWAIT, MBUF_TYPE_DATA, &m) == 0 &&
	    (mbuf_flags(m) & MBUF_EXT) && mbuf_maxlen(m) >= len) {
		struct ifnet_stat_increment_param stats = {};
		memcpy(mbuf_data(m), frame, len);
		mbuf_setlen(m, len);
		mbuf_pkthdr_setlen(m, len);
		void *frame_header = mbuf_data(m);
		mbuf_pkthdr_setrcvif(m, ud.ifp);
		/* BPF sees the whole Ethernet frame: IPConfiguration's ARP probe reads it (V86r2). */
		bpf_tap_in(ud.ifp, DLT_EN10MB, m, NULL, 0);
		mbuf_pkthdr_setheader(m, frame_header);
		mbuf_pkthdr_adjustlen(m, -ETHER_HDR_LEN);
		(void)mbuf_setdata(m, (char *)mbuf_data(m) + ETHER_HDR_LEN, mbuf_len(m) - ETHER_HDR_LEN);
		stats.packets_in = 1;
		stats.bytes_in = len;
		ud.rx_frames++;
		ifnet_input(ud.ifp, m, &stats);
	} else if (m != NULL) {
		mbuf_freem(m);
	}
}

static void
a52u_rx_done(void)
{
	volatile uint32_t *t = (volatile uint32_t *)(ud.dma + UD_TRB_RX);
	ud_sync(UD_TRB_RX, 16);
	uint32_t len = A52N_NTB_MAX - (t[2] & 0xffffff);
	ud_sync(UD_RX, A52N_NTB_MAX);
	ud.rx_ntbs++;
	if (a52n_parse((const uint8_t *)(ud.dma + UD_RX), len, a52u_deliver, NULL) < 0 && ud.rx_bad++ < 10) {
		printf("A52Q USB: bad NTB (%u bytes)\n", len);
	}
	a52u_rx_arm();
}

/* Pack queued frames into one NTB if the IN endpoint is idle. ud.lock held. */
static void
a52u_tx_kick_locked(void)
{
	struct a52n_tx tx;
	uint8_t *buf = (uint8_t *)(ud.dma + UD_TX);

	if (ud.tx_busy || !ud.configured || ud.data_alt != 1) {
		return;
	}
	a52n_tx_begin(&tx);
	while (ud.txq_count > 0) {
		mbuf_t m = ud.txq[ud.txq_head];
		size_t len = mbuf_pkthdr_len(m);
		if (len < A52N_FRAME_MIN || len > A52N_FRAME_MAX) {
			ud.txq_head = (ud.txq_head + 1) % UD_TXQ;
			ud.txq_count--;
			mbuf_freem(m);
			continue;
		}
		if (!a52n_tx_room(&tx, (uint32_t)len, ud.ntb_in_max)) {
			break;
		}
		ud.txq_head = (ud.txq_head + 1) % UD_TXQ;
		ud.txq_count--;
		mbuf_copydata(m, 0, len, buf + a52n_tx_add(&tx, (uint32_t)len));
		mbuf_freem(m);
		ud.tx_frames++;
	}
	if (tx.count == 0) {
		return;
	}
	uint32_t block = a52n_tx_finish(&tx, buf, ud.tx_seq++, ud.ntb_in_max);
	ud.tx_busy = true;
	ud_start_trb(EP_TX, UD_TRB_TX, UD_TX, block, TRBCTL_NORMAL);
}

static errno_t
a52u_if_output(ifnet_t ifp, mbuf_t m)
{
	/* Outside ud.lock: bpf takes its own lock. */
	bpf_tap_out(ifp, DLT_EN10MB, m, NULL, 0);
	lck_mtx_lock(ud.lock);
	if (ud.txq_count == UD_TXQ || !ud.configured || ud.data_alt != 1) {
		lck_mtx_unlock(ud.lock);
		mbuf_freem(m);
		ifnet_stat_increment_out(ifp, 0, 0, 1);
		return 0;
	}
	ifnet_stat_increment_out(ifp, 1, (u_int32_t)mbuf_pkthdr_len(m), 0);
	ud.txq[(ud.txq_head + ud.txq_count) % UD_TXQ] = m;
	ud.txq_count++;
	a52u_tx_kick_locked();
	lck_mtx_unlock(ud.lock);
	return 0;
}

/* Link state for configd (SIOCGIFMEDIA and KEV_DL_LINK_ON/OFF), Redmi 0081. */
static void
a52u_link_event(bool up)
{
	if (ud.ifp != NULL) {
		dlil_post_msg(ud.ifp, KEV_DL_SUBCLASS, up ? KEV_DL_LINK_ON : KEV_DL_LINK_OFF, NULL, 0, FALSE);
	}
}

static errno_t
a52u_if_ioctl(ifnet_t ifp, unsigned long cmd, void *data)
{
	bool up = ud.configured && ud.data_alt == 1;

	switch (cmd) {
	case SIOCGIFMEDIA32:
	case SIOCGIFMEDIA64: {
		struct ifmediareq *ifmr = (struct ifmediareq *)data;
		user_addr_t list = (cmd == SIOCGIFMEDIA64) ?
		    ((struct ifmediareq64 *)ifmr)->ifmu_ulist :
		    CAST_USER_ADDR_T(((struct ifmediareq32 *)ifmr)->ifmu_ulist);
		int media = IFM_ETHER | IFM_AUTO;
		ifmr->ifm_current = media;
		ifmr->ifm_active = up ? (IFM_ETHER | IFM_1000_T | IFM_FDX) : media;
		ifmr->ifm_mask = 0;
		ifmr->ifm_status = IFM_AVALID | (up ? IFM_ACTIVE : 0);
		if (list != USER_ADDR_NULL && ifmr->ifm_count > 0) {
			ifmr->ifm_count = 1;
			return copyout(&media, list, sizeof(media));
		}
		ifmr->ifm_count = 1;
		return 0;
	}
	case SIOCSIFADDR:
	case SIOCAIFADDR:
		ifnet_set_flags(ifp, IFF_UP, IFF_UP);
		return 0;
	case SIOCSIFFLAGS:
	case SIOCADDMULTI:
	case SIOCDELMULTI:
		return 0;
	default:
		return EOPNOTSUPP;
	}
}

static void
a52u_if_detach(ifnet_t ifp __unused)
{
}

static void
a52u_sin(struct sockaddr_in *a, uint32_t host_order)
{
	bzero(a, sizeof(*a));
	a->sin_len = sizeof(*a);
	a->sin_family = AF_INET;
	a->sin_addr.s_addr = htonl(host_order);
}

/* ue0 with ud.ip/24 (default 192.168.137.2, Windows ICS) and a default route via ud.gw. */
static void
a52u_if_create(void)
{
	struct ifnet_init_eparams init;
	lck_grp_t *grp = lck_grp_alloc_init("a52q_usb", LCK_GRP_ATTR_NULL);
	int route = 1;

	ud.lock = lck_mtx_alloc_init(grp, LCK_ATTR_NULL);
	bzero(&init, sizeof(init));
	init.ver = IFNET_INIT_CURRENT_VERSION;
	init.len = sizeof(init);
	init.flags = IFNET_INIT_LEGACY;
	init.uniqueid = "a52q-usb-ncm";
	init.uniqueid_len = sizeof("a52q-usb-ncm") - 1;
	init.name = "ue";
	init.unit = 0;
	init.family = IFNET_FAMILY_ETHERNET;
	init.type = IFT_ETHER;
	init.output = a52u_if_output;
	init.demux = ether_demux;
	init.add_proto = ether_add_proto;
	init.del_proto = ether_del_proto;
	init.check_multi = ether_check_multi;
	init.framer_extended = ether_frameout_extended;
	init.ioctl = a52u_if_ioctl;
	init.detach = a52u_if_detach;
	init.broadcast_addr = etherbroadcastaddr;
	init.broadcast_len = ETHER_ADDR_LEN;
	if (ifnet_allocate_extended(&init, &ud.ifp) != 0) {
		printf("A52Q USB: ifnet_allocate failed\n");
		ud.ifp = NULL;
		return;
	}
	ifnet_set_addrlen(ud.ifp, ETHER_ADDR_LEN);
	ifnet_set_hdrlen(ud.ifp, sizeof(struct ether_header));
	ifnet_set_mtu(ud.ifp, ETHERMTU);
	ifnet_set_baudrate(ud.ifp, 480000000);
	ifnet_set_flags(ud.ifp, IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST, 0xffff);
	if (ifnet_attach(ud.ifp, NULL) != 0) {
		printf("A52Q USB: ifnet_attach failed\n");
		ud.ifp = NULL;
		return;
	}
	ifnet_set_lladdr(ud.ifp, a52n_phone_mac, ETHER_ADDR_LEN);
	/*
	 * V86r2 unified log: IPConfiguration (Manual) probes its address through BPF and logged
	 * "arp_client_open_fd: bpf_setif(ue0) failed: Device not configured (6)" forever, so it
	 * never published the service and apps saw "No network route". Ethernet drivers attach
	 * BPF themselves (IONetworkingFamily does); dlil does not tap legacy interfaces.
	 */
	bpfattach(ud.ifp, DLT_EN10MB, sizeof(struct ether_header));

	errno_t err = proto_plumb(PF_INET, ud.ifp);
	socket_t so = NULL;
	if (err == 0) {
		err = sock_socket(PF_INET, SOCK_DGRAM, 0, NULL, NULL, &so);
	}
	if (err == 0) {
		struct ifaliasreq ifra;
		bzero(&ifra, sizeof(ifra));
		snprintf(ifra.ifra_name, sizeof(ifra.ifra_name), "ue0");
		a52u_sin((struct sockaddr_in *)&ifra.ifra_addr, ud.ip);
		a52u_sin((struct sockaddr_in *)&ifra.ifra_mask, 0xffffff00u);
		a52u_sin((struct sockaddr_in *)&ifra.ifra_broadaddr, ud.ip | 0xffu);
		err = sock_ioctl(so, SIOCAIFADDR, &ifra);
		sock_close(so);
	}
	ifnet_set_flags(ud.ifp, IFF_UP | IFF_RUNNING, IFF_UP | IFF_RUNNING);
	printf("A52Q USB: ue0 %u.%u.%u.%u/24 %s (err %d)\n", ud.ip >> 24, (ud.ip >> 16) & 0xff,
	    (ud.ip >> 8) & 0xff, ud.ip & 0xff, err ? "NOT configured" : "up", err);
	(void)PE_parse_boot_argn("a52qusbroute", &route, sizeof(route));
	if (err == 0 && route) {
		struct sockaddr_in dst, gw, mask;
		a52u_sin(&dst, 0);
		a52u_sin(&gw, ud.gw);
		a52u_sin(&mask, 0);
		int rerr = rtrequest(RTM_ADD, (struct sockaddr *)&dst, (struct sockaddr *)&gw,
		    (struct sockaddr *)&mask, RTF_UP | RTF_GATEWAY | RTF_STATIC, NULL);
		printf("A52Q USB: default route via %u.%u.%u.%u: %d\n", ud.gw >> 24, (ud.gw >> 16) & 0xff,
		    (ud.gw >> 8) & 0xff, ud.gw & 0xff, rerr);
	}
}

/* ---- events ---- */

static void
ud_event(uint32_t ev)
{
	if (ev & 1) {                   /* device event */
		uint32_t type = (ev >> 8) & 0xf;
		if (type == 1) {        /* USB reset */
			dwc_wr(DCFG, dwc_rd(DCFG) & ~(0x7fu << 3));
			printf("A52Q USB: bus reset\n");
		} else if (type == 2) { /* connect done: ep0 max packet 64 (modify) */
			uint32_t speed = dwc_rd(DSTS) & 7;
			ud_epcmd(0, DEPCMD_SETEPCONFIG, (0u << 1) | (64u << 3) | (2u << 30),
			    (1u << 8) | (1u << 10) | (0u << 25), 0);
			ud_epcmd(1, DEPCMD_SETEPCONFIG, (0u << 1) | (64u << 3) | (2u << 30),
			    (1u << 8) | (1u << 10) | (1u << 25), 0);
			printf("A52Q USB: connected, speed %u\n", speed);
		} else if (type == 0) {
			printf("A52Q USB: disconnect\n");
		}
		return;
	}
	unsigned ep = (ev >> 1) & 0x1f;
	unsigned type = (ev >> 6) & 0xf;
	unsigned status = (ev >> 12) & 0xf;

	if (ep == EP_RX && type == 1) {
		a52u_rx_done();
		return;
	}
	if (ep == EP_TX && type == 1) {
		lck_mtx_lock(ud.lock);
		ud.tx_busy = false;
		a52u_tx_kick_locked();
		lck_mtx_unlock(ud.lock);
		return;
	}
	if (ep == EP_INT && type == 1) {
		if (ud.notify_connect) {
			ud_notify_connected();
		}
		return;
	}
	if (ep > 1) {
		return;
	}
	/* Control transfers (Linux dwc3 ep0.c state machine). */
	if (type == 1) {                /* XferComplete */
		switch (ud.state) {
		case EP0_SETUP:
			ud_sync(UD_SETUP, 8);
			ud_setup();
			break;
		case EP0_DATA:
			if (!ud.data_in && ud.out_req) {
				ud_class_out_done();
			}
			ud.state = EP0_WAIT_STATUS3;
			break;
		case EP0_STATUS:
			ud_start_setup();
			break;
		default:
			break;
		}
		return;
	}
	if (type == 3 && status == 2) { /* XferNotReady, control status phase */
		if (ud.state == EP0_WAIT_STATUS2 || ud.state == EP0_WAIT_STATUS3) {
			uint32_t ctl = ud.state == EP0_WAIT_STATUS3 ? TRBCTL_STATUS3 : TRBCTL_STATUS2;
			ud.state = EP0_STATUS;
			ud_start(ep, UD_DATA, 0, ctl);
		}
	}
}

static void
a52u_poll(void)
{
	uint32_t ticks = 0;
	for (;;) {
		uint32_t count = dwc_rd(GEVNTCOUNT) & 0xffff;
		if (count) {
			ud_sync(UD_EVT, UD_EVT_SIZE);
			for (uint32_t done = 0; done < count; done += 4) {
				uint32_t ev = *(volatile uint32_t *)(ud.dma + UD_EVT + ud.evt_pos);
				ud.evt_pos = (ud.evt_pos + 4) % UD_EVT_SIZE;
				if (ud.events++ < 300) {
					printf("A52Q USB: event 0x%08x\n", ev);
				}
				ud_event(ev);
			}
			dwc_wr(GEVNTCOUNT, count);
		}
		if ((++ticks % 30000) == 0) {
			printf("A52Q USB: ue0 alt %u rx %llu frames/%llu NTBs (bad %llu) tx %llu frames\n",
			    ud.data_alt, ud.rx_frames, ud.rx_ntbs, ud.rx_bad, ud.tx_frames);
		}
		ud_sleep_ms(1);
	}
}

/*
 * Live kernel console over the link: every 200 ms the new part of the
 * kernel message buffer goes as UDP to the gateway, port 5140. Starts with
 * what the buffer holds. Nothing here may print (it would feed itself).
 */
static void
a52u_log_thread(void *arg __unused, wait_result_t wr __unused)
{
	static char chunk[1400];
	socket_t so = NULL;
	struct sockaddr_in to;
	struct msgbuf *mb = msgbufp;
	int pos;

	if (mb == NULL || mb->msg_magic != MSG_MAGIC || mb->msg_size <= 0) {
		return;
	}
	pos = mb->msg_bufx;             /* oldest byte once the ring has wrapped */
	if (pos < 0 || pos >= mb->msg_size || mb->msg_bufc[pos] == 0) {
		pos = 0;
	}
	a52u_sin(&to, ud.gw);
	to.sin_port = htons(5140);
	for (;;) {
		ud_sleep_ms(200);
		if (!ud.configured || ud.data_alt != 1) {
			continue;
		}
		if (so == NULL && sock_socket(PF_INET, SOCK_DGRAM, IPPROTO_UDP, NULL, NULL, &so) != 0) {
			so = NULL;
			continue;
		}
		int end = mb->msg_bufx;
		while (pos != end && end >= 0 && end < mb->msg_size) {
			uint32_t n = 0;
			while (pos != end && n < sizeof(chunk)) {
				chunk[n++] = mb->msg_bufc[pos];
				pos = (pos + 1) % mb->msg_size;
			}
			struct iovec iov = { .iov_base = chunk, .iov_len = n };
			struct msghdr msg = {
				.msg_name = &to, .msg_namelen = sizeof(to),
				.msg_iov = &iov, .msg_iovlen = 1,
			};
			size_t sent = 0;
			if (sock_send(so, &msg, 0, &sent) != 0) {
				break;          /* no ARP yet: the rest goes next time */
			}
		}
	}
}

static void
a52u_gadget_start(void)
{
	int i;

	if (kmem_alloc_contig(kernel_map, &ud.dma, UD_SIZE, PAGE_MASK, 0, 0,
	    KMA_DATA | KMA_ZERO | KMA_PERMANENT, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("A52Q USB: no DMA memory\n");
		return;
	}
	ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)ud.dma);
	if (!pn) {
		return;
	}
	ud.dma_pa = ptoa_64(pn);
	ud.ntb_in_max = A52N_NTB_MAX;
	a52u_if_create();
	if (ud.lock == NULL) {
		return;
	}

	/* Device controller soft reset. */
	dwc_wr(DCTL, DCTL_CSFTRST);
	for (i = 0; i < 500 && (dwc_rd(DCTL) & DCTL_CSFTRST); i++) {
		delay(1000);
	}
	printf("A52Q USB: soft reset %s after %d ms, GCTL 0x%08x DCFG 0x%08x\n",
	    (dwc_rd(DCTL) & DCTL_CSFTRST) ? "STUCK" : "done", i, dwc_rd(GCTL), dwc_rd(DCFG));
	if (dwc_rd(DCTL) & DCTL_CSFTRST) {
		return;
	}
	dwc_wr(GEVNTADRLO, (uint32_t)(ud.dma_pa + UD_EVT));
	dwc_wr(GEVNTADRHI, (uint32_t)((ud.dma_pa + UD_EVT) >> 32));
	dwc_wr(GEVNTSIZ, (1u << 31) | UD_EVT_SIZE);     /* interrupt masked: polled */
	dwc_wr(GEVNTCOUNT, dwc_rd(GEVNTCOUNT) & 0xffff);
	ud.evt_pos = 0;
	dwc_wr(DCFG, dwc_rd(DCFG) & ~(7u | (0x7fu << 3)));      /* high speed, address 0 */
	dwc_wr(DEVTEN, 0x7);            /* disconnect, USB reset, connect done */
	if (ud_epcmd(0, DEPCMD_DEPSTARTCFG, 0, 0, 0) ||
	    ud_epcmd(0, DEPCMD_SETEPCONFIG, (0u << 1) | (512u << 3), (1u << 8) | (1u << 10) | (0u << 25), 0) ||
	    ud_epcmd(0, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) ||
	    ud_epcmd(1, DEPCMD_SETEPCONFIG, (0u << 1) | (512u << 3), (1u << 8) | (1u << 10) | (1u << 25), 0) ||
	    ud_epcmd(1, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0)) {
		printf("A52Q USB: endpoint 0 setup failed\n");
		return;
	}
	dwc_wr(DALEPENA, 0x3);
	ud_start_setup();

	/* VBUS session forced in the Qualcomm wrapper (Redmi 0074). */
	vm_offset_t qs = ml_io_map(QSCRATCH_PA, 0x100);
	if (qs != 0) {
		uint32_t hs = usb_rd(qs, QSCRATCH_HS_PHY_CTRL), ss = usb_rd(qs, QSCRATCH_SS_PHY_CTRL);
		usb_wr(qs, QSCRATCH_HS_PHY_CTRL, hs | UTMI_OTG_VBUS_VALID | SW_SESSVLD_SEL);
		usb_wr(qs, QSCRATCH_SS_PHY_CTRL, ss | LANE0_PWR_PRESENT);
		printf("A52Q USB: VBUS override HS_PHY_CTRL 0x%08x->0x%08x SS_PHY_CTRL 0x%08x->0x%08x\n",
		    hs, usb_rd(qs, QSCRATCH_HS_PHY_CTRL), ss, usb_rd(qs, QSCRATCH_SS_PHY_CTRL));
	}
	dwc_wr(DCTL, dwc_rd(DCTL) | DCTL_RUN_STOP);
	for (i = 0; i < 500 && (dwc_rd(DSTS) & DSTS_DEVCTRLHLT); i++) {
		delay(1000);
	}
	printf("A52Q USB: running (DSTS 0x%08x after %d ms), DMA at 0x%llx\n", dwc_rd(DSTS), i, ud.dma_pa);

	int livelog = 1;
	thread_t thread;
	(void)PE_parse_boot_argn("a52qusblog", &livelog, sizeof(livelog));
	if (livelog && ud.ifp != NULL && kernel_thread_start(a52u_log_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
	a52u_poll();
}

static void
a52u_main(void *arg __unused, wait_result_t wr __unused)
{
	int mode = 2, delay_s = 3;

	(void)PE_parse_boot_argn("a52qusb", &mode, sizeof(mode));
	(void)PE_parse_boot_argn("a52qusbdelay", &delay_s, sizeof(delay_s));
	ud.ip = 0xc0a88902u;            /* 192.168.137.2 */
	ud.gw = 0xc0a88901u;            /* 192.168.137.1: Windows ICS */
	(void)PE_parse_boot_argn("a52qusbip", &ud.ip, sizeof(ud.ip));
	(void)PE_parse_boot_argn("a52qusbgw", &ud.gw, sizeof(ud.gw));
	/* The ifnet needs the network stack (net_init_run precedes the root mount). */
	while (rootvnode == NULL) {
		ud_sleep_ms(100);
	}
	ud_sleep_ms((unsigned)(delay_s > 0 ? delay_s : 0) * 1000u);
	printf("A52Q USB: start (a52qusb=%d)\n", mode);
	if (!a52u_power()) {
		printf("A52Q USB: controller not usable\n");
		return;
	}
	if (mode >= 2) {
		a52u_gadget_start();
	}
}

void
a52q_usb_init(void)
{
	int mode = 2;
	thread_t thread;

	(void)PE_parse_boot_argn("a52qusb", &mode, sizeof(mode));
	if (mode <= 0) {
		printf("A52Q USB: disabled (a52qusb=0)\n");
		return;
	}
	if (kernel_thread_start(a52u_main, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

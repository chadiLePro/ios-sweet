/* Optional CPU surface adapter. Existing a52q_display.c stays unchanged.
 * No DSI/panel setup, clocks, resets, SMMU or reserved-RAM changes.
 */
#if defined(ARM64_BOARD_CONFIG_A52Q)
#include <sys/param.h>
#include <sys/systm.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <machine/machine_routines.h>
#include <kern/thread.h>
#include <kern/cpu_number.h>
#include <kern/recount.h>
#include <vm/pmap.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <libkern/libkern.h>
#include "a52q_ui_profile.h"
#include "a52q_ui_bridge.h"
#include "a52q_fb_console.h"
extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);
static volatile uint32_t *a52ui_regs[13];
static volatile uint32_t *a52ui_frame;
/* V88: second (Normal non-cacheable, write-combining) mapping of the same panel
 * memory; userland already maps this surface kIOMapWriteCombineCache (V75). */
static uintptr_t a52ui_frame_wc;
static uint64_t a52ui_fb_pa, a52ui_fb_len;
static int a52ui_fast;
static uint64_t a52perf_comp_n, a52perf_comp_ns, a52perf_comp_max;
static uint64_t a52perf_push_n, a52perf_push_ns, a52perf_push_max, a52perf_rows;
static int a52ui_state, a52ui_busy;
static unsigned a52ui_frames;
static uint64_t a52ui_nonce;
static unsigned a52ui_sequence;
static uint64_t a52ui_heartbeat_deadline;
static char a52ui_latest[6][240];
static unsigned a52ui_latest_length[6];
static int a52ui_latest_busy[6];
static unsigned a52ui_printed[6];
extern volatile int a52q_kt_claim; /* a52q_data_proxy.c, V89r23 */

/* Public state only. CRC records supplement ordinary pstore text; after full
 * the fixed slots retain the latest record without changing its header. */
void a52q_ui_observe(unsigned slot,const char *payload)
{
    if (!a52ui_nonce || slot>=6 || !payload) return;
    char body[208],line[240];
    unsigned sequence=__atomic_add_fetch(&a52ui_sequence,1,__ATOMIC_RELAXED);
    int n=snprintf(body,sizeof(body),"%016llx/%08x/%02x/%.168s",
        (unsigned long long)a52ui_nonce,sequence,slot,payload);
    if (n<=0 || (unsigned)n>=sizeof(body)) return;
    for (int i=0;i<n;i++) if ((unsigned char)body[i]<32 || (unsigned char)body[i]>126) body[i]='?';
    uint32_t crc=0xffffffffU;
    for (int i=0;i<n;i++) {
        crc^=(uint8_t)body[i];
        for (unsigned j=0;j<8;j++) crc=(crc>>1)^(0xedb88320U&(0U-(crc&1)));
    }
    n=snprintf(line,sizeof(line),"A52OBS1 %s %08x\n",body,crc^0xffffffffU);
    if (n<=0 || (unsigned)n>=sizeof(line)) return;
    int expected=0;
    if (__atomic_compare_exchange_n(&a52ui_latest_busy[slot],&expected,1,0,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) {
        memcpy(a52ui_latest[slot],line,(unsigned)n);
        a52ui_latest_length[slot]=(unsigned)n;
        __atomic_store_n(&a52ui_latest_busy[slot],0,__ATOMIC_RELEASE);
    }
    /* V89r23: slots 3/4 carry the kick trace once it is armed; V89r25: slot 2 the display checkpoints; V89r26: slot 5 the GPU client steps. */
    if (!(__atomic_load_n(&a52q_kt_claim,__ATOMIC_ACQUIRE) && slot>=2))
        a52q_early_critical(line,(unsigned)n,slot);
    /* Retain late transitions through a five-minute trial, not just boot. */
    if (__atomic_fetch_add(&a52ui_printed[slot],1U,__ATOMIC_RELAXED)<256)
        for (unsigned i=0;i<(slot ? 3U : 1U);i++) printf("%s",line);
}

/* V58 command-mode kick, ordered like sde_encoder_phys_cmd: require no
 * pending CTL_FLUSH, flush only the CTL bit (CTL_FLUSH_MASK_CTL, BIT17), then
 * CTL_START, then wait for the flush to latch at the next TE-gated frame.
 * Every other new register access is a read-only status snapshot. */
#define A52Q_UI_CTL_FLUSH_ADDR 0xae02018ULL
#define A52Q_UI_FLUSH_MASK_CTL 0x20000U
enum { A52D_INTR, A52D_INTR2, A52D_FIFO, A52D_ACK, A52D_TIMEOUT, A52D_LANE,
    A52D_CLK, A52D_SWSTAT, A52D_UBWC, A52D_FETCH, A52D_COUNT };
static const uint64_t a52ui_diag_address[A52D_COUNT] = {
    0xae01014ULL, /* MDP top INTR_STATUS: BIT26 INTF_1 underrun, BIT8 PP0 done */
    0xae0100cULL, /* MDP top INTR2_STATUS */
    0xae9400cULL, /* DSI_FIFO_STATUS */
    0xae94068ULL, /* DSI_ACK_ERR_STATUS */
    0xae940c0ULL, /* DSI_TIMEOUT_STATUS */
    0xae940a8ULL, /* DSI_LANE_STATUS */
    0xae94120ULL, /* DSI_CLK_STATUS */
    0xae05070ULL, /* SSPP VIG0 SRC_ADDR_SW_STATUS */
    0xae05138ULL, /* SSPP VIG0 UBWC_ERROR_STATUS */
    0xae05048ULL, /* SSPP VIG0 FETCH_CONFIG */
};
static volatile uint32_t *a52ui_flush_reg;
static volatile uint32_t *a52ui_diag[A52D_COUNT];
static unsigned a52ui_kicks;
/* V59: V58 showed DSI_FIFO_STATUS CMD_MDP_FIFO_UNDERFLOW (0x80) plus HS FIFO
 * underflow on all four lanes, and DSI_STATUS stuck at 5 (MDP stream busy).
 * Before any kick, snapshot (read-only) the DSI command-mode configuration and
 * the SC7180-family dispcc MDP/byte/pixel clock RCGs, branches and PLL0. Per
 * kick: clear only the sticky FIFO error bits (write-1-to-clear, as the vendor
 * dsi_ctrl_hw_cmn_clear_error_status does) and time the transfer. */
#define A52Q_UI_DSI_FIFO_ERRORS 0xcccc4489U
static const uint64_t a52ui_cfg_address[] = {
    0xae94040ULL, 0xae94044ULL, 0xae94058ULL, 0xae9405cULL, /* CMD_CFG0/1, STREAM0 CTRL/TOTAL */
    0xae94084ULL, 0xae94194ULL, 0xae941b8ULL,               /* TRIG_CTRL, MDP_IDLE_CTRL, MDP_CTRL2 */
    0xaf020c8ULL, 0xaf020ccULL, 0xaf0200cULL,               /* MDP clk: CMD_RCGR, CFG, CBCR */
    0xaf02110ULL, 0xaf02114ULL, 0xaf02028ULL,               /* byte0 clk: CMD_RCGR, CFG, CBCR */
    0xaf02098ULL, 0xaf0209cULL, 0xaf020a0ULL, 0xaf020a4ULL, 0xaf020a8ULL, /* pclk0: CMD, CFG, M, N, D */
    0xaf00000ULL, 0xaf00004ULL, 0xaf0000cULL, 0xaf00038ULL, /* PLL0 MODE, L, USER_CTL, FRAC */
};
#define A52Q_UI_CFG_COUNT (sizeof(a52ui_cfg_address)/sizeof(a52ui_cfg_address[0]))
/* V60: V59 showed DSI_STATUS toggling 0/5 during the logo with no kick from
 * us (bootloader pingpong auto-refresh keeps re-sending the splash buffer),
 * and the first manual START after that wedged DSI at 5 with MDP/lane FIFO
 * underflow. The vendor driver never manually kicks an auto-refreshing
 * pipe. Pingpong (SC7180 catalog pingpong_0 = MDP 0xae01000 + 0x70000):
 * TEAR_CHECK_EN +0x00, SYNC_CONFIG_VSYNC +0x04, LINE_COUNT +0x2c,
 * AUTOREFRESH_CONFIG +0x30 (BIT31 enable, [15:0] frame interval). */
#define A52Q_UI_PP_AUTOREFRESH_EN 0x80000000U
enum { A52P_TE, A52P_VSYNC, A52P_LINE, A52P_AUTO, A52P_COUNT };
static const uint64_t a52ui_pp_address[2][A52P_COUNT] = {
    { 0xae71000ULL, 0xae71004ULL, 0xae7102cULL, 0xae71030ULL }, /* pingpong_0 */
    { 0xae71800ULL, 0xae71804ULL, 0xae7182cULL, 0xae71830ULL }, /* pingpong_1 */
};
static volatile uint32_t *a52ui_pp[2][A52P_COUNT];
static unsigned a52ui_pushes;
/* V61: V60 read every pingpong_0/1 register as 0, so the auto-refresh path
 * never ran. On this DPU generation tear check / auto-refresh may live in
 * INTF_1 (catalog intf_1 = MDP 0xae01000 + 0x6a800): INTF_TEAR_TEAR_CHECK_EN
 * +0x280, SYNC_CONFIG_VSYNC +0x284, LINE_COUNT +0x2a8, AUTOREFRESH_CONFIG
 * +0x2b4 (read-only here). Policy: after the logo kick, never write
 * CTL_FLUSH/CTL_START; the logo phase proves the panel is refreshed without
 * our kicks (DSI_STATUS toggles 0/5). Set a52ui_kick_after_logo=1 to
 * restore the V59 kick (host harness only). */
static const uint64_t a52ui_intf_tear_address[A52P_COUNT] = {
    0xae6ba80ULL, 0xae6ba84ULL, 0xae6baa8ULL, 0xae6bab4ULL,
};
static volatile uint32_t *a52ui_intf_tear[A52P_COUNT];
static int a52ui_kick_after_logo;
static uint32_t a52ui_intf_read(unsigned reg);
static uint32_t a52ui_pp_read(unsigned pp,unsigned reg);
static int a52ui_autorefresh_active(void);
static void a52ui_push_report(uint32_t autorefresh,uint32_t line_before,uint32_t dsi_before);
static int a52ui_cfg_dumped;
static void a52ui_dump_config(void);
static uint32_t a52ui_clear_fifo_errors(void);
static void a52ui_transfer_report(uint32_t fifo_before,uint32_t fifo_after,int idle,uint64_t elapsed_us,unsigned stop_seen);
static void a52ui_map_kick_registers(void);
static uint32_t a52ui_diag_read(unsigned index);
static void a52ui_kick_report(int flushed,uint32_t pre_flush,uint32_t post_flush,unsigned latched,
    uint32_t pre_intr,uint32_t pre_intr2,uint32_t pre_dsi);

static void a52ui_map_kick_registers(void)
{
    a52ui_flush_reg=(volatile uint32_t *)ml_io_map(A52Q_UI_CTL_FLUSH_ADDR,4);
    for (unsigned i=0;i<A52D_COUNT;i++)
        a52ui_diag[i]=(volatile uint32_t *)ml_io_map(a52ui_diag_address[i],4);
}
static uint32_t a52ui_pp_read(unsigned pp,unsigned reg)
{
    return pp<2 && reg<A52P_COUNT && a52ui_pp[pp][reg] ? *a52ui_pp[pp][reg] : 0xdeadbeefU;
}
static uint32_t a52ui_intf_read(unsigned reg)
{
    return reg<A52P_COUNT && a52ui_intf_tear[reg] ? *a52ui_intf_tear[reg] : 0xdeadbeefU;
}
static int a52ui_autorefresh_active(void)
{
    /* Unmapped (0xdeadbeef) must not count as enabled. */
    if (a52ui_pp[0][A52P_AUTO] && (*a52ui_pp[0][A52P_AUTO]&A52Q_UI_PP_AUTOREFRESH_EN)) return 1;
    if (a52ui_intf_tear[A52P_AUTO] && (*a52ui_intf_tear[A52P_AUTO]&A52Q_UI_PP_AUTOREFRESH_EN)) return 1;
    return a52ui_frames && !a52ui_kick_after_logo;
}
static void a52ui_push_report(uint32_t autorefresh,uint32_t line_before,uint32_t dsi_before)
{
    unsigned n=++a52ui_pushes;
    if (n>16 && (n&(n-1))) return;
    char body[168];
    snprintf(body,sizeof(body),"push n=%u ar=%08x line=%08x>%08x dsi=%08x>%08x fifo=%08x iar=%08x il=%08x",
        n,autorefresh,line_before,a52ui_pp_read(0,A52P_LINE),dsi_before,*a52ui_regs[6],a52ui_diag_read(A52D_FIFO),
        a52ui_intf_read(A52P_AUTO),a52ui_intf_read(A52P_LINE));
    a52q_ui_observe(0,body);
}
static void a52ui_dump_config(void)
{
    if (__atomic_exchange_n(&a52ui_cfg_dumped,1,__ATOMIC_ACQ_REL)) return;
    for (unsigned pp=0;pp<2;pp++)
        for (unsigned reg=0;reg<A52P_COUNT;reg++)
            a52ui_pp[pp][reg]=(volatile uint32_t *)ml_io_map(a52ui_pp_address[pp][reg],4);
    {
        char body[168];
        uint32_t line0=a52ui_pp_read(0,A52P_LINE);
        snprintf(body,sizeof(body),"pp0 te=%08x vs=%08x line=%08x>%08x ar=%08x pp1 te=%08x vs=%08x ar=%08x",
            a52ui_pp_read(0,A52P_TE),a52ui_pp_read(0,A52P_VSYNC),line0,a52ui_pp_read(0,A52P_LINE),
            a52ui_pp_read(0,A52P_AUTO),a52ui_pp_read(1,A52P_TE),a52ui_pp_read(1,A52P_VSYNC),a52ui_pp_read(1,A52P_AUTO));
        a52q_ui_observe(0,body);
        for (unsigned reg=0;reg<A52P_COUNT;reg++)
            a52ui_intf_tear[reg]=(volatile uint32_t *)ml_io_map(a52ui_intf_tear_address[reg],4);
        uint32_t il0=a52ui_intf_read(A52P_LINE);
        snprintf(body,sizeof(body),"intf1 te=%08x vs=%08x line=%08x>%08x ar=%08x",
            a52ui_intf_read(A52P_TE),a52ui_intf_read(A52P_VSYNC),il0,a52ui_intf_read(A52P_LINE),a52ui_intf_read(A52P_AUTO));
        a52q_ui_observe(0,body);
    }
    uint32_t v[A52Q_UI_CFG_COUNT];
    for (unsigned i=0;i<A52Q_UI_CFG_COUNT;i++) {
        volatile uint32_t *r=(volatile uint32_t *)ml_io_map(a52ui_cfg_address[i],4);
        v[i]=r ? *r : 0xdeadbeefU;
    }
    char body[168];
    snprintf(body,sizeof(body),"dsicfg c0=%08x c1=%08x s0c=%08x s0t=%08x trig=%08x idle=%08x c2=%08x fifo=%08x clk=%08x",
        v[0],v[1],v[2],v[3],v[4],v[5],v[6],a52ui_diag_read(A52D_FIFO),a52ui_diag_read(A52D_CLK));
    a52q_ui_observe(0,body);
    snprintf(body,sizeof(body),"dispcc mdp=%08x/%08x/%08x byte=%08x/%08x/%08x pclk=%08x/%08x/%08x/%08x/%08x",
        v[7],v[8],v[9],v[10],v[11],v[12],v[13],v[14],v[15],v[16],v[17]);
    a52q_ui_observe(0,body);
    snprintf(body,sizeof(body),"pll0 mode=%08x l=%08x uctl=%08x frac=%08x",v[18],v[19],v[20],v[21]);
    a52q_ui_observe(0,body);
}
static uint32_t a52ui_clear_fifo_errors(void)
{
    if (!a52ui_diag[A52D_FIFO]) return 0xdeadbeefU;
    uint32_t sticky=*a52ui_diag[A52D_FIFO]&A52Q_UI_DSI_FIFO_ERRORS;
    if (sticky) {
        *a52ui_diag[A52D_FIFO]=sticky;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    return *a52ui_diag[A52D_FIFO];
}
static void a52ui_transfer_report(uint32_t fifo_before,uint32_t fifo_after,int idle,uint64_t elapsed_us,unsigned stop_seen)
{
    unsigned n=a52ui_kicks;
    if (n>16 && (n&(n-1))) return;
    char body[168];
    snprintf(body,sizeof(body),"xfer n=%u idle=%d us=%llu fifo=%08x>%08x lanes_active=%u dsi=%08x lane=%08x",
        n,idle,(unsigned long long)elapsed_us,fifo_before,fifo_after,stop_seen,*a52ui_regs[6],a52ui_diag_read(A52D_LANE));
    a52q_ui_observe(0,body);
}
static uint32_t a52ui_diag_read(unsigned index)
{
    return index<A52D_COUNT && a52ui_diag[index] ? *a52ui_diag[index] : 0xdeadbeefU;
}
static void a52ui_kick_report(int flushed,uint32_t pre_flush,uint32_t post_flush,unsigned latched,
    uint32_t pre_intr,uint32_t pre_intr2,uint32_t pre_dsi)
{
    unsigned n=++a52ui_kicks;
    if (n>16 && (n&(n-1))) return;
    char body[168];
    snprintf(body,sizeof(body),"kick n=%u fl=%d pre=%08x post=%08x lat=%u i=%08x>%08x i2=%08x>%08x d=%08x>%08x",
        n,flushed,pre_flush,post_flush,latched,pre_intr,a52ui_diag_read(A52D_INTR),
        pre_intr2,a52ui_diag_read(A52D_INTR2),pre_dsi,*a52ui_regs[6]);
    a52q_ui_observe(0,body);
    snprintf(body,sizeof(body),"kstat n=%u fifo=%08x ack=%08x to=%08x lane=%08x clk=%08x sw=%08x ub=%08x fc=%08x",
        n,a52ui_diag_read(A52D_FIFO),a52ui_diag_read(A52D_ACK),a52ui_diag_read(A52D_TIMEOUT),
        a52ui_diag_read(A52D_LANE),a52ui_diag_read(A52D_CLK),a52ui_diag_read(A52D_SWSTAT),
        a52ui_diag_read(A52D_UBWC),a52ui_diag_read(A52D_FETCH));
    a52q_ui_observe(0,body);
}

static int a52ui_pipe_dumped;
static void a52q_ui_dump_pipe(void)
{
    if (__atomic_exchange_n(&a52ui_pipe_dumped, 1, __ATOMIC_ACQ_REL)) return;
    static const uint64_t addr[] = { 0xae05004ULL, 0xae05008ULL, 0xae0500cULL, 0xae05010ULL };
    for (unsigned i = 0; i < 4; i++) {
        volatile uint32_t *r = (volatile uint32_t *)ml_io_map(addr[i], 4);
        if (r) printf("A52PIPE %llx=%08x\n", (unsigned long long)addr[i], *r);
    }
}

static void a52meas_tick(void);
void a52q_ui_heartbeat(unsigned poweroff)
{
    a52meas_tick();
    a52q_ui_dump_pipe();
    /* Called only by the framebuffer workloop, every5s. Reads only the same
     * mapped registers and64 bounded framebuffer samples; no device writes. */
    if (mach_absolute_time()<a52ui_heartbeat_deadline) return;
    nanoseconds_to_deadline(5000*NSEC_PER_MSEC,&a52ui_heartbeat_deadline);
    /* Repeat last matching/open/selector results into late slots, even when
     * the corresponding service operation happened before the log filled. */
    for (unsigned slot=1;slot<6;slot++) {
        int expected=0;char line[240];unsigned length=0;
        if (__atomic_compare_exchange_n(&a52ui_latest_busy[slot],&expected,1,0,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) {
            length=a52ui_latest_length[slot];
            if (length) memcpy(line,a52ui_latest[slot],length);
            __atomic_store_n(&a52ui_latest_busy[slot],0,__ATOMIC_RELEASE);
            if (length && !(__atomic_load_n(&a52q_kt_claim,__ATOMIC_ACQUIRE) && slot>=2))
                a52q_early_critical(line,length,slot);
        }
    }
    int state=__atomic_load_n(&a52ui_state,__ATOMIC_ACQUIRE);
    if (state!=1) {
        char body[64];snprintf(body,sizeof(body),"tick state=%d owner=%d off=%u",
            state,a52q_fb_console_owner(),poweroff);a52q_ui_observe(0,body);return;
    }
    uint32_t hash=2166136261U,first=0;unsigned colour=0;
    for (unsigned i=0;i<64;i++) {
        uint64_t offset=i==63 ? (A52Q_UI_HEIGHT/2)*A52Q_UI_WIDTH+A52Q_UI_WIDTH/2 :
            (uint64_t)i*(A52Q_UI_WIDTH*A52Q_UI_HEIGHT-1)/63;
        uint32_t value=a52ui_frame[offset];
        hash=(hash^value)*16777619U;
        if (value!=0xff000000U && value!=0xffffffffU) {if (!colour) first=value;++colour;}
    }
    char body[168];
    snprintf(body,sizeof(body),"tick state=%d owner=%d off=%u frames=%u dsi=%08x start=%08x sample=%08x colour=%u first=%08x",
        state,a52q_fb_console_owner(),poweroff,a52ui_frames,*a52ui_regs[6],*a52ui_regs[1],hash,colour,first);
    a52q_ui_observe(0,body);
}

static int a52ui_property(DTEntry node, const char *name, void *out, unsigned length)
{
    const void *data; unsigned size;
    if (SecureDTGetProperty(node,name,&data,&size)!=kSuccess || size!=length) return 0;
    memcpy(out,data,length); return 1;
}
static void a52ui_report(unsigned phase)
{
    char body[64];
    int n=snprintf(body,sizeof(body),"%016llx/%02x/%08x",a52ui_nonce,phase,a52ui_frames);
    if (n<=0 || (unsigned)n>=sizeof(body)) return;
    uint32_t crc=0xffffffffU;
    for (int i=0;i<n;i++) {
        crc^=(uint8_t)body[i];
        for (unsigned j=0;j<8;j++) crc=(crc>>1)^(0xedb88320U&(0U-(crc&1)));
    }
    for (unsigned i=0;i<3;i++) printf("A52G1 %s %08x\n",body,crc^0xffffffffU);
}
/* V24 rejected before prepare. Diagnose the existing guards; never relax them.
 * reason 1: profile, 2: register mapping, 3: register value, 4: frame mapping,
 * 5: legacy DSI idle-wait timeout, 6: START completion timeout.
 * Never writes DSI_STATUS to force an idle state.
 * index ff means no individual register; value is a public display register.
 */
static void a52ui_rejection(unsigned reason,unsigned index,uint32_t value)
{
    char body[64];
    int n=snprintf(body,sizeof(body),"%016llx/%02x/%02x/%08x",a52ui_nonce,reason,index,value);
    if (n<=0 || (unsigned)n>=sizeof(body)) return;
    uint32_t crc=0xffffffffU;
    for (int i=0;i<n;i++) {
        crc^=(uint8_t)body[i];
        for (unsigned j=0;j<8;j++) crc=(crc>>1)^(0xedb88320U&(0U-(crc&1)));
    }
    for (unsigned i=0;i<3;i++) printf("A52G2 %s %08x\n",body,crc^0xffffffffU);
}
static int a52ui_guard_read(unsigned index,uint32_t *value)
{
    *value=*a52ui_regs[index];
    /* V27 proves our extra idle wait stalls after START with status5. The
     * earlier visible RGB test used this same status5 and bounded START.
     * Vendor idle-wait is used before dynamic clock changes; we change none.
     * Retain the exact 0/5 status predicate and every configuration pin. */
    return a52q_ui_guard_value_matches(index,*value);
}
static int a52ui_mapping_valid(void)
{
    uintptr_t va=(uintptr_t)a52ui_frame;
    /* Use XNU's wired-mapping translator, which protects PAR_EL1 from IRQs. */
    uint64_t pa0=ml_vtophys(va),pa1=ml_vtophys(va+A52Q_UI_BYTES-1),mair;
    __asm__ volatile("mrs %0, mair_el1" : "=r"(mair));
    printf("A52Q scanout map: pa0=%llx pa1=%llx mair=%llx\n",
        (unsigned long long)pa0,(unsigned long long)pa1,(unsigned long long)mair);
    return pa0==A52Q_UI_PHYS && pa1==A52Q_UI_PHYS+A52Q_UI_BYTES-1;
}
int a52q_ui_framebuffer(uint64_t *phys,uint32_t *w,uint32_t *h,uint32_t *stride)
{
    unsigned reason=1,index=0xff;uint32_t observed=0;
    if (!phys || !w || !h || !stride) return 0;
    if (!a52ui_state) {
        int enable=0,expected=0;
        DTEntry node,chosen,other;
        if (!PE_parse_boot_argn("a52q_ui",&enable,sizeof(enable)) || enable!=1 ||
            SecureDTLookupEntry(NULL,"/a52q-ui-bridge",&node)!=kSuccess ||
            SecureDTLookupEntry(NULL,"/a52q-display-selftest",&other)==kSuccess) return 0;
        if (!__atomic_compare_exchange_n(&a52ui_state,&expected,-1,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return 0;
        uint64_t reg[2],start,base,size; uint32_t geometry[3];
        struct a52q_ui_guard guards[13];
        if (!a52ui_property(node,"nonce",&a52ui_nonce,sizeof(a52ui_nonce)) || !a52ui_nonce ||
            !a52ui_property(node,"reg",reg,sizeof(reg)) ||
            !a52ui_property(node,"geometry",geometry,sizeof(geometry)) ||
            !a52ui_property(node,"guards",guards,sizeof(guards)) ||
            !a52ui_property(node,"start-register",&start,sizeof(start)) ||
            SecureDTLookupEntry(NULL,"/chosen",&chosen)!=kSuccess ||
            !a52ui_property(chosen,"dram-base",&base,sizeof(base)) ||
            !a52ui_property(chosen,"dram-size",&size,sizeof(size)) ||
            !a52q_ui_profile_matches(reg,geometry,guards,start,base,size)) goto reject;
        for (unsigned i=0;i<13;i++) {
            index=i;reason=2;observed=0;
            a52ui_regs[i]=(volatile uint32_t *)ml_io_map(guards[i].address,4);
            if (!a52ui_regs[i]) goto reject;
            reason=3;
            int sampled=a52ui_guard_read(i,&observed);
            if (!sampled) goto reject;
        }
        /* Match the clean XNU RGB probe and the physical IOSurface user mapping:
         * uncached Device memory throughout; no WriteCombine/cache aliases. */
        reason=4;index=0xff;observed=0;
        a52ui_frame=(volatile uint32_t *)ml_io_map_unmappable(reg[0],reg[1],VM_WIMG_IO);
        a52ui_fb_pa=reg[0];a52ui_fb_len=reg[1];
        if (!a52ui_frame) goto reject;
        reason=7;
        if (!a52ui_mapping_valid()) goto reject;
        /* Optional: an unmapped flush register falls back to V57 START-only. */
        a52ui_map_kick_registers();
        a52ui_dump_config();
        __atomic_store_n(&a52ui_state,1,__ATOMIC_RELEASE);
        a52ui_report(0x10);
        a52q_fb_console_start();
    }
    if (__atomic_load_n(&a52ui_state,__ATOMIC_ACQUIRE)!=1) return 0;
    *phys=A52Q_UI_PHYS;*w=A52Q_UI_WIDTH;*h=A52Q_UI_HEIGHT;*stride=A52Q_UI_STRIDE;
    return 1;
reject:
    __atomic_store_n(&a52ui_state,-2,__ATOMIC_RELEASE);
    a52ui_rejection(reason,index,observed);
    a52ui_report(0xe0);return 0;
}
uintptr_t a52q_ui_pixels(void)
{
    return __atomic_load_n(&a52ui_state,__ATOMIC_ACQUIRE)==1 ? (uintptr_t)a52ui_frame : 0;
}
/* V89r34 frame times: time from one swap to the next, <=17, 25, 34, 50, 100 ms, longer
 * (longer is mostly a still screen: iOS only swaps when something changed). */
static uint64_t a52perf_last_swap,a52perf_gap[6];
static unsigned a52perf_gap_slot(uint64_t ns)
{
    static const uint32_t ms[5]={17,25,34,50,100};
    unsigned i=0;
    while (i<5 && ns>ms[i]*1000000ull) i++;
    return i;
}
static uint64_t a52perf_ns(uint64_t t0)
{
    uint64_t ns=0;
    absolutetime_to_nanoseconds(mach_absolute_time()-t0,&ns);
    return ns;
}
static void a52perf_max(uint64_t *slot,uint64_t v)
{
    uint64_t old=__atomic_load_n(slot,__ATOMIC_RELAXED);
    while (v>old && !__atomic_compare_exchange_n(slot,&old,v,0,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) {}
}
/* V89r37 measurements only. Per 30 s window: time from one display tick to the next; for
 * swaps at most 100 ms apart the CPU time of the thread that hands over the frame and of
 * its whole process since the swap before, whether it was on a big core (cpu6-7), and the
 * time from the last tick to the swap. */
extern uint64_t recount_current_thread_time_mach(void);
static uint64_t a52meas_tick_last,a52meas_tick_gap[4],a52meas_tick_max;
static struct { uint64_t n,gap,thread,process,big,late; } a52meas;
static uint64_t a52meas_ns(uint64_t ticks) { uint64_t ns=0; absolutetime_to_nanoseconds(ticks,&ns); return ns; }
static void a52meas_tick(void)                      /* only the display timer calls this */
{
    uint64_t now=mach_absolute_time(),last=__atomic_exchange_n(&a52meas_tick_last,now,__ATOMIC_RELAXED);
    if (!last) return;
    uint64_t ns=a52meas_ns(now-last);
    unsigned i=ns<=18500000ull ? 0 : ns<=25000000ull ? 1 : ns<=35000000ull ? 2 : 3;
    __atomic_fetch_add(&a52meas_tick_gap[i],1,__ATOMIC_RELAXED);
    a52perf_max(&a52meas_tick_max,ns);
}
/* V89r39: the thread that hands over frames and when it last did (a52prof in a52q_data_proxy.c) */
extern void *volatile a52q_draw_thread;
extern volatile uint64_t a52q_draw_at;
static void a52meas_swap(uint64_t gap_ns)
{
    static uint64_t tid,thread0,process0;           /* swaps come from one thread, one at a time */
    struct recount_usage u={0};
    boolean_t on=ml_set_interrupts_enabled(FALSE);
    uint64_t t=recount_current_thread_time_mach();
    recount_current_task_usage(&u);
    int cpu=cpu_number();
    ml_set_interrupts_enabled(on);
    uint64_t p=u.ru_user_time_mach+u.ru_system_time_mach,id=thread_tid(current_thread());
    if (id==tid && gap_ns && gap_ns<=100000000ull && t>=thread0 && p>=process0) {
        uint64_t tick=__atomic_load_n(&a52meas_tick_last,__ATOMIC_RELAXED);
        __atomic_fetch_add(&a52meas.n,1,__ATOMIC_RELAXED);
        __atomic_fetch_add(&a52meas.gap,gap_ns,__ATOMIC_RELAXED);
        __atomic_fetch_add(&a52meas.thread,a52meas_ns(t-thread0),__ATOMIC_RELAXED);
        __atomic_fetch_add(&a52meas.process,a52meas_ns(p-process0),__ATOMIC_RELAXED);
        __atomic_fetch_add(&a52meas.big,cpu>=6,__ATOMIC_RELAXED);
        __atomic_fetch_add(&a52meas.late,tick ? a52perf_ns(tick) : 0,__ATOMIC_RELAXED);
    }
    tid=id;thread0=t;process0=p;
    a52q_draw_thread=(void *)current_thread();a52q_draw_at=mach_absolute_time();
}
uintptr_t a52q_ui_push_base(void)
{
    return __atomic_load_n(&a52ui_fast,__ATOMIC_ACQUIRE) ? a52ui_frame_wc : 0;
}
/* Called once from the A52PERF thread; the Device mapping stays for readback. */
int a52q_ui_set_fast(int on)
{
    if (!on) { __atomic_store_n(&a52ui_fast,0,__ATOMIC_RELEASE); return 0; }
    if (!a52q_ui_pixels() || !a52ui_fb_pa || !a52ui_fb_len) return -1;
    if (!a52ui_frame_wc)
        a52ui_frame_wc=(uintptr_t)ml_io_map_unmappable(a52ui_fb_pa,a52ui_fb_len,VM_WIMG_WCOMB);
    if (!a52ui_frame_wc) return -2;
    __atomic_store_n(&a52ui_fast,1,__ATOMIC_RELEASE);
    return 1;
}
/* V89r35 display timing. DSI_STATUS bit 2: the MDP is sending a picture to the panel. */
int a52q_ui_link_busy(void);
int a52q_ui_link_busy(void)
{
    return a52ui_regs[6] && (*a52ui_regs[6]&4u)!=0;
}
/* Next timer tick at a fixed time instead of 16.7 ms after the work ended; ticks that
 * already passed are skipped. shift moves the ticks later (panel link was busy). */
#define A52UI_TICK_NS 16666667ull
static uint64_t a52ui_tick(uint64_t *due,uint64_t now,uint64_t shift)
{
    uint64_t next=*due+A52UI_TICK_NS+shift;
    if (!*due || next>now+2u*A52UI_TICK_NS) next=now+A52UI_TICK_NS;
    while (next<now+1000000u) next+=A52UI_TICK_NS;
    *due=next;
    return next-now;
}
extern unsigned a52q_gpu_disp(unsigned);
extern uint64_t a52q_gpu_phase_ns(void);
uint32_t a52q_ui_next_tick_us(uint32_t);
uint32_t a52q_ui_next_tick_us(uint32_t fixed_us)
{
    static uint64_t due;                            /* only the display timer calls this */
    uint64_t now=0;
    if (!a52q_gpu_disp(2u)) return fixed_us;
    absolutetime_to_nanoseconds(mach_absolute_time(),&now);
    return (uint32_t)(a52ui_tick(&due,now,a52q_gpu_phase_ns())/1000u);
}
/* The bootloader left INTF_1 auto-refresh at every second panel tick (AUTOREFRESH_CONFIG
 * 0x80000002; Linux dpu_hw_intf.c: BIT31 | frame count). Count the pictures sent and how
 * long each takes. */
struct a52ui_scan { unsigned n,busy,sent; uint64_t us; };
static void a52ui_scan_link(struct a52ui_scan *s)
{
    uint64_t start=mach_absolute_time(),ns=0;
    int was=1;
    *s=(struct a52ui_scan){0};
    while (ns<400000000ull) {
        int busy=a52q_ui_link_busy();
        s->n++;s->busy+=(unsigned)busy;s->sent+=busy && !was;was=busy;
        delay(50);
        absolutetime_to_nanoseconds(mach_absolute_time()-start,&ns);
    }
    s->us=ns/1000u;
}
/* 20..60 pictures a second now, and one fits in half the time with 1.5 ms to spare. */
static int a52ui_scan_fits(const struct a52ui_scan *s)
{
    if (!s->n || s->sent<8u || s->sent>24u) return 0;
    uint64_t each=s->us*s->busy/s->n/s->sent,half=s->us/s->sent/2u;
    return each>=500u && each+1500u<=half;
}
static int a52ui_scan_faster(const struct a52ui_scan *a,const struct a52ui_scan *b)
{
    return (uint64_t)b->sent*a->us*10u>=(uint64_t)a->sent*b->us*17u;
}
/* V89r36: the panel's own 60 Hz mode. The bootloader starts it at 90 Hz (Samsung
 * ss_vrr_init), trial 13 measured that. Values: Samsung ss_dsi_panel_S6E3FC3_AMS646YD04.c
 * __ss_vrr for panel revision D and later (this phone: id 80000A = G) in the packets of
 * samsung,vrr_tx_cmds_revD of the live device tree, between the level 1 key packets.
 * Sent as Linux dsi_host.c does: one packet in memory per DMA, software trigger (TRIG_CTRL
 * is 4 here). The packet lies in the 3 KiB after the picture, inside the reservation and
 * in the 4 KiB page of the last pixels, which the display unit already reads. */
#define A52UI_DCS_OFFSET ((uint32_t)A52Q_UI_STRIDE*A52Q_UI_HEIGHT)
enum { A52C_DMACTRL, A52C_BASE, A52C_LEN, A52C_TRIG, A52C_INTR, A52C_COUNT };
static const uint64_t a52ui_dcs_address[A52C_COUNT] = {
    0xae9403cULL, 0xae94048ULL, 0xae9404cULL, 0xae94090ULL, 0xae94110ULL,
};
static volatile uint32_t *a52ui_dcs[A52C_COUNT];
/* length, bytes: [0] 60 Hz, [1] 90 Hz */
static const uint8_t a52ui_rate[2][10][5] = {
    { {3,0xf0,0x5a,0x5a}, {3,0x60,0x00,0x00}, {4,0xb0,0x00,0x08,0xf2}, {2,0xf2,0x04}, {4,0xb0,0x00,0x2c,0x6a},
      {2,0x6a,0x80}, {4,0xb0,0x00,0x28,0x68}, {2,0x68,0x22}, {2,0xf7,0x0f}, {3,0xf0,0xa5,0xa5} },
    { {3,0xf0,0x5a,0x5a}, {3,0x60,0x00,0x04}, {4,0xb0,0x00,0x08,0xf2}, {2,0xf2,0xb4}, {4,0xb0,0x00,0x2c,0x6a},
      {2,0x6a,0xc0}, {4,0xb0,0x00,0x28,0x68}, {2,0x68,0x02}, {2,0xf7,0x0f}, {3,0xf0,0xa5,0xa5} },
};
/* A DCS long write as the controller reads it: header, payload, 0xff up to a word. */
static unsigned a52ui_dcs_packet(uint32_t *w,const uint8_t *p,unsigned n)
{
    uint8_t b[12];
    unsigned len=(4u+n+3u)&~3u;
    for (unsigned i=0;i<12u;i++) b[i]=i>=4u && i<4u+n ? p[i-4u] : 0xffu;
    b[0]=(uint8_t)n;b[1]=0;b[2]=0x29;b[3]=0xc0;
    for (unsigned i=0;i<len/4u;i++) w[i]=b[4*i]|(uint32_t)b[4*i+1]<<8|(uint32_t)b[4*i+2]<<16|(uint32_t)b[4*i+3]<<24;
    return len;
}
/* Wait for a picture to end, so that the idle time after it is all there. */
static int a52ui_link_gap(void)
{
    int was=0;
    for (unsigned us=0;us<100000u;us+=20u) {
        int busy=a52q_ui_link_busy();
        if (was && !busy) return 1;
        was=busy;
        delay(20);
    }
    return 0;
}
static int a52ui_panel_rate(unsigned which)
{
    extern void a52q_devlog(const char *,...);
    if (which>1u || !a52ui_frame || a52ui_fb_len<A52UI_DCS_OFFSET+16u) return 0;
    for (unsigned i=0;i<A52C_COUNT;i++)
        if (!a52ui_dcs[i] && !(a52ui_dcs[i]=(volatile uint32_t *)ml_io_map(a52ui_dcs_address[i],4))) return 0;
    volatile uint32_t *mem=a52ui_frame+A52UI_DCS_OFFSET/4u;
    uint32_t was=*a52ui_dcs[A52C_DMACTRL];
    unsigned sent=0,us=0;
    if (!a52ui_link_gap()) { a52q_devlog("A52DISP: no gap on the panel link, no command sent\n"); return 0; }
    /* from memory, high speed, not broadcast */
    *a52ui_dcs[A52C_DMACTRL]=(was|0x10000000u)&~0x84000000u;
    for (;sent<10u;sent++) {
        uint32_t w[3]={0};
        unsigned len=a52ui_dcs_packet(w,&a52ui_rate[which][sent][1],a52ui_rate[which][sent][0]);
        if ((*a52ui_regs[6]&6u) && !a52ui_link_gap()) break;
        for (unsigned i=0;i<len/4u;i++) mem[i]=w[i];
        *a52ui_dcs[A52C_INTR]=(*a52ui_dcs[A52C_INTR]&0x02aaaaaau)|1u;  /* clear only DMA done */
        *a52ui_dcs[A52C_BASE]=(uint32_t)A52Q_UI_PHYS+A52UI_DCS_OFFSET;
        *a52ui_dcs[A52C_LEN]=len;
        __asm__ volatile("dsb sy" ::: "memory");
        *a52ui_dcs[A52C_TRIG]=1;
        __asm__ volatile("dsb sy" ::: "memory");
        for (us=0;us<20000u && (!(*a52ui_dcs[A52C_INTR]&1u) || (*a52ui_regs[6]&2u));us+=5u) delay(5);
        if (us>=20000u) break;
    }
    a52q_devlog("A52DISP: panel %u Hz: %u of 10 commands sent, last %u us, dma ctrl %#x intr %#x status %#x fifo %#x ack %#x\n",
        which ? 90u : 60u,sent,us,was,*a52ui_dcs[A52C_INTR],*a52ui_regs[6],a52ui_diag_read(A52D_FIFO),a52ui_diag_read(A52D_ACK));
    *a52ui_dcs[A52C_DMACTRL]=was;
    __asm__ volatile("dsb sy" ::: "memory");
    return sent==10u;
}
/* Every second tick: 45 pictures a second at 90 Hz, 30 at 60 Hz (10 % either way). */
static int a52ui_scan_near(const struct a52ui_scan *s,unsigned per_second)
{
    uint64_t got=s->us ? s->sent*1000000ull*10u/s->us : 0;
    return got>=per_second*9ull && got<=per_second*11ull;
}
void a52q_ui_refresh_tune(void);
void a52q_ui_refresh_tune(void)
{
    extern void a52q_devlog(const char *,...);
    static const char fmt[]="A52DISP: %s: auto-refresh %#x sent %u in %llu us, link busy %u/%u, fifo %#x intr %#x\n";
    volatile uint32_t *cfg=a52ui_intf_tear[A52P_AUTO];
    struct a52ui_scan a,b;
    if (!cfg || !a52ui_regs[6]) { a52q_devlog("A52DISP: registers not mapped\n"); return; }
    a52ui_scan_link(&a);
    uint32_t was=*cfg,errors=a52ui_diag_read(A52D_FIFO)&A52Q_UI_DSI_FIFO_ERRORS;
    a52q_devlog(fmt,"before",was,a.sent,a.us,a.busy,a.n,a52ui_diag_read(A52D_FIFO),a52ui_diag_read(A52D_INTR));
    if (a52q_gpu_disp(16u) && was==(A52Q_UI_PP_AUTOREFRESH_EN|2u) && a52ui_scan_near(&a,45u)) {
        int sent=a52ui_panel_rate(0);
        delay(100000);
        a52ui_scan_link(&a);
        a52q_devlog(fmt,"60 Hz",*cfg,a.sent,a.us,a.busy,a.n,a52ui_diag_read(A52D_FIFO),a52ui_diag_read(A52D_INTR));
        if (sent && a52ui_scan_near(&a,30u)) {
            a52q_devlog("A52DISP: panel at 60 Hz WORKS, kept\n");
        } else {
            a52q_devlog("A52DISP: panel at 60 Hz FAILED\n");
            if (!sent) return;
            (void)a52ui_panel_rate(1);
            delay(100000);
            a52ui_scan_link(&a);
            a52q_devlog(fmt,"90 Hz again",*cfg,a.sent,a.us,a.busy,a.n,a52ui_diag_read(A52D_FIFO),a52ui_diag_read(A52D_INTR));
        }
    } else if (a52q_gpu_disp(16u)) {
        a52q_devlog("A52DISP: panel at 60 Hz not tried\n");
    }
    if (!a52q_gpu_disp(8u)) return;
    if (was!=(A52Q_UI_PP_AUTOREFRESH_EN|2u) || !a52ui_scan_fits(&a)) {
        a52q_devlog("A52DISP: every panel tick not tried: %s\n",was!=(A52Q_UI_PP_AUTOREFRESH_EN|2u) ? "other setting" : "does not fit");
        return;
    }
    *cfg=A52Q_UI_PP_AUTOREFRESH_EN|1u;
    __asm__ volatile("dsb sy" ::: "memory");
    delay(50000);
    a52ui_scan_link(&b);
    uint32_t now_errors=a52ui_diag_read(A52D_FIFO)&A52Q_UI_DSI_FIFO_ERRORS;
    a52q_devlog(fmt,"every tick",*cfg,b.sent,b.us,b.busy,b.n,a52ui_diag_read(A52D_FIFO),a52ui_diag_read(A52D_INTR));
    if (a52ui_scan_faster(&a,&b) && !(now_errors&~errors)) { a52q_devlog("A52DISP: every panel tick WORKS, kept\n"); return; }
    *cfg=was;
    __asm__ volatile("dsb sy" ::: "memory");
    delay(50000);
    a52ui_scan_link(&b);
    a52q_devlog(fmt,"put back",*cfg,b.sent,b.us,b.busy,b.n,a52ui_diag_read(A52D_FIFO),a52ui_diag_read(A52D_INTR));
}
void a52q_ui_perf_compose(uint64_t t0)
{
    uint64_t ns=a52perf_ns(t0);
    __atomic_fetch_add(&a52perf_comp_n,1,__ATOMIC_RELAXED);
    __atomic_fetch_add(&a52perf_comp_ns,ns,__ATOMIC_RELAXED);
    a52perf_max(&a52perf_comp_max,ns);
    uint64_t last=__atomic_exchange_n(&a52perf_last_swap,mach_absolute_time(),__ATOMIC_RELAXED);
    uint64_t gap=last ? a52perf_ns(last) : 0;
    if (last) __atomic_fetch_add(&a52perf_gap[a52perf_gap_slot(gap)],1,__ATOMIC_RELAXED);
    a52meas_swap(gap);
}
void a52q_ui_perf_push(uint64_t t0,unsigned rows)
{
    if (!rows) return;
    uint64_t ns=a52perf_ns(t0);
    __atomic_fetch_add(&a52perf_push_n,1,__ATOMIC_RELAXED);
    __atomic_fetch_add(&a52perf_push_ns,ns,__ATOMIC_RELAXED);
    __atomic_fetch_add(&a52perf_rows,rows,__ATOMIC_RELAXED);
    a52perf_max(&a52perf_push_max,ns);
}
/* One line per window: swaps (compose) and pushes with average/max cost, and
 * push bandwidth (rows * stride / push time). Counters reset each call. */
void a52q_ui_perf_report(unsigned seconds,unsigned stage)
{
    uint64_t cn=__atomic_exchange_n(&a52perf_comp_n,0,__ATOMIC_RELAXED);
    uint64_t cns=__atomic_exchange_n(&a52perf_comp_ns,0,__ATOMIC_RELAXED);
    uint64_t cmax=__atomic_exchange_n(&a52perf_comp_max,0,__ATOMIC_RELAXED);
    uint64_t pn=__atomic_exchange_n(&a52perf_push_n,0,__ATOMIC_RELAXED);
    uint64_t pns=__atomic_exchange_n(&a52perf_push_ns,0,__ATOMIC_RELAXED);
    uint64_t pmax=__atomic_exchange_n(&a52perf_push_max,0,__ATOMIC_RELAXED);
    uint64_t rows=__atomic_exchange_n(&a52perf_rows,0,__ATOMIC_RELAXED);
    uint64_t mbps=pns ? (rows*(uint64_t)A52Q_UI_STRIDE*1000ull)/pns : 0;
    char line[200];
    snprintf(line,sizeof(line),"A52PERF t=%us stage=%u fast=%d swaps=%llu comp_us=%llu/%llu pushes=%llu push_us=%llu/%llu rows=%llu push_MBps=%llu\n",
        seconds,stage,__atomic_load_n(&a52ui_fast,__ATOMIC_RELAXED),cn,cn?cns/cn/1000:0,cmax/1000,
        pn,pn?pns/pn/1000:0,pmax/1000,rows,mbps);
    printf("%s",line);
    extern void a52q_devlog(const char *,...);
    a52q_devlog("%s",line);
    uint64_t g[6];
    for (unsigned i=0;i<6;i++) g[i]=__atomic_exchange_n(&a52perf_gap[i],0,__ATOMIC_RELAXED);
    a52q_devlog("A52FRAME t=%us swap gaps ms <=17:%llu <=25:%llu <=34:%llu <=50:%llu <=100:%llu more:%llu\n",
        seconds,g[0],g[1],g[2],g[3],g[4],g[5]);
    uint64_t k[4],m=__atomic_exchange_n(&a52meas_tick_max,0,__ATOMIC_RELAXED);
    for (unsigned i=0;i<4;i++) k[i]=__atomic_exchange_n(&a52meas_tick_gap[i],0,__ATOMIC_RELAXED);
    a52q_devlog("A52TICK t=%us display ticks ms <=18:%llu <=25:%llu <=35:%llu more:%llu max %llu us\n",
        seconds,k[0],k[1],k[2],k[3],m/1000);
    uint64_t n=__atomic_exchange_n(&a52meas.n,0,__ATOMIC_RELAXED),d=n?n*1000:1;
    uint64_t gap=__atomic_exchange_n(&a52meas.gap,0,__ATOMIC_RELAXED),th=__atomic_exchange_n(&a52meas.thread,0,__ATOMIC_RELAXED);
    uint64_t pr=__atomic_exchange_n(&a52meas.process,0,__ATOMIC_RELAXED),big=__atomic_exchange_n(&a52meas.big,0,__ATOMIC_RELAXED);
    uint64_t late=__atomic_exchange_n(&a52meas.late,0,__ATOMIC_RELAXED);
    a52q_devlog("A52CPU t=%us frames %llu gap %llu us; CPU per frame: drawing thread %llu us, all backboardd %llu us; big core %llu; tick to swap %llu us\n",
        seconds,n,gap/d,th/d,pr/d,big,late/d);
}
int a52q_ui_physical_allowed(uint64_t phys,uint32_t w,uint32_t h,uint32_t stride)
{
    return a52q_ui_pixels() && phys==A52Q_UI_PHYS && w==A52Q_UI_WIDTH &&
        h==A52Q_UI_HEIGHT && stride==A52Q_UI_STRIDE;
}
/* V89r39, a52qdisp bit 64: a layer of the 1125x2436 picture into the 1080x2400 shadow, the
 * same places as the GPU's scaled copy but nearest pixel: only frames the GPU does not take. */
int a52q_ui_fit_rect(uint32_t *dst,const uint8_t *src,uint64_t bytes,uint32_t sw,uint32_t sh,uint32_t sp,
    uint32_t offset,int32_t sx,int32_t sy,int32_t dx,int32_t dy,int32_t w,int32_t h);
int a52q_ui_fit_rect(uint32_t *dst,const uint8_t *src,uint64_t bytes,uint32_t sw,uint32_t sh,uint32_t sp,
    uint32_t offset,int32_t sx,int32_t sy,int32_t dx,int32_t dy,int32_t w,int32_t h)
{
    if (!dst || !src || ((uintptr_t)src&3) || (sp&3) || (offset&3) || sw>16384 || sh>16384 || sp<(uint64_t)sw*4 ||
        sx<0 || sy<0 || dx<0 || dy<0 || w<=0 || h<=0 || (uint32_t)sx>=sw || (uint32_t)sy>=sh) return 0;
    if ((uint32_t)w>sw-(uint32_t)sx) w=(int32_t)(sw-(uint32_t)sx);
    if ((uint32_t)h>sh-(uint32_t)sy) h=(int32_t)(sh-(uint32_t)sy);
    if ((uint64_t)offset+(uint64_t)((uint32_t)sy+(uint32_t)h-1)*sp+(uint64_t)((uint32_t)sx+(uint32_t)w)*4>bytes) return 0;
    for (uint32_t y=0;y<A52Q_UI_HEIGHT;y++) {
        int64_t ly=(int64_t)((2*y+1)*2436U/(2*A52Q_UI_HEIGHT))-dy;
        if (ly<0 || ly>=h) continue;
        const uint32_t *in=(const uint32_t *)(uintptr_t)(src+offset+(uint64_t)(sy+ly)*sp)+sx;
        uint32_t *out=dst+(uint64_t)y*(A52Q_UI_STRIDE/4);
        for (uint32_t x=0;x<A52Q_UI_WIDTH;x++) {
            int64_t lx=(int64_t)((2*x+1)*1125U/(2*A52Q_UI_WIDTH))-dx;
            if (lx>=0 && lx<w) out[x]=in[lx];
        }
    }
    return 1;
}
static void a52ui_boot_readback(void)
{
    uint32_t hash=2166136261U;unsigned black=0,white=0,other=0;
    for (unsigned y=0;y<A52Q_UI_HEIGHT;y++)
        for (unsigned x=0;x<A52Q_UI_WIDTH;x++) {
            uint32_t pixel=a52ui_frame[(uint64_t)y*(A52Q_UI_STRIDE/4)+x];
            hash=(hash^pixel)*16777619U;
            if(pixel==0xff000000U) ++black;
            else if(pixel==0xffffffffU) ++white;
            else ++other;
        }
    char body[160];
    snprintf(body,sizeof(body),"bootframe hash=%08x black=%u white=%u other=%u",hash,black,white,other);
    a52q_ui_observe(0,body);
}

static int a52ui_flush_internal(int report)
{
    int expected=0;
    unsigned reason=3,index=0xff;uint32_t observed=0;
    if (!a52q_ui_pixels() || !__atomic_compare_exchange_n(&a52ui_busy,&expected,1,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return 0;
    /* Writes: CTL_FLUSH (CTL bit only, never with a flush already pending)
     * and the exact START consumed by the previous RGB test. */
    for (unsigned i=0;i<13;i++) {
        index=i;
        int sampled=a52ui_guard_read(i,&observed);
        if (!sampled) goto fail;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (report && !a52ui_frames) a52ui_boot_readback();
    if (a52ui_autorefresh_active()) {
        /* Auto-refresh re-fetches this buffer by itself: the pixels written
         * (and the barrier above) are the whole update. No register writes. */
        uint32_t autorefresh=a52ui_pp_read(0,A52P_AUTO),line_before=a52ui_pp_read(0,A52P_LINE),dsi_before=*a52ui_regs[6];
        ++a52ui_frames;
        if (report) a52ui_push_report(autorefresh,line_before,dsi_before);
        __atomic_store_n(&a52ui_busy,0,__ATOMIC_RELEASE);return 1;
    }
    /* Frame 0 (boot logo) keeps the proven START-only kick as a control. */
    uint32_t pre_flush=a52ui_flush_reg ? *a52ui_flush_reg : 0xffffffffU;
    uint32_t pre_intr=a52ui_diag_read(A52D_INTR),pre_intr2=a52ui_diag_read(A52D_INTR2),pre_dsi=*a52ui_regs[6];
    uint32_t fifo_before=a52ui_clear_fifo_errors();
    int flushed=a52ui_flush_reg && a52ui_frames && pre_flush==0;
    if (flushed) {
        *a52ui_flush_reg=A52Q_UI_FLUSH_MASK_CTL;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    *a52ui_regs[1]=1;
    __asm__ volatile("dsb sy" ::: "memory");
    uint64_t deadline;nanoseconds_to_deadline(100*NSEC_PER_MSEC,&deadline);
    reason=6;index=1;
    while ((observed=*a52ui_regs[1])&1) if (mach_absolute_time()>=deadline) goto fail;
    /* Flush bits clear when the CTL latches at the next frame start; a
     * missing latch is evidence (no TE / stalled pipe), not a guard failure. */
    unsigned latched=0;uint32_t post_flush=pre_flush;
    if (flushed) {
        nanoseconds_to_deadline(50*NSEC_PER_MSEC,&deadline);
        while ((post_flush=*a52ui_flush_reg)&A52Q_UI_FLUSH_MASK_CTL) if (mach_absolute_time()>=deadline) break;
        latched=!(post_flush&A52Q_UI_FLUSH_MASK_CTL);
    }
    /* Time the transfer: spin (no WFI) until CMD_MODE_MDP_BUSY clears or 60 ms;
     * count samples where any lane left stop state (HS activity). */
    uint64_t xfer_start=mach_absolute_time(),now=xfer_start;
    nanoseconds_to_deadline(60*NSEC_PER_MSEC,&deadline);
    int idle=0;unsigned lanes_active=0;
    while (!(idle=!(*a52ui_regs[6]&4U))) {
        if (a52ui_diag[A52D_LANE] && (*a52ui_diag[A52D_LANE]&0x1fU)!=0x1fU && lanes_active<0xffffU) ++lanes_active;
        if ((now=mach_absolute_time())>=deadline) break;
    }
    uint64_t elapsed_ns=0;absolutetime_to_nanoseconds(now-xfer_start,&elapsed_ns);
    uint32_t fifo_after=a52ui_diag_read(A52D_FIFO);
    ++a52ui_frames;
    if (report) {
        a52ui_kick_report(flushed,pre_flush,post_flush,latched,pre_intr,pre_intr2,pre_dsi);
        a52ui_transfer_report(fifo_before,fifo_after,idle,elapsed_ns/1000,lanes_active);
    }
    if (report && a52ui_frames<=3) a52ui_report(0x30);
    __atomic_store_n(&a52ui_busy,0,__ATOMIC_RELEASE);return 1;
fail:
    __atomic_store_n(&a52ui_state,-2,__ATOMIC_RELEASE);
    if (report) {a52ui_rejection(reason,index,observed);a52ui_report(0xe1);}
    __atomic_store_n(&a52ui_busy,0,__ATOMIC_RELEASE);return 0;
}
extern void a52q_kp(unsigned,int); /* a52q_data_proxy.c, V89r25 */
int a52q_ui_flush(void) { a52q_kp(3,1); int r=a52ui_flush_internal(1); a52q_kp(3,0); return r; }
/* Panic caller must never re-enter printf or its console locks. */
int a52q_ui_flush_quiet(void) { return a52ui_flush_internal(0); }
/* V89r20 heartbeat: swaps/pushes in the current A52PERF window (reset every 30 s). */
void a52q_ui_hb_counts(uint64_t *swaps,uint64_t *pushes);
void a52q_ui_hb_counts(uint64_t *swaps,uint64_t *pushes)
{
    *swaps=__atomic_load_n(&a52perf_comp_n,__ATOMIC_RELAXED);
    *pushes=__atomic_load_n(&a52perf_push_n,__ATOMIC_RELAXED);
}
#endif

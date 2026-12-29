/* Separate /var proxy over the existing /dev/ra52ufs0 reader.
 * Read-only unless the additional development-write capability/probe passes.
 * Raw/root devices remain read-only. No reset, clock or new DMA mapping.
 * V64: a writable proxy starts one kernel thread that VFS_SYNCs only the
 * /dev/a52var0 mount every a52qvarsync seconds (default 30, 0 = off) and then
 * flushes the UFS cache, so a forced reset keeps logs and migration state.
 */
#if defined(ARM64_BOARD_CONFIG_A52Q)
#include <sys/param.h>
#include <stdarg.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/disk.h>
#include <sys/file.h>
#include <sys/vnode.h>
#include <sys/proc.h>
#include <sys/uio.h>
#include <sys/sysctl.h>
#include <kern/locks.h>
#include <kern/kalloc.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <kern/cpu_number.h>
#include <arm/thread.h>
#include <arm/machine_routines.h>
#include <mach/arm/thread_status.h>
#include <sys/mount.h>
#include <sys/fcntl.h>
#include <kern/clock.h>
#include <miscfs/devfs/devfs.h>
#include <sys/proc_internal.h>
#include <sys/bsdtask_info.h>
#include <sys/signalvar.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include "a52q_ufs_bounds.h"
#include "a52q_var_bounds.h"

/* Same private prototype used by target bsd/dev/arm64/conf.c and spec_vnops.c. */
extern dev_t chrtoblk(dev_t);
extern int a52q_ufs_root_named(const char *);
extern int a52q_ufs_rootdev(dev_t *);
extern int a52q_ufs_var_enable(const uint64_t [4],uint64_t,uint32_t,int *);
extern int a52q_ufs_var_write(uint64_t,const uint8_t *,uint32_t,uint32_t *);
extern int a52q_ufs_var_sync(void);
static LCK_GRP_DECLARE(a52v_group,"a52q_var_proxy");
static LCK_MTX_DECLARE(a52v_init_lock,&a52v_group);
static vnode_t a52v_source;
static int a52v_ready;
static int a52v_writable;
static dev_t a52v_device=NODEV;
static uint64_t a52v_nonce;
static uint64_t a52v_start;
#define A52V_BYTES (4ULL<<30)
struct a52v_wire { char spec[32],file[64],vfstype[32],mntops[64],type[32]; int32_t freq,passno; uint8_t unused[4]; };
_Static_assert(sizeof(struct a52v_wire)==236,"Libinfo var table stride");
static int a52v_property(DTEntry node,const char *name,void *out,unsigned bytes)
{
    const void *p;unsigned size;
    if (SecureDTGetProperty(node,name,&p,&size)!=kSuccess || size!=bytes) return 0;
    memcpy(out,p,bytes);return 1;
}
static int a52v_open(dev_t dev,int flags,int type __unused,struct proc *p __unused)
{ return !a52v_ready || minor(dev) ? ENXIO : (flags&FWRITE) && !a52v_writable ? EROFS : 0; }
static int a52v_close(dev_t dev __unused,int flags __unused,int type __unused,struct proc *p __unused)
{ return 0; }
static void a52v_strategy(buf_t bp)
{
    uint32_t count=buf_count(bp);daddr64_t block=buf_blkno(bp);caddr_t destination=NULL;
    int error=0,residual=(int)count;buf_setresid(bp,count);
    int reading=(buf_flags(bp)&B_READ)!=0;
    if (!reading && !a52v_writable) {error=EROFS;goto out;}
    if (!a52v_ready || minor(buf_device(bp))) {error=ENXIO;goto out;}
    if (count>INT_MAX || block<0 || (uint64_t)block>UINT64_MAX/DEV_BSIZE ||
        !a52q_ufs_window_range(A52V_BYTES/4096,(uint64_t)block*DEV_BSIZE,count)) {error=EINVAL;goto out;}
    if (!count) goto out;
    if (buf_map(bp,&destination)) {error=EIO;goto out;}
    if (!reading) {
        uint32_t completed=0;
        error=a52q_ufs_var_write((uint64_t)block*DEV_BSIZE,
            (const uint8_t *)destination,count,&completed);
        if (completed>count) {error=EIO;completed=0;}
        buf_setresid(bp,count-completed);buf_unmap(bp);goto out;
    }
    error=vnode_get(a52v_source);
    if (!error) {
        error=vn_rdwr(UIO_READ,a52v_source,destination,(int)count,
            (off_t)(a52v_start+(uint64_t)block*DEV_BSIZE),UIO_SYSSPACE,0,
            vfs_context_ucred(vfs_context_kernel()),&residual,kernproc);
        vnode_put(a52v_source);
    }
    if (residual<0 || (unsigned)residual>count) {error=EIO;residual=(int)count;}
    buf_setresid(bp,residual);buf_unmap(bp);
out:
    if (error) buf_seterror(bp,error);
    buf_biodone(bp);
}
static int a52v_ioctl(dev_t dev,u_long command,caddr_t data,int flags __unused,struct proc *p __unused)
{
    if (!a52v_ready || minor(dev)) return ENXIO;
    switch (command) {
    case DKIOCGETBLOCKSIZE: *(uint32_t *)data=DEV_BSIZE;return 0;
    case DKIOCSETBLOCKSIZE: return *(uint32_t *)data==DEV_BSIZE ? 0 : EINVAL;
    case DKIOCGETPHYSICALBLOCKSIZE: *(uint32_t *)data=4096;return 0;
    case DKIOCGETBLOCKCOUNT: *(uint64_t *)data=A52V_BYTES/DEV_BSIZE;return 0;
    case DKIOCISWRITABLE: *(uint32_t *)data=a52v_writable ? 1 : 0;return 0;
    case DKIOCGETMAXBLOCKCOUNTREAD: *(uint64_t *)data=4096/DEV_BSIZE;return 0;
    case DKIOCGETMAXBLOCKCOUNTWRITE: *(uint64_t *)data=a52v_writable ? 4096/DEV_BSIZE : 0;return 0;
    case DKIOCSYNCHRONIZECACHE:return a52v_writable ? a52q_ufs_var_sync() : 0;
    default:return ENOTTY;
    }
}
static int a52v_size(dev_t dev) {return !a52v_ready || minor(dev) ? -1 : A52V_BYTES/DEV_BSIZE;}
static const struct bdevsw a52v_bdevsw={.d_open=a52v_open,.d_close=a52v_close,.d_strategy=a52v_strategy,
    .d_ioctl=a52v_ioctl,.d_dump=eno_dump,.d_psize=a52v_size,.d_type=D_DISK};

int a52q_var_atomic_context(dev_t,uint64_t *);
int a52q_var_atomic_context(dev_t device,uint64_t *nonce)
{
    if (!nonce || !a52v_ready || !a52v_writable || device!=a52v_device || !a52v_nonce) return 0;
    *nonce=a52v_nonce;return 1;
}

static int a52v_sync_mount(mount_t mp,void *arg);
static void a52v_sync_thread(void *arg,wait_result_t result);
static void a52v_sync_start(void);
static uint32_t a52v_sync_seconds=30,a52v_sync_started;

/* vfs_iterate callout: sync the writable proxy mount only, never root. */
static int a52v_sync_mount(mount_t mp,void *arg)
{
    struct vfsstatfs *sf=vfs_statfs(mp);
    if (!sf || strncmp(sf->f_mntfromname,"/dev/a52var0",sizeof(sf->f_mntfromname)) ||
        !vfs_isrdwr(mp)) return VFS_RETURNED;
    int *state=(int *)arg;
    state[0]=1;state[1]=VFS_SYNC(mp,MNT_WAIT,vfs_context_kernel());
    return VFS_RETURNED_DONE;
}

/* V65 process sampler: at selected sync rounds append VM counters and the
 * per-thread state/block hint/user backtrace of a few named processes to
 * /private/var/a52q-sample.log (the RAM console is nearly full by then).
 * Names come from boot-arg a52qsample (comma list, "-" = off). */
extern task_t proc_task(proc_t);
extern size_t a52q_sample_vm(char *out,size_t cap);            /* osfmk/kern/a52q_sample.inc */
extern size_t a52q_sample_task(const char *name,int pid,task_t task,char *out,size_t cap);
#define A52V_SAMPLE_BYTES (64U*1024U)
struct a52v_sample_ctx { char *buf; size_t n; };
static char a52v_sample_names[160]="launchd,backboardd,datamigrator,migrationpluginwrapper,lsd,SpringBoard,installcoordinationd";
static int a52v_name_listed(const char *list,const char *name);
static int a52v_sample_proc(proc_t p,void *arg);
static int a52v_sample_round(uint32_t round);
static void a52v_sample(uint32_t round);

/* Exact match of name in a comma list. */
static int a52v_name_listed(const char *list,const char *name)
{
    size_t n=strlen(name);
    for (const char *t=list;*t;) {
        const char *end=strchr(t,',');
        size_t tl=end ? (size_t)(end-t) : strlen(t);
        if (tl==n && n>0 && strncmp(t,name,n)==0) return 1;
        if (!end) break;
        t=end+1;
    }
    return 0;
}

/* V89r20 freeze heartbeat (called every 5 s by a52q_perf_thread). One line in
 * RAM-console late slot 6 or 7 (alternating, so a reset mid-write keeps the
 * previous beat): current A52PERF window swaps/pushes, touch counters, VM
 * counters, the /var sync round and how long the current sync has been
 * running. No disk I/O, no allocation. Only lands once the console is full. */
extern void a52q_ui_hb_counts(uint64_t *,uint64_t *);
extern void a52q_touch_hb(unsigned *,unsigned *);
extern void a52q_early_critical(const char *,unsigned,unsigned);
static volatile uint32_t a52v_sync_round_now,a52v_sync_busy_since;
/* V89r22: Metal kick progress, shown in every heartbeat (stage/name/pid@seconds).
 * 1 thread started, 2 looking up a name, 3 sending SIGKILL, 4 sent, 5 all done. */
static volatile uint32_t a52v_kick_stage,a52v_kick_t;
static volatile int a52v_kick_pid;
static char a52v_kick_name[MAXCOMLEN+1];
static uint32_t a52v_uptime_s(void);
static uint32_t a52v_uptime_s(void)
{
    uint64_t ns=0;
    absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
    return (uint32_t)(ns/NSEC_PER_SEC);
}
void a52q_heartbeat(unsigned seconds);
void a52q_heartbeat(unsigned seconds)
{
    static unsigned beat;
    char vm[160],line[300];
    size_t vn=a52q_sample_vm(vm,sizeof(vm));
    while (vn && (vm[vn-1]=='\n' || vm[vn-1]==' ')) vm[--vn]=0;
    uint64_t sw=0,pu=0;
    a52q_ui_hb_counts(&sw,&pu);
    unsigned ev=0,down=0;
    a52q_touch_hb(&ev,&down);
    uint32_t now=a52v_uptime_s(),busy=a52v_sync_busy_since;
    int k=snprintf(line,sizeof(line),"A52HB1 n=%u t=%us up=%us sw30=%llu pu30=%llu touch=%u/%u sync=%u busy=%us kick=%u/%.16s/%d@%us %.110s\n",
        beat,seconds,now,(unsigned long long)sw,(unsigned long long)pu,ev,down,a52v_sync_round_now,
        busy ? now-busy : 0,a52v_kick_stage,a52v_kick_name[0] ? a52v_kick_name : "-",a52v_kick_pid,a52v_kick_t,vm);
    if (k<=0) return;
    if ((unsigned)k>=sizeof(line)) {k=(int)sizeof(line)-1;line[k-1]='\n';}
    a52q_early_critical(line,(unsigned)k,6+(beat&1));
    beat++;
}

/* V89r20 Metal kick: SpringBoard (and anything else named by boot-arg
 * a52qmtlkick, comma list, "-" = off) asked for a Metal device before the
 * accelerator existed and never asks again. SIGKILL them once after it is
 * published; launchd starts them again and the new process finds Metal. */
void a52q_devlog(const char *fmt,...) __printflike(1,2);
static void a52v_kick_mark(uint32_t stage,const char *name,int pid);
static void a52v_kick_mark(uint32_t stage,const char *name,int pid)
{
    if (name) strlcpy(a52v_kick_name,name,sizeof(a52v_kick_name));
    a52v_kick_pid=pid;
    a52v_kick_t=a52v_uptime_s();
    __atomic_store_n(&a52v_kick_stage,stage,__ATOMIC_RELEASE);
}
/* V89r23 kick trace. V89r21/r22 hung within 5 s of SIGKILL backboardd. Once
 * the first kill is armed, a52q_kt() records the exit path of the killed pid
 * (kern_exit.c, task.c) and every IOUserClient::clientDied (any process) in a
 * 6-entry ring, and writes the ring to RAM-console late slot 4 at once. A
 * watchdog thread writes it to slot 3 every second, so a stopped watchdog
 * means the scheduler stopped, and the last ring entry shows the last step.
 * Lock-free, no allocation; slots 3/4 stop carrying UI observer repeats. */
volatile int a52q_kt_claim;
static volatile int a52kt_pid;
static volatile uint32_t a52kt_seq;
static uint64_t a52kt_t0;
#define A52KT_N 6
static struct {uint32_t ms; uint32_t cpu; char tag[17];} a52kt_ring[A52KT_N];
static uint32_t a52kt_ms(void);
static uint32_t a52kt_ms(void)
{
    uint64_t ns=0;
    absolutetime_to_nanoseconds(mach_absolute_time()-a52kt_t0,&ns);
    return (uint32_t)(ns/NSEC_PER_MSEC);
}
static unsigned a52kt_line(char *line,unsigned cap,const char *kind,uint32_t n);
static unsigned a52kt_line(char *line,unsigned cap,const char *kind,uint32_t n)
{
    uint32_t seq=__atomic_load_n(&a52kt_seq,__ATOMIC_ACQUIRE);
    int k=snprintf(line,cap,"A52KT1 %s n=%u pid=%d seq=%u ms=%u up=%us",kind,n,a52kt_pid,seq,a52kt_ms(),a52v_uptime_s());
    if (k<=0 || (unsigned)k>=cap) return 0;
    for (uint32_t i=seq>A52KT_N ? seq-A52KT_N : 0;i<seq;i++) {
        int a=snprintf(line+k,cap-(unsigned)k," %u/%u/%.16s",a52kt_ring[i%A52KT_N].ms,
            a52kt_ring[i%A52KT_N].cpu,a52kt_ring[i%A52KT_N].tag);
        if (a<=0 || (unsigned)(k+a)>=cap-1) break;
        k+=a;
    }
    line[k++]='\n';
    return (unsigned)k;
}
/* pid<0: any process (clientDied); else only the pid being killed. */
void a52q_kt(int pid,const char *tag,const char *detail);
void a52q_kt(int pid,const char *tag,const char *detail)
{
    if (!__atomic_load_n(&a52q_kt_claim,__ATOMIC_ACQUIRE) || (pid>=0 && pid!=a52kt_pid)) return;
    uint32_t i=__atomic_fetch_add(&a52kt_seq,1U,__ATOMIC_ACQ_REL);
    a52kt_ring[i%A52KT_N].ms=a52kt_ms();
    a52kt_ring[i%A52KT_N].cpu=(uint32_t)cpu_number();
    snprintf(a52kt_ring[i%A52KT_N].tag,sizeof(a52kt_ring[0].tag),"%s%s",tag,detail ? detail : "");
    char line[240];
    unsigned k=a52kt_line(line,sizeof(line),"ev",i+1);
    if (k) a52q_early_critical(line,k,4);
}
/* V89r25 display-start checkpoints. V89r24: the old backboardd's teardown
 * finished in 79 ms; the kernel stopped 2-3 s later while the relaunched
 * backboardd was bringing the display up. Once armed, each checkpoint keeps
 * the ms (since the first kill, +1; 0 = never) of its last entry and exit,
 * and every change rewrites "A52KP1 ..." to late slot 2: a point whose entry
 * is newer than its exit is where a CPU was when everything stopped.
 * 0 vsync 1 push 2 gpu_present 3 ui_flush 4 compose 5 IOMFB method (sel=)
 * 6 power change (pw=) 7 v2_submit 8 v2_map 9 v2_unmap 10 v2_window. */
#define A52KP_N 11
static volatile uint32_t a52kp_in[A52KP_N],a52kp_out[A52KP_N],a52kp_sel,a52kp_pw,a52kp_cpu[A52KP_N];
static void a52kp_write(void);
static void a52kp_write(void)
{
    char line[240];
    int k=snprintf(line,sizeof(line),"A52KP1 ms=%u up=%us sel=%u pw=%u",a52kt_ms()+1,a52v_uptime_s(),a52kp_sel,a52kp_pw);
    if (k<=0 || (unsigned)k>=sizeof(line)) return;
    for (unsigned i=0;i<A52KP_N;i++) {
        int a=snprintf(line+k,sizeof(line)-(unsigned)k," %u/%u/%u",a52kp_in[i],a52kp_out[i],a52kp_cpu[i]);
        if (a<=0 || (unsigned)(k+a)>=sizeof(line)-1) break;
        k+=a;
    }
    line[k++]='\n';
    a52q_early_critical(line,(unsigned)k,2);
}
void a52q_kp(unsigned id,int enter);
void a52q_kp(unsigned id,int enter)
{
    if (!__atomic_load_n(&a52q_kt_claim,__ATOMIC_ACQUIRE) || id>=A52KP_N) return;
    uint32_t ms=a52kt_ms()+1;
    if (enter) {a52kp_in[id]=ms;a52kp_cpu[id]=(uint32_t)cpu_number();}
    else a52kp_out[id]=ms;
    a52kp_write();
}
/* which 0: IOMFB selector, 1: power state requested (1 on, 0 off). */
void a52q_kp_val(unsigned which,uint32_t value);
void a52q_kp_val(unsigned which,uint32_t value)
{
    if (!__atomic_load_n(&a52q_kt_claim,__ATOMIC_ACQUIRE)) return;
    if (which==0) a52kp_sel=value; else a52kp_pw=value;
}
/* V89r26 GPU user-client trace. The machine stopped ~11 ms after the relaunched
 * backboardd opened the GPU, before any map or submit. V89r27: with the UI up it
 * stopped at 205-210 s, when the accelerator is published, before the kick was
 * armed; so a52q_kt_start() (GPU phase 10) now starts all the late traces. For
 * 60 s from there, keep the last 6 steps "ms/cpu/method.step/arg" in slot 5.
 * method: NativeAdrenoMethod*, 100 open, 101 clientMemoryForType, 102 free,
 * 110 GPU phase 10 (0 awake, 1 before submit, 2 fence waited, 9 published).
 * step: 0 enter, 1 buffer allocated, 2 buffer zeroed, 9 return. */
static volatile uint32_t a52km_seq;
static struct {uint32_t ms,cpu,method,step; uint64_t arg;} a52km_ring[6];
void a52q_km(unsigned method,unsigned step,uint64_t arg);
void a52q_km(unsigned method,unsigned step,uint64_t arg)
{
    if (!__atomic_load_n(&a52q_kt_claim,__ATOMIC_ACQUIRE)) return;
    uint32_t ms=a52kt_ms();
    if (ms>60000) return;
    uint32_t seq=__atomic_fetch_add(&a52km_seq,1U,__ATOMIC_ACQ_REL),i=seq%6;
    a52km_ring[i].ms=ms;
    a52km_ring[i].cpu=(uint32_t)cpu_number();
    a52km_ring[i].method=method;
    a52km_ring[i].step=step;
    a52km_ring[i].arg=arg;
    char line[240];
    int k=snprintf(line,sizeof(line),"A52KM1 n=%u",seq+1);
    for (uint32_t j=seq+1>6 ? seq-5 : 0;j<=seq;j++) {
        int a=snprintf(line+k,sizeof(line)-(unsigned)k," %u/%u/%u.%u/%llx",a52km_ring[j%6].ms,a52km_ring[j%6].cpu,
            a52km_ring[j%6].method,a52km_ring[j%6].step,(unsigned long long)a52km_ring[j%6].arg);
        if (a<=0 || (unsigned)(k+a)>=sizeof(line)-1) break;
        k+=a;
    }
    line[k++]='\n';
    a52q_early_critical(line,(unsigned)k,5);
}
static void a52kt_watchdog(void *arg,wait_result_t wr);
static void a52kt_watchdog(void *arg,wait_result_t wr)
{
    (void)arg;(void)wr;
    for (uint32_t n=1;n<=600;n++) {
        delay(1000000); /* 1 s */
        char line[240];
        unsigned k=a52kt_line(line,sizeof(line),"wd",n);
        if (k) a52q_early_critical(line,k,3);
    }
}
static void a52kt_arm(int pid);
static void a52kt_arm(int pid)
{
    a52kt_pid=pid;
    if (__atomic_load_n(&a52q_kt_claim,__ATOMIC_ACQUIRE)) return;
    a52kt_t0=mach_absolute_time();
    __atomic_store_n(&a52q_kt_claim,1,__ATOMIC_RELEASE);
    thread_t thread;
    if (kernel_thread_start(a52kt_watchdog,NULL,&thread)==KERN_SUCCESS) thread_deallocate(thread);
}
/* V89r27: start the traces without a pid; the kick sets it later. */
void a52q_kt_start(void);
void a52q_kt_start(void) {a52kt_arm(-1);}
static int a52v_kick_proc(proc_t p,void *arg);
static int a52v_kick_proc(proc_t p,void *arg)
{
    char name[MAXCOMLEN+1];
    proc_name(proc_pid(p),name,sizeof(name));
    if (strncmp(name,(const char *)arg,MAXCOMLEN)==0) {
        int pid=proc_pid(p);
        a52v_kick_mark(3,name,pid);
        printf("A52Q metal kick: SIGKILL %s pid=%d\n",name,pid);
        a52q_devlog("A52Q metal kick: SIGKILL %s pid=%d\n",name,pid);
        a52kt_arm(pid);
        a52q_kt(pid,"kill ",name);
        psignal(p,SIGKILL);
        a52q_kt(pid,"sent ",name);
        a52v_kick_mark(4,name,pid);
    }
    return PROC_RETURNED;
}
/* V89r22: V89r21 hung at t~205 s, where the perf thread killed backboardd; the
 * heartbeat runs in that same thread, so a stuck kick looked like a dead
 * kernel. The kick now runs in its own thread, one listed name at a time in
 * list order with 3 s between, and every step shows in the heartbeat. */
static void a52v_kick_thread(void *arg,wait_result_t wr);
static void a52v_kick_thread(void *arg,wait_result_t wr)
{
    (void)wr;
    const char *at=(const char *)arg;
    char one[MAXCOMLEN+1];
    a52v_kick_mark(1,NULL,0);
    while (*at) {
        size_t n=0;
        while (at[n] && at[n]!=',') n++;
        if (n && n<sizeof(one)) {
            memcpy(one,at,n);
            one[n]=0;
            a52v_kick_mark(2,one,0);
            proc_iterate(PROC_ALLPROCLIST,a52v_kick_proc,one,NULL,NULL);
            delay(3000000); /* 3 s */
        }
        at+=n;
        if (*at==',') at++;
    }
    a52v_kick_mark(5,NULL,a52v_kick_pid);
    a52q_devlog("A52Q metal kick: done\n");
}
void a52q_metal_kick(void);
void a52q_metal_kick(void)
{
    static char list[96]="SpringBoard";
    static int started;
    if (started) return;
    PE_parse_boot_arg_str("a52qmtlkick",list,sizeof(list));
    if (!list[0] || list[0]=='-') return;
    thread_t thread;
    if (kernel_thread_start(a52v_kick_thread,list,&thread)!=KERN_SUCCESS) {
        printf("A52Q metal kick: thread start failed\n");
        return;
    }
    started=1;
    thread_deallocate(thread);
}

static int a52v_sample_proc(proc_t p,void *arg)
{
    struct a52v_sample_ctx *c=(struct a52v_sample_ctx *)arg;
    char name[MAXCOMLEN+1];
    proc_name(proc_pid(p),name,sizeof(name));
    if (c->n+512<A52V_SAMPLE_BYTES && a52v_name_listed(a52v_sample_names,name)) {
        task_t task=proc_task(p);
        if (task!=TASK_NULL)
            c->n+=a52q_sample_task(name,proc_pid(p),task,c->buf+c->n,A52V_SAMPLE_BYTES-c->n);
    }
    return PROC_RETURNED;
}

/* Rounds 4,10,16,20,24,30,40,60 then every 40 (~2, 5, 8, 10, 12, 15, 20, 30 min at 30 s). */
static int a52v_sample_round(uint32_t round)
{
    switch (round) {
    case 4: case 10: case 16: case 20: case 24: case 30: case 40: case 60: return 1;
    default: return round>60 && round%40==0;
    }
}

static void a52v_sample(uint32_t round)
{
    if (a52v_sample_names[0]=='-' || !a52v_sample_round(round)) return;
    char *buf=kalloc_data(A52V_SAMPLE_BYTES,Z_WAITOK|Z_ZERO);
    if (!buf) {printf("A52Q sample: round=%u alloc failed\n",round);return;}
    struct a52v_sample_ctx c={buf,0};
    uint64_t up_ns=0;
    absolutetime_to_nanoseconds(mach_absolute_time(),&up_ns);
    c.n=(size_t)snprintf(buf,A52V_SAMPLE_BYTES,"=== A52Q sample round=%u uptime_s=%llu\n",
        round,(unsigned long long)(up_ns/NSEC_PER_SEC));
    size_t vm=c.n;
    c.n+=a52q_sample_vm(buf+c.n,A52V_SAMPLE_BYTES-c.n);
    /* VM line also to the console: short, survives a lost /var write. */
    printf("A52Q sample: %.*s",(int)(c.n-vm),buf+vm);
    proc_iterate(PROC_ALLPROCLIST,a52v_sample_proc,&c,NULL,NULL);
    vfs_context_t ctx=vfs_context_kernel();
    vnode_t vp=NULLVP;int resid=0;
    int error=vnode_open("/private/var/a52q-sample.log",O_CREAT|O_APPEND|FWRITE,0644,0,&vp,ctx);
    if (!error) {
        error=vn_rdwr(UIO_WRITE,vp,(caddr_t)buf,(int)c.n,0,UIO_SYSSPACE,IO_APPEND|IO_UNIT,
            vfs_context_ucred(ctx),&resid,vfs_context_proc(ctx));
        vnode_close(vp,FWRITE,ctx);
    }
    printf("A52Q sample: round=%u bytes=%lu error=%d resid=%d\n",round,(unsigned long)c.n,error,resid);
    kfree_data(buf,A52V_SAMPLE_BYTES);
}

/* V89r29 hang watch. Safari ends its GPU helper when it does not answer for
 * 3 s, between two sampler rounds, so nothing showed where it waits. Every
 * 500 ms look for processes named by boot-arg a52qwatch (comma list of full
 * names, "-" = off) and append one thread sample of each new pid once it is
 * 1.5-2 s old to /private/var/a52q-sample.log. At most 12 samples per boot. */
extern char *proc_best_name(proc_t);
static char a52v_watch_names[96]="com.apple.WebKit.GPU";
#define A52V_WATCH_N 12
static struct {int pid; uint8_t age,done;} a52v_watch_seen[A52V_WATCH_N];
static uint32_t a52v_watch_used;
static int a52v_watch_proc(proc_t p,void *arg);
static int a52v_watch_proc(proc_t p,void *arg)
{
    struct a52v_sample_ctx *c=(struct a52v_sample_ctx *)arg;
    const char *name=proc_best_name(p);
    if (!name || !a52v_name_listed(a52v_watch_names,name)) return PROC_RETURNED;
    int pid=proc_pid(p);
    uint32_t i=0;
    while (i<a52v_watch_used && a52v_watch_seen[i].pid!=pid) i++;
    if (i==a52v_watch_used) {
        if (i==A52V_WATCH_N) return PROC_RETURNED;
        a52v_watch_seen[i].pid=pid;
        a52v_watch_used++;
        return PROC_RETURNED;
    }
    if (a52v_watch_seen[i].done || ++a52v_watch_seen[i].age<3) return PROC_RETURNED;
    task_t task=proc_task(p);
    if (task!=TASK_NULL && c->n+512<A52V_SAMPLE_BYTES) {
        a52v_watch_seen[i].done=1;
        c->n+=a52q_sample_task(name,pid,task,c->buf+c->n,A52V_SAMPLE_BYTES-c->n);
    }
    return PROC_RETURNED;
}
static void a52v_watch_thread(void *arg,wait_result_t wr);
static void a52v_watch_thread(void *arg,wait_result_t wr)
{
    (void)wr;
    struct a52v_sample_ctx c={(char *)arg,0};
    for (;;) {
        delay(500000);
        c.n=(size_t)snprintf(c.buf,A52V_SAMPLE_BYTES,"=== A52Q watch uptime_s=%u\n",a52v_uptime_s());
        size_t head=c.n;
        proc_iterate(PROC_ALLPROCLIST,a52v_watch_proc,&c,NULL,NULL);
        if (c.n==head) continue;
        vfs_context_t ctx=vfs_context_kernel();
        vnode_t vp=NULLVP;int resid=0;
        int error=vnode_open("/private/var/a52q-sample.log",O_CREAT|O_APPEND|FWRITE,0644,0,&vp,ctx);
        if (!error) {
            error=vn_rdwr(UIO_WRITE,vp,(caddr_t)c.buf,(int)c.n,0,UIO_SYSSPACE,IO_APPEND|IO_UNIT,
                vfs_context_ucred(ctx),&resid,vfs_context_proc(ctx));
            vnode_close(vp,FWRITE,ctx);
        }
        printf("A52Q watch: bytes=%lu error=%d resid=%d\n",(unsigned long)c.n,error,resid);
    }
}
static void a52v_watch_start(void);
static void a52v_watch_start(void)
{
    PE_parse_boot_arg_str("a52qwatch",a52v_watch_names,sizeof(a52v_watch_names));
    if (!a52v_watch_names[0] || a52v_watch_names[0]=='-') return;
    char *buf=kalloc_data(A52V_SAMPLE_BYTES,Z_WAITOK|Z_ZERO);
    thread_t thread;
    if (!buf) return;
    if (kernel_thread_start(a52v_watch_thread,buf,&thread)!=KERN_SUCCESS) {kfree_data(buf,A52V_SAMPLE_BYTES);return;}
    thread_deallocate(thread);
}

/* V65 migration skip: boot-arg a52qnomigrate=<comma list of process names>
 * (default empty = off) makes check_for_signature() in kern_exec.c refuse
 * those images, so e.g. migrationpluginwrapper dies before running a plugin.
 * Log capped at 32 lines because launchd may respawn the job. */
int a52q_exec_denied(const char *name);
static char a52v_nomigrate[96];
static uint32_t a52v_nomigrate_loaded,a52v_nomigrate_logged;
int a52q_exec_denied(const char *name)
{
    if (!a52v_nomigrate_loaded) {
        PE_parse_boot_arg_str("a52qnomigrate",a52v_nomigrate,sizeof(a52v_nomigrate));
        a52v_nomigrate_loaded=1;
    }
    if (!name || !a52v_nomigrate[0] || !a52v_name_listed(a52v_nomigrate,name)) return 0;
    uint32_t k=a52v_nomigrate_logged++;
    if (k<32) printf("A52Q nomigrate: denied exec of %s (#%u)\n",name,k+1);
    return 1;
}

/* V72: persist the touch driver's log lines (a52q_touch.c) across reboots. */
extern size_t a52q_touch_log_pending(const char **start);
extern void a52q_touch_log_consumed(size_t n);
static void a52v_touch_log_flush(void);
static void a52v_touch_log_flush(void)
{
    const char *start=NULL;
    size_t n=a52q_touch_log_pending(&start);
    if (!n) return;
    vfs_context_t ctx=vfs_context_kernel();
    vnode_t vp=NULLVP;int resid=0;
    int error=vnode_open("/private/var/a52q-touch.log",O_CREAT|O_APPEND|FWRITE,0644,0,&vp,ctx);
    if (!error) {
        error=vn_rdwr(UIO_WRITE,vp,(caddr_t)(uintptr_t)start,(int)n,0,UIO_SYSSPACE,IO_APPEND|IO_UNIT,
            vfs_context_ucred(ctx),&resid,vfs_context_proc(ctx));
        vnode_close(vp,FWRITE,ctx);
    }
    if (!error && !resid) a52q_touch_log_consumed(n);
    else printf("A52Q touch log: append bytes=%lu error=%d resid=%d\n",(unsigned long)n,error,resid);
}

/*
 * V75: persistent development log. The RAM console ring loses SpringBoard
 * crash lines (V74: only the separate critical-slot A52CR1 survived). Crash
 * observers (exit_trace.py) append one line per fatal exit; the 30 s sync
 * thread appends the new bytes to /private/var/a52q-dev.log. Append-only
 * 64 KiB buffer; producers serialize on a mutex (exit path, no spinlocks
 * held); bytes below the published length are never modified, so the
 * consumer writes them without the lock.
 */
#define A52V_DEVLOG_BYTES (512u*1024u) /* V89r33: 64 KiB was full after about 7 min */
static char a52v_devlog_buf[A52V_DEVLOG_BYTES];
static size_t a52v_devlog_len,a52v_devlog_taken;
static uint32_t a52v_devlog_dropped;
static LCK_MTX_DECLARE(a52v_devlog_lock,&a52v_group);
void a52q_devlog(const char *fmt,...) __printflike(1,2);
static void a52v_devlog_flush(void);
void a52q_devlog(const char *fmt,...)
{
    char line[320];
    va_list ap;
    va_start(ap,fmt);
    int n=vsnprintf(line,sizeof(line),fmt,ap);
    va_end(ap);
    if (n<=0) return;
    size_t len=(size_t)n<sizeof(line) ? (size_t)n : sizeof(line)-1;
    lck_mtx_lock(&a52v_devlog_lock);
    size_t used=__atomic_load_n(&a52v_devlog_len,__ATOMIC_RELAXED);
    if (len<=A52V_DEVLOG_BYTES-used) {
        memcpy(a52v_devlog_buf+used,line,len);
        __atomic_store_n(&a52v_devlog_len,used+len,__ATOMIC_RELEASE);
    } else {
        a52v_devlog_dropped++;
    }
    lck_mtx_unlock(&a52v_devlog_lock);
}
/* V89r34: raise a GPU client's memory limits to boot-arg entitled_max_task_pmem again when
 * something lowered them after it opened the GPU: SBRendererService (InactiveHardMemoryLimit
 * 16 MB) was still killed at 28 MB in trial 11. Logs what it found. Never lowers a limit.
 * V89r40: this kernel is built without CONFIG_JETSAM, whose code is the only reader of that
 * boot-arg, so the value was 0 and no limit was ever raised: mediaserverd was killed at
 * 200-220 MB as soon as it went idle (InactiveHardMemoryLimit 75). Read it here. */
extern int32_t memorystatus_entitled_max_task_footprint_mb;
extern void memorystatus_act_on_entitled_task_limit(proc_t p);
void a52q_raise_limit(proc_t p,const char *name,const char *when);
void a52q_raise_limit(proc_t p,const char *name,const char *when)
{
    static uint32_t logged,parsed;
    if (!__atomic_load_n(&parsed,__ATOMIC_ACQUIRE)) {
        int32_t mb=0;
        if (memorystatus_entitled_max_task_footprint_mb==0 &&
            PE_parse_boot_argn("entitled_max_task_pmem",&mb,sizeof(mb)) && mb>0 && mb<=1024)
            memorystatus_entitled_max_task_footprint_mb=mb;
        __atomic_store_n(&parsed,1U,__ATOMIC_RELEASE);
    }
    int32_t want=memorystatus_entitled_max_task_footprint_mb;
    int32_t act=p->p_memstat_memlimit_active,ina=p->p_memstat_memlimit_inactive;
    if (want<=0 || ((act<=0 || act>=want) && (ina<=0 || ina>=want))) return;
    memorystatus_act_on_entitled_task_limit(p);
    if (__atomic_fetch_add(&logged,1,__ATOMIC_RELAXED)<80)
        a52q_devlog("A52 MTL: %s limits at %s: active %d inactive %d MB -> %d/%d\n",name,when,act,ina,
            p->p_memstat_memlimit_active,p->p_memstat_memlimit_inactive);
}
/* V89r37 measurement: the 8 processes that used the most CPU since the last report. A pid
 * seen for the first time counts from its start. */
#define A52TOP_PIDS 512
static struct {int pid; uint64_t used;} a52top_seen[A52TOP_PIDS];
struct a52top { struct {int pid; uint64_t used; char name[MAXCOMLEN+1];} top[8]; uint64_t all; unsigned n; };
static int a52top_proc(proc_t p,void *arg);
static int a52top_proc(proc_t p,void *arg)
{
    struct a52top *s=(struct a52top *)arg;
    task_t task=proc_task(p);
    if (task==TASK_NULL) return PROC_RETURNED;
    struct proc_taskinfo_internal info;
    bzero(&info,sizeof(info));
    fill_taskprocinfo(task,&info);
    uint64_t now=info.pti_total_user+info.pti_total_system,used=now;
    int pid=proc_pid(p);
    unsigned i=(unsigned)pid%A52TOP_PIDS;          /* a clash only counts one process too high */
    if (a52top_seen[i].pid==pid && a52top_seen[i].used<=now) used=now-a52top_seen[i].used;
    a52top_seen[i].pid=pid;a52top_seen[i].used=now;
    s->all+=used;s->n++;
    for (unsigned k=0;k<8;k++) {
        if (used<=s->top[k].used) continue;
        memmove(&s->top[k+1],&s->top[k],(7-k)*sizeof(s->top[0]));
        s->top[k].pid=pid;s->top[k].used=used;
        proc_name(pid,s->top[k].name,sizeof(s->top[k].name));
        break;
    }
    return PROC_RETURNED;
}
void a52q_top_report(unsigned seconds);
void a52q_top_report(unsigned seconds)             /* only the A52PERF thread calls this */
{
    static struct a52top s;
    char line[300];
    uint64_t ns=0;
    bzero(&s,sizeof(s));
    proc_iterate(PROC_ALLPROCLIST,a52top_proc,&s,NULL,NULL);
    absolutetime_to_nanoseconds(s.all,&ns);
    size_t k=(size_t)snprintf(line,sizeof(line),"A52TOP t=%us %u processes %llu ms CPU:",seconds,s.n,ns/NSEC_PER_MSEC);
    for (unsigned i=0;i<8 && s.top[i].used && k+48<sizeof(line);i++) {
        absolutetime_to_nanoseconds(s.top[i].used,&ns);
        k+=(size_t)snprintf(line+k,sizeof(line)-k," %s[%d] %llu",s.top[i].name,s.top[i].pid,ns/NSEC_PER_MSEC);
    }
    a52q_devlog("%s\n",line);
}
static void a52v_devlog_flush(void)
{
    size_t end=__atomic_load_n(&a52v_devlog_len,__ATOMIC_ACQUIRE);
    size_t n=end-a52v_devlog_taken;
    if (!n) return;
    vfs_context_t ctx=vfs_context_kernel();
    vnode_t vp=NULLVP;int resid=0;
    int error=vnode_open("/private/var/a52q-dev.log",O_CREAT|O_APPEND|FWRITE,0644,0,&vp,ctx);
    if (!error) {
        error=vn_rdwr(UIO_WRITE,vp,(caddr_t)(a52v_devlog_buf+a52v_devlog_taken),(int)n,0,UIO_SYSSPACE,
            IO_APPEND|IO_UNIT,vfs_context_ucred(ctx),&resid,vfs_context_proc(ctx));
        vnode_close(vp,FWRITE,ctx);
    }
    if (!error && !resid) a52v_devlog_taken=end;
    else printf("A52Q dev log: append bytes=%lu error=%d resid=%d dropped=%u\n",(unsigned long)n,error,resid,a52v_devlog_dropped);
}

/* V89r39 measurement: where the drawing thread spends its CPU time. At 90, 180 and 300 s, for
 * at most 40 s, every 5 ms while frames are being drawn: each core notes the user pc and lr if
 * that thread is running on it (in a system call: the call's place). 2000 places per window go
 * to /private/var/a52q-prof.log. Reads saved registers only. Boot-arg a52qprof=0: off. */
#define A52PROF_N 2000U
#define A52PROF_BYTES (96U*1024U)
void *volatile a52q_draw_thread;
volatile uint64_t a52q_draw_at;
static struct {uint64_t pc,lr; uint32_t cpu;} a52prof[A52PROF_N];
static uint32_t a52prof_n;
static void a52prof_look(void *target);
static void a52prof_look(void *target)               /* interrupt context, one core has the thread */
{
    if ((void *)current_thread()!=target) return;
    struct arm_saved_state *ss=get_user_regs(current_thread());
    uint32_t i=a52prof_n;
    if (!ss || i>=A52PROF_N) return;
    a52prof[i].pc=get_saved_state_pc(ss);a52prof[i].lr=get_saved_state_lr(ss);a52prof[i].cpu=(uint32_t)cpu_number();
    __atomic_store_n(&a52prof_n,i+1,__ATOMIC_RELEASE);
}
extern kern_return_t thread_terminate(thread_t);
static void a52prof_wait(uint32_t ms)
{
    assert_wait_timeout((event_t)&a52prof_n,THREAD_UNINT,ms,NSEC_PER_MSEC);
    thread_block(THREAD_CONTINUE_NULL);
}
static void a52prof_thread(void *arg __unused,wait_result_t result __unused)
{
    static const uint32_t at[3]={90,180,300};
    char *buf=kalloc_data(A52PROF_BYTES,Z_WAITOK|Z_ZERO);
    for (unsigned w=0;buf && w<3;w++) {
        uint32_t looks=0;
        while (a52v_uptime_s()<at[w]) a52prof_wait(1000);
        __atomic_store_n(&a52prof_n,0,__ATOMIC_RELEASE);
        while (a52v_uptime_s()<at[w]+40 && __atomic_load_n(&a52prof_n,__ATOMIC_ACQUIRE)<A52PROF_N) {
            uint64_t ns=0,last=a52q_draw_at,now=mach_absolute_time();
            void *t=a52q_draw_thread;
            absolutetime_to_nanoseconds(now>last ? now-last : 0,&ns);
            if (t && ns<100*NSEC_PER_MSEC) {looks++;(void)cpu_broadcast_xcall_simple(FALSE,a52prof_look,t);}
            a52prof_wait(5);
        }
        uint32_t n=__atomic_load_n(&a52prof_n,__ATOMIC_ACQUIRE);
        size_t k=(size_t)snprintf(buf,A52PROF_BYTES,"=== A52Q prof window=%u uptime_s=%u looks=%u running=%u\n",w,a52v_uptime_s(),looks,n);
        for (uint32_t i=0;i<n && k+64<A52PROF_BYTES;i++)
            k+=(size_t)snprintf(buf+k,A52PROF_BYTES-k,"%llx %llx %u\n",a52prof[i].pc,a52prof[i].lr,a52prof[i].cpu);
        vfs_context_t ctx=vfs_context_kernel();
        vnode_t vp=NULLVP;int resid=0;
        int error=vnode_open("/private/var/a52q-prof.log",O_CREAT|O_APPEND|FWRITE,0644,0,&vp,ctx);
        if (!error) {
            error=vn_rdwr(UIO_WRITE,vp,(caddr_t)buf,(int)k,0,UIO_SYSSPACE,IO_APPEND|IO_UNIT,
                vfs_context_ucred(ctx),&resid,vfs_context_proc(ctx));
            vnode_close(vp,FWRITE,ctx);
        }
        a52q_devlog("A52PROF window %u: %u looks, running %u, error %d resid %d\n",w,looks,n,error,resid);
    }
    if (buf) kfree_data(buf,A52PROF_BYTES);
    thread_terminate(current_thread());
}
static void a52prof_start(void)
{
    uint32_t on=1;thread_t thread;
    PE_parse_boot_argn("a52qprof",&on,sizeof(on));
    if (on && kernel_thread_start(a52prof_thread,NULL,&thread)==KERN_SUCCESS) thread_deallocate(thread);
}

static void a52v_sync_thread(void *arg __unused,wait_result_t result __unused)
{
    for (uint32_t round=1;;round++) {
        assert_wait_timeout((event_t)&a52v_sync_started,THREAD_UNINT,a52v_sync_seconds,NSEC_PER_SEC);
        thread_block(THREAD_CONTINUE_NULL);
        a52v_sync_round_now=round;
        a52v_sync_busy_since=a52v_uptime_s() | 1U;  /* nonzero while this round runs */
        a52v_sample(round);
        a52v_touch_log_flush();
        a52v_devlog_flush();
        int state[2]={0,0};
        vfs_iterate(0,a52v_sync_mount,state);
        int cache=state[0] ? a52q_ufs_var_sync() : 0;
        a52v_sync_busy_since=0;
        /* Bounded log: first 4 rounds, then every 20th (~10 min at 30 s). */
        if (round<=4 || round%20==0)
            printf("A52Q var sync: round=%u mounted=%d vfs_sync=%d cache=%d\n",
                round,state[0],state[1],cache);
    }
}

static void a52v_sync_start(void)
{
    uint32_t seconds=30;
    PE_parse_boot_argn("a52qvarsync",&seconds,sizeof(seconds));
    PE_parse_boot_arg_str("a52qsample",a52v_sample_names,sizeof(a52v_sample_names));
    if (!seconds || !a52v_writable || a52v_sync_started) {
        printf("A52Q var sync: periodic sync off (seconds=%u writable=%d)\n",seconds,a52v_writable);
        return;
    }
    a52v_sync_seconds=seconds;a52v_sync_started=1;
    thread_t thread;
    if (kernel_thread_start(a52v_sync_thread,NULL,&thread)!=KERN_SUCCESS) {
        a52v_sync_started=0;printf("A52Q var sync: thread start failed\n");return;
    }
    thread_deallocate(thread);
    a52v_watch_start();
    a52prof_start();
    printf("A52Q var sync: every %u s on /dev/a52var0\n",seconds);
}

static int a52v_init(DTEntry node)
{
    DTEntry root;uint64_t window[4],rw[4],nonce,root_nonce;uint32_t crc;
    dev_t device;int error;vfs_context_t ctx=vfs_context_kernel();
    if (!a52q_ufs_root_named("a52ios0") || a52q_ufs_rootdev(&device) ||
        SecureDTLookupEntry(NULL,"/a52q-ufs-root",&root)!=kSuccess ||
        !a52v_property(root,"window",rw,sizeof(rw)) ||
        !a52v_property(root,"ufs-nonce",&root_nonce,sizeof(root_nonce)) ||
        !a52v_property(node,"window",window,sizeof(window)) ||
        !a52v_property(node,"ufs-nonce",&nonce,sizeof(nonce)) || nonce!=root_nonce ||
        !a52v_property(node,"header-crc32",&crc,sizeof(crc)) ||
        !a52q_var_window_valid(rw,window)) return EINVAL;
    vnode_t source=NULL;
    error=vnode_open("/dev/ra52ufs0",FREAD,0,0,&source,ctx);
    if (error) return error;
    /* vnode_open retains both counts; keep only its open usecount. */
    if (vnode_vtype(source)!=VCHR || major(chrtoblk(vnode_specrdev(source)))!=major(device) ||
        minor(vnode_specrdev(source))!=0) {error=ENXIO;goto fail;}
    uint8_t *header=kalloc_data(4096,Z_WAITOK);
    if (!header) {error=ENOMEM;goto fail;}
    int residual=4096;
    error=vn_rdwr(UIO_READ,source,(caddr_t)header,4096,(off_t)(window[2]*4096),UIO_SYSSPACE,0,
        vfs_context_ucred(ctx),&residual,kernproc);
    uint32_t found=0xffffffffU;
    for (unsigned i=0;i<4096;i++) {
        found^=header[i];
        for (unsigned j=0;j<8;j++) found=(found>>1)^(0xedb88320U&(0U-(found&1)));
    }
    kfree_data(header,4096);
    if (error || residual || (found^0xffffffffU)!=crc) {if (!error) error=EIO;goto fail;}
    error=a52q_ufs_var_enable(window,nonce,crc,&a52v_writable);
    if (error) goto fail;
    a52v_start=window[2]*4096;a52v_source=source;
    int major_number=bdevsw_add(-1,&a52v_bdevsw);
    if (major_number<0) {error=ENXIO;goto fail;}
    a52v_device=makedev(major_number,0);a52v_nonce=nonce;
    a52v_ready=1;
    if (!devfs_make_node(makedev(major_number,0),DEVFS_BLOCK,UID_ROOT,GID_OPERATOR,
        a52v_writable ? 0660 : 0440,"a52var0")) {
        a52v_ready=0;bdevsw_remove(major_number,&a52v_bdevsw);error=ENXIO;goto fail;
    }
    vnode_put(source);
    a52v_sync_start();
    printf("A52Q var proxy: verified separate 4GiB UFS %s extent; root unchanged\n",
        a52v_writable ? "development-writable" : "read-only");return 0;
fail:
    /* vnode_close consumes both the open usecount and its iocount. */
    printf("A52Q var proxy: initialization failed error=%d; closing source\n",error);
    vnode_close(source,FREAD,ctx);return error;
}
int a52q_data_fstab(struct sysctl_req *req);
int a52q_data_fstab(struct sysctl_req *req)
{
    DTEntry node;if (SecureDTLookupEntry(NULL,"/a52q-ufs-var",&node)!=kSuccess) return 0;
    lck_mtx_lock(&a52v_init_lock);
    int error=a52v_ready ? 0 : a52v_init(node);
    lck_mtx_unlock(&a52v_init_lock);
    if (error) {printf("A52Q var proxy: publication rejected error=%d\n",error);return error;}
    /* iOS mount -P 2 selects NONROOT_PASSNO exactly. Zero skips BOTH phases. */
    struct a52v_wire entry={.spec="/dev/a52var0",.file="/private/var",.vfstype="hfs",.passno=2};
    entry.mntops[0]=entry.type[0]='r';
    entry.mntops[1]=entry.type[1]=a52v_writable ? 'w' : 'o';
    return SYSCTL_OUT(req,&entry,sizeof(entry));
}
#endif

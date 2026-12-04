/* A52Q SMP (V62): Kryo 465 = six Cortex-A55 (MPIDR 0x000-0x500) and two
 * Cortex-A76 (0x600/0x700), PSCI 1.0 CPU_ON via SMC, as on the Redmi SM7150.
 * Port of the booted Redmi SweetCPU (patches 0065/0078): legacy IOCPU,
 * one homogeneous cluster, no CPU_OFF/suspend. cpus=N selects a prefix.
 * V63: each secondary publishes CNTVCT_EL0/CNTFRQ_EL0 in initCPU; CPU0
 * brackets it with its own CNTVCT reads to log cross-core counter skew. */
#include <IOKit/IOCPU.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <arm64/proc_reg.h>
#include <machine/atomic.h>
#include <kern/clock.h>
#include <kern/processor.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>

extern "C" void sweet_secondary_entry(void);
extern "C" boolean_t sweet_cpu_signal_is_enabled(unsigned int cpu);

class A52CPU;
static A52CPU *a52_cpus[MAX_CPUS];
static uint32_t a52_cpus_registered;

/* SMCCC 1.0: x0 is the signed PSCI result; do not assume x1-x17 survive. */
static int32_t
a52_psci_cpu_on(uint64_t target, uint64_t entry, uint64_t context)
{
    register uint64_t x0 __asm__("x0") = 0xC4000003ULL;
    register uint64_t x1 __asm__("x1") = target;
    register uint64_t x2 __asm__("x2") = entry;
    register uint64_t x3 __asm__("x3") = context;
    __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) : :
        "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
        "x14", "x15", "x16", "x17", "cc", "memory");
    return (int32_t)x0;
}

class A52CPU : public IOCPU {
    OSDeclareDefaultStructors(A52CPU);
    const OSSymbol *cpuName = NULL;
    uint32_t initialized = 0; /* release/acquire publication after initCPU sends SGI */
    uint64_t startCount = 0;  /* this CPU's CNTVCT_EL0 just before initialized=1 */
    uint64_t startFreq = 0;   /* this CPU's CNTFRQ_EL0 */
public:
    static void startAll(void *arg, wait_result_t result);
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void free(void) APPLE_KEXT_OVERRIDE;
    void initCPU(bool boot) APPLE_KEXT_OVERRIDE;
    void quiesceCPU(void) APPLE_KEXT_OVERRIDE;
    kern_return_t startCPU(vm_offset_t start_paddr, vm_offset_t arg_paddr) APPLE_KEXT_OVERRIDE;
    void haltCPU(void) APPLE_KEXT_OVERRIDE;
    void signalCPU(IOCPU *target) APPLE_KEXT_OVERRIDE;
    const OSSymbol *getCPUName(void) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(A52CPU, IOCPU);

bool A52CPU::start(IOService *provider)
{
    const ml_topology_info_t *topology = ml_get_topology_info();
    OSNumber *logical = OSDynamicCast(OSNumber, provider->getProperty("logical-cpu-id"));
    OSData *reg = OSDynamicCast(OSData, provider->getProperty("reg"));
    if (logical == NULL || reg == NULL || reg->getLength() != sizeof(uint32_t) ||
        logical->unsigned32BitValue() >= topology->num_cpus) {
        return false;
    }
    const ml_topology_cpu_t *cpu = &topology->cpus[logical->unsigned32BitValue()];
    if (*(const uint32_t *)reg->getBytesNoCopy() != cpu->phys_id) {
        return false;
    }
    /* MPIDR Aff1 = core: 0x000-0x500 A55, 0x600/0x700 A76 */
    if (cpu->phys_id > 0x700 || (cpu->phys_id & 0xff) != 0 ||
        topology->num_cpus > SWEET_SMP_MAX_CPUS) {
        panic("A52Q CPU: invalid topology cpu=%u mpidr=0x%x count=%u",
            cpu->cpu_id, cpu->phys_id, topology->num_cpus);
    }
    if (cpu == topology->boot_cpu &&
        (cpu->cpu_id != 0 || cpu->phys_id != (__builtin_arm_rsr64("MPIDR_EL1") & 0xffff))) {
        panic("A52Q CPU: bootstrap topology disagrees with running CPU");
    }
    if (!IOCPU::start(provider)) {
        return false;
    }
    cpuName = OSSymbol::withCStringNoCopy(cpu->phys_id >= 0x600 ? "A52Q Cortex-A76" : "A52Q Cortex-A55");
    if (cpuName == NULL) {
        return false;
    }
    setCPUNumber(cpu->cpu_id);
    ml_processor_info_t info = {};
    info.cpu_id = reinterpret_cast<cpu_id_t>(this);
    info.phys_id = cpu->phys_id;
    info.log_id = cpu->cpu_id;
    info.cluster_id = cpu->cluster_id;
    info.cluster_type = cpu->cluster_type;
    info.l2_cache_id = cpu->l2_cache_id;
    info.l2_cache_size = cpu->l2_cache_size;
    info.l3_cache_id = cpu->l3_cache_id;
    info.l3_cache_size = cpu->l3_cache_size;
    perfmon_interrupt_handler_func pmi_handler = NULL;
    kern_return_t kr = ml_processor_register(&info, &machProcessor, &ipi_handler, &pmi_handler);
    if (kr != KERN_SUCCESS || pmi_handler != NULL) {
        panic("A52Q CPU: registration failed (%d), or unsupported PMI handler", kr);
    }
    registerService();
    __atomic_store_n(&a52_cpus[cpu->cpu_id], this, __ATOMIC_RELEASE);
    __atomic_add_fetch(&a52_cpus_registered, 1, __ATOMIC_ACQ_REL);
    if (cpu == topology->boot_cpu) {
        /* Matching must return without waiting for the startup thread. */
        thread_t thread;
        kr = kernel_thread_start(&A52CPU::startAll, NULL, &thread);
        if (kr != KERN_SUCCESS) {
            panic("A52Q CPU: startup thread failed: %d", kr);
        }
        thread_deallocate(thread);
    }
    return true;
}

void A52CPU::startAll(void *arg __unused, wait_result_t result __unused)
{
    const ml_topology_info_t *topology = ml_get_topology_info();
    uint32_t requested = 1;
    PE_parse_boot_argn("cpus", &requested, sizeof(requested));
    IOLog("A52Q CPU: requested=%u selected=%u (limit=%u)\n",
        requested, topology->num_cpus, SWEET_SMP_MAX_CPUS);
    uint64_t deadline;
    nanoseconds_to_deadline(10 * NSEC_PER_SEC, &deadline);
    while (__atomic_load_n(&a52_cpus_registered, __ATOMIC_ACQUIRE) != topology->num_cpus) {
        if (mach_absolute_time() > deadline) {
            for (unsigned int i = 0; i < topology->num_cpus; i++) {
                if (__atomic_load_n(&a52_cpus[i], __ATOMIC_ACQUIRE) == NULL) {
                    IOLog("A52Q CPU: cpu=%u NOT registered (IOKit matching timeout)\n", i);
                }
            }
            panic("A52Q CPU: CPU registration timeout");
        }
        IOSleep(1);
    }
    if (topology->boot_cpu->cpu_id != 0 || topology->boot_cpu->phys_id != 0) {
        panic("A52Q CPU: expected boot MPIDR 0 and logical CPU 0");
    }
    for (unsigned int i = 0; i < topology->num_cpus; i++) {
        A52CPU *cpu = __atomic_load_n(&a52_cpus[i], __ATOMIC_ACQUIRE);
        kern_return_t kr = processor_start(cpu->machProcessor);
        if (kr != KERN_SUCCESS) {
            panic("A52Q CPU: cpu=%u processor_start failed: %d", i, kr);
        }
        /* processor_start() is asynchronous for secondaries in this XNU.
         * Spin at most 50 ms bracketing the publication with CPU0 counter
         * reads (diagnostic only), then fall back to the sleeping wait. */
        uint64_t before = 0, after = 0, spin_end;
        nanoseconds_to_deadline(50 * NSEC_PER_MSEC, &spin_end);
        for (;;) {
            __builtin_arm_isb(ISB_SY);
            uint64_t now = __builtin_arm_rsr64("CNTVCT_EL0");
            if (__atomic_load_n(&cpu->initialized, __ATOMIC_ACQUIRE) != 0) {
                after = now;
                break;
            }
            before = now;
            if (now > spin_end) {
                break;
            }
        }
        if (i != 0 && after != 0 && before != 0) {
            uint64_t theirs = __atomic_load_n(&cpu->startCount, __ATOMIC_RELAXED);
            IOLog("A52Q CPU: cpu=%u skew lo=%lld hi=%lld ticks (in sync if both >=0) frq=%llu cpu0frq=%llu\n",
                i, (long long)(theirs - before), (long long)(after - theirs),
                cpu->startFreq, __builtin_arm_rsr64("CNTFRQ_EL0"));
        } else if (i != 0) {
            IOLog("A52Q CPU: cpu=%u skew not measured (not published within 50ms)\n", i);
        }
        nanoseconds_to_deadline(5 * NSEC_PER_SEC, &deadline);
        while (__atomic_load_n(&cpu->initialized, __ATOMIC_ACQUIRE) == 0 ||
            !sweet_cpu_signal_is_enabled(i)) {
            if (mach_absolute_time() > deadline) {
                IOLog("A52Q CPU: cpu=%u mpidr=0x%x NOT alive after 5s\n",
                    i, topology->cpus[i].phys_id);
                panic("A52Q CPU: cpu=%u startup timeout (reset/MMU/GIC/SGI)", i);
            }
            IOSleep(1);
        }
        IOLog("A52Q CPU: cpu=%u mpidr=0x%x came alive; SGI1 OK\n",
            i, topology->cpus[i].phys_id);
    }
    /* Publish exactly once, after every selected CPU has completed initCPU(). */
    ml_cpu_init_completed();
    __atomic_load_n(&a52_cpus[topology->boot_cpu->cpu_id], __ATOMIC_ACQUIRE)->cpusRunning();
    IOService::publishResource(gIOAllCPUInitializedKey, kOSBooleanTrue);
    ml_set_max_cpus(topology->max_cpu_id + 1);
    IOLog("A52Q CPU: %u/%u CPUs initialized, SGI1 verified\n",
        topology->num_cpus, topology->num_cpus);
    thread_terminate(current_thread());
}

void A52CPU::initCPU(bool boot)
{
    if (!boot) {
        panic("A52Q CPU: cpu=%u resume is not implemented", getCPUNumber());
    }
    assert(cpu_number() == (int)getCPUNumber());
    ml_broadcast_cpu_event(CPU_BOOTED, getCPUNumber());
    /* Secondary startup runs at splsched: queue the self-IPI and return.
     * startAll waits for its delivery after the startup thread unmasks IRQs.
     * Waiting here with DAIF.I set would deadlock every secondary. */
    signalCPU(this);
    setCPUState(kIOCPUStateRunning);
    kprintf("A52Q CPU: cpu=%u entered initCPU mpidr=0x%llx EL%llu IRQs=%u\n",
        getCPUNumber(), __builtin_arm_rsr64("MPIDR_EL1") & 0xffffULL,
        __builtin_arm_rsr64("CurrentEL") >> 2, ml_get_interrupts_enabled());
    startFreq = __builtin_arm_rsr64("CNTFRQ_EL0");
    __builtin_arm_isb(ISB_SY);
    startCount = __builtin_arm_rsr64("CNTVCT_EL0");
    __atomic_store_n(&initialized, 1, __ATOMIC_RELEASE);
}

void A52CPU::signalCPU(IOCPU *target)
{
    const ml_topology_info_t *topology = ml_get_topology_info();
    unsigned int logical = target->getCPUNumber();
    if (logical >= topology->num_cpus) {
        panic("A52Q CPU: invalid SGI target %u", logical);
    }
    /* Use the TARGET affinity, including Aff1, never the sender's MPIDR. */
    uint64_t mpidr = topology->cpus[logical].phys_id;
    unsigned int aff0 = mpidr & 0xff;
    if (aff0 >= 16) {
        panic("A52Q CPU: SGI target requires unsupported range selector");
    }
    uint64_t sgi = (((mpidr >> 32) & 0xff) << 48) |
        (((mpidr >> 16) & 0xff) << 32) | (((mpidr >> 8) & 0xff) << 16) |
        ((uint64_t)SWEET_IPI_SGI << 24) | (1ULL << aff0);
    __builtin_arm_dsb(DSB_ISHST);
    __builtin_arm_wsr64("ICC_SGI1R_EL1", sgi);
    __builtin_arm_isb(ISB_SY);
}

kern_return_t A52CPU::startCPU(vm_offset_t start_paddr, vm_offset_t arg_paddr)
{
    const ml_topology_cpu_t *cpu = &ml_get_topology_info()->cpus[getCPUNumber()];
    /* cpu_start() passes NULL,NULL: x20/x21 are set by LowResetVectorBase. */
    if (start_paddr != 0 || arg_paddr != 0 || cpu->phys_id == 0 ||
        __atomic_load_n(&initialized, __ATOMIC_ACQUIRE) != 0) {
        panic("A52Q CPU: cpu=%u unsupported restart", getCPUNumber());
    }
    vm_offset_t entry = ml_static_vtop((vm_offset_t)&sweet_secondary_entry);
    IOLog("A52Q CPU: cpu=%u CPU_ON target=0x%x entry_pa=0x%llx context=%u\n",
        getCPUNumber(), cpu->phys_id, (uint64_t)entry, getCPUNumber());
    __builtin_arm_dsb(DSB_SY);
    int32_t rc = a52_psci_cpu_on(cpu->phys_id, entry, getCPUNumber());
    IOLog("A52Q CPU: cpu=%u PSCI CPU_ON rc=%d\n", getCPUNumber(), rc);
    /* cpu_start() discards PE_cpu_start's return; do not silently carry on. */
    if (rc != 0) {
        panic("A52Q CPU: cpu=%u NOT alive: PSCI CPU_ON rc=%d", getCPUNumber(), rc);
    }
    return KERN_SUCCESS;
}

void A52CPU::quiesceCPU(void) { panic("A52Q CPU: quiesce is not implemented"); }
void A52CPU::haltCPU(void) { panic("A52Q CPU: halt/suspend is not implemented"); }
const OSSymbol *A52CPU::getCPUName(void) { return cpuName; }
void A52CPU::free(void)
{
    OSSafeReleaseNULL(cpuName);
    IOCPU::free();
}

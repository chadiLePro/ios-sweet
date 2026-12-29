/* A52Q CPU bootstrap and measured-cache software query; no Apple hardware. */
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSBoolean.h>
#include <IOKit/IOUserClient.h>
#include <kern/task.h>
#include <kern/task_ref.h>
#include <kern/thread.h>
#include <sys/proc.h>
#include <pexpert/pexpert.h>
#include "a52q_boot_cache_policy.h"
#include "A52DevelopmentPower.cpp"

/* V85: launchd_cache_loader, or a measured caller of the XPC extension cache query. */
extern "C" int a52q_amfi_query_client_allowed(void);
extern "C" int a52q_boot_cache_query(const uint8_t *, size_t);

/* Compatibility name requested by the measured 20H392 loader. This is not
 * Apple's AMFI implementation: only its observed local cache query exists. */
class AppleMobileFileIntegrityUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleMobileFileIntegrityUserClient);
    task_t ownerTask = TASK_NULL;
public:
    using IOUserClient::initWithTask;
    bool initWithTask(task_t, void *, UInt32, OSDictionary *) APPLE_KEXT_OVERRIDE;
    void free(void) APPLE_KEXT_OVERRIDE;
    IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
    IOReturn externalMethod(uint32_t, IOExternalMethodArguments *,
        IOExternalMethodDispatch *, OSObject *, void *) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(AppleMobileFileIntegrityUserClient, IOUserClient);

bool AppleMobileFileIntegrityUserClient::initWithTask(task_t task, void *security,
    UInt32 type, OSDictionary *properties __unused)
{
    if (type != 0 || task == TASK_NULL || task != current_task() ||
        !a52q_amfi_query_client_allowed()) return false;
    /* Ignore caller-supplied properties; no user-controlled dispatch/entitlements. */
    if (!IOUserClient::initWithTask(task, security, type)) return false;
    ownerTask = task;
    task_reference(ownerTask);
    return true;
}

void AppleMobileFileIntegrityUserClient::free(void)
{
    if (ownerTask != TASK_NULL) {
        task_deallocate(ownerTask);
        ownerTask = TASK_NULL;
    }
    IOUserClient::free();
}

IOReturn AppleMobileFileIntegrityUserClient::clientClose(void)
{
    terminate();
    return kIOReturnSuccess;
}

IOReturn AppleMobileFileIntegrityUserClient::externalMethod(uint32_t selector,
    IOExternalMethodArguments *arguments, IOExternalMethodDispatch *dispatch __unused,
    OSObject *target __unused, void *reference __unused)
{
    if (current_task() != ownerTask || !a52q_amfi_query_client_allowed())
        return kIOReturnNotPrivileged;
    if (selector != A52Q_BOOT_CACHE_SELECTOR) return kIOReturnUnsupported;
    if (!arguments || arguments->scalarInputCount != 1 || !arguments->scalarInput ||
        !arguments->structureInput) return kIOReturnBadArgument;
    if (!a52q_boot_cache_request_valid(selector, arguments->scalarInputCount,
        arguments->scalarInput[0], arguments->structureInputSize,
        arguments->scalarOutputCount, arguments->structureOutputSize,
        arguments->structureInputDescriptor != nullptr ||
        arguments->structureOutputDescriptor != nullptr || arguments->structureOutputDescriptorSize != 0,
        arguments->asyncWakePort != MACH_PORT_NULL || arguments->asyncReferenceCount != 0))
        return kIOReturnBadArgument;
    return a52q_boot_cache_query((const uint8_t *)arguments->structureInput,
        arguments->structureInputSize) ? kIOReturnSuccess : kIOReturnNotFound;
}

class AppleMobileFileIntegrity : public IOService {
    OSDeclareDefaultStructors(AppleMobileFileIntegrity);
public:
    IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) APPLE_KEXT_OVERRIDE;
    IOReturn newUserClient(task_t, void *, UInt32, IOUserClient **) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(AppleMobileFileIntegrity, IOService);

IOReturn AppleMobileFileIntegrity::newUserClient(task_t task, void *security,
    UInt32 type, IOUserClient **handler)
{
    return newUserClient(task, security, type, nullptr, handler);
}

IOReturn AppleMobileFileIntegrity::newUserClient(task_t task, void *security,
    UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    if (type != 0) return kIOReturnUnsupported;
    if (task != current_task() || !a52q_amfi_query_client_allowed()) {
        IOLog("A52Q local AMFI: connection identity/owner rejected\n");
        return kIOReturnNotPrivileged;
    }
    AppleMobileFileIntegrityUserClient *client = new AppleMobileFileIntegrityUserClient;
    if (!client) return kIOReturnNoMemory;
    if (!client->initWithTask(task, security, type, properties) || !client->attach(this)) {
        client->release();
        return kIOReturnNotPrivileged;
    }
    if (!client->start(this)) {
        client->detach(this);
        client->release();
        return kIOReturnNoResources;
    }
    *handler = client;
    IOLog("A52Q local AMFI: measured cache-query connection opened\n");
    return kIOReturnSuccess;
}

/* A52Q_EMPTY_KEYSTORE_BEGIN
 * V22: keybagd cannot discover AppleKeyStore. This empty discovery probe lets
 * its real no-bag path run. It is NOT an unlocked bag, keychain or SEP emulator.
 * No file, key, bag handle, lock state or crypto operation is implemented.
 */
/* Explicit opt-in development compatibility, not SEP/data protection. */
static IOReturn
a52q_dev_keybag_request(uint32_t selector, IOExternalMethodArguments *a, unsigned *state)
{
    if (!a || a->version != kIOExternalMethodArgumentsCurrentVersion ||
        a->asyncWakePort || a->asyncReferenceCount || a->structureInputSize ||
        a->structureInputDescriptor || a->structureOutputDescriptor ||
        a->structureOutputDescriptorSize || a->structureVariableOutputData ||
        a->scalarInputCount > 4 || (a->scalarInputCount && !a->scalarInput))
        return kIOReturnBadArgument;
    if (__atomic_load_n(state, __ATOMIC_ACQUIRE) != 1) return kIOReturnNotOpen;
    if (selector == 14 || selector == 7) {
        if (a->structureOutputSize || a->scalarOutputCount != 1 || !a->scalarOutput ||
            a->scalarInputCount > 1 || (a->scalarInputCount && a->scalarInput[0]))
            return kIOReturnBadArgument;
        a->scalarOutput[0] = selector == 14 ? 0 : 4; /* fixed system handle; unlocked-since-boot */
        return kIOReturnSuccess;
    }
    if (selector == 17) {
        if (!a->structureOutput || a->scalarOutputCount || a->scalarInputCount > 1 ||
            (a->scalarInputCount && a->scalarInput[0])) return kIOReturnBadArgument;
        /* libaks decode_extended_state: DER SET of eight key/integer pairs. */
        const char *keys[] = {"ss", "sls", "sb", "sfa", "sgs", "sas", "sgpe", "srcd"};
        uint8_t der[128] = {0x31, 0};
        unsigned used = 2;
        for (unsigned k = 0; k < 8; k++) {
            unsigned n = (unsigned)strlen(keys[k]);
            der[used++] = 0x30; der[used++] = (uint8_t)(n + 5);
            der[used++] = 0x0c; der[used++] = (uint8_t)n;
            memcpy(der + used, keys[k], n); used += n;
            der[used++] = 0x02; der[used++] = 1; der[used++] = k == 0 ? 4 : 0;
        }
        der[1] = (uint8_t)(used - 2);
        if (a->structureOutputSize < used) return kIOReturnBadArgument;
        memcpy(a->structureOutput, der, used);
        a->structureOutputSize = used;
        return kIOReturnSuccess;
    }
    /* State setters in upstream libaks' no-passcode development profile.
     * They cannot create/save/load/wrap/unwrap key material. */
    switch (selector) {
    case 4: case 5: case 9: case 12: case 13: case 26: case 27: case 55: case 102:
        if (a->scalarOutputCount || a->structureOutputSize) return kIOReturnBadArgument;
        return kIOReturnSuccess;
    default:
        return kIOReturnUnsupported;
    }
}

static IOReturn
a52q_aks_probe_request(uint32_t selector, IOExternalMethodArguments *a,
    bool owner, unsigned *state, bool development = false)
{
    if (!owner) return kIOReturnNotPrivileged;
    if (development && selector != 0) return a52q_dev_keybag_request(selector, a, state);
    if (selector != 0 && selector != 14) return kIOReturnUnsupported;
    if (!a || a->version != kIOExternalMethodArgumentsCurrentVersion ||
        a->asyncWakePort != MACH_PORT_NULL || a->asyncReferenceCount ||
        a->structureInputSize || a->structureOutputSize ||
        a->structureInputDescriptor || a->structureOutputDescriptor ||
        a->structureOutputDescriptorSize || a->structureVariableOutputData ||
        a->scalarInputCount) return kIOReturnBadArgument;
    if (selector == 0) {
        if (a->scalarOutputCount) return kIOReturnBadArgument;
        unsigned expected = 0;
        if (!__atomic_compare_exchange_n(state, &expected, 1U, false,
            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return kIOReturnNotOpen;
        return kIOReturnSuccess; /* Only an actual per-connection handshake. */
    }
    if (a->scalarOutputCount != 1 || !a->scalarOutput) return kIOReturnBadArgument;
    if (__atomic_load_n(state, __ATOMIC_ACQUIRE) != 1) return kIOReturnNotOpen;
    /* Leave output handle untouched: no bag exists and none was loaded. */
    return kIOReturnNotFound;
}

static void
a52q_aks_probe_trace(uint32_t selector, IOReturn result, bool development = false)
{
    char name[32];
    proc_selfname(name, sizeof(name));
    if (strcmp(name, "keybagd")) return;
    static unsigned events;
    unsigned sequence = __atomic_fetch_add(&events, 1U, __ATOMIC_RELAXED) + 1U;
    if (sequence > 80) return;
    char body[120];
    snprintf(body, sizeof(body), "aks/%u selector=%u result=0x%08x bag=%s",
        sequence, selector, (unsigned)result, development ? "development-unlocked" : "absent");
    uint32_t crc = 0xffffffffU;
    for (unsigned i = 0; body[i]; i++) {
        crc ^= (uint8_t)body[i];
        for (unsigned bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1)));
    }
    for (unsigned copy = 0; copy < 3; copy++)
        IOLog("A52KB1 %s %08x\n", body, crc ^ 0xffffffffU);
}

class A52EmptyKeyStoreUserClient : public IOUserClient {
    OSDeclareDefaultStructors(A52EmptyKeyStoreUserClient);
    task_t ownerTask = TASK_NULL;
    unsigned sessionState = 0; /* connection state */
    bool development = false;
public:
    using IOUserClient::initWithTask;
    bool initWithTask(task_t, void *, UInt32, OSDictionary *) APPLE_KEXT_OVERRIDE;
    void free(void) APPLE_KEXT_OVERRIDE;
    IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
    IOReturn externalMethod(uint32_t, IOExternalMethodArguments *,
        IOExternalMethodDispatch *, OSObject *, void *) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(A52EmptyKeyStoreUserClient, IOUserClient);

bool A52EmptyKeyStoreUserClient::initWithTask(task_t task, void *security,
    UInt32 type, OSDictionary *properties __unused)
{
    if (type || task == TASK_NULL || task != current_task()) return false;
    if (!IOUserClient::initWithTask(task, security, type)) return false;
    int enabled = 0;
    development = PE_parse_boot_argn("a52q_dev_keybag", &enabled, sizeof(enabled)) && enabled == 1;
    ownerTask = task;
    task_reference(ownerTask);
    return true;
}

void A52EmptyKeyStoreUserClient::free(void)
{
    if (ownerTask != TASK_NULL) {
        task_deallocate(ownerTask);
        ownerTask = TASK_NULL;
    }
    IOUserClient::free();
}

IOReturn A52EmptyKeyStoreUserClient::clientClose(void)
{
    __atomic_store_n(&sessionState, 2U, __ATOMIC_RELEASE);
    terminate();
    return kIOReturnSuccess;
}

IOReturn A52EmptyKeyStoreUserClient::externalMethod(uint32_t selector,
    IOExternalMethodArguments *a, IOExternalMethodDispatch *dispatch __unused,
    OSObject *target __unused, void *reference __unused)
{
    IOReturn result = a52q_aks_probe_request(selector, a,
        ownerTask != TASK_NULL && current_task() == ownerTask, &sessionState, development);
    a52q_aks_probe_trace(selector, result, development);
    return result;
}

/* Matching compatibility name only. No Apple hardware is claimed. */
class AppleKeyStore : public IOService {
    OSDeclareDefaultStructors(AppleKeyStore);
public:
    IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) APPLE_KEXT_OVERRIDE;
    IOReturn newUserClient(task_t, void *, UInt32, IOUserClient **) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(AppleKeyStore, IOService);

IOReturn AppleKeyStore::newUserClient(task_t task, void *security,
    UInt32 type, IOUserClient **handler)
{
    return newUserClient(task, security, type, nullptr, handler);
}

IOReturn AppleKeyStore::newUserClient(task_t task, void *security,
    UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    if (type) return kIOReturnUnsupported;
    if (task == TASK_NULL || task != current_task()) return kIOReturnNotPrivileged;
    A52EmptyKeyStoreUserClient *client = new A52EmptyKeyStoreUserClient;
    if (!client) return kIOReturnNoMemory;
    if (!client->initWithTask(task, security, type, properties) || !client->attach(this)) {
        client->release();
        return kIOReturnNotPrivileged;
    }
    if (!client->start(this)) {
        client->detach(this);
        client->release();
        return kIOReturnNoResources;
    }
    *handler = client;
    return kIOReturnSuccess;
}

static void
a52q_aks_probe_register(IOService *platform)
{
    char root[32] = {0};
    if (!PE_parse_boot_argn("rd", root, sizeof(root))) return;
    root[sizeof(root) - 1] = '\0';
    if (strcmp(root, "a52ios0")) return; /* No provider for diagnostic RAM roots. */
    AppleKeyStore *probe = new AppleKeyStore;
    if (!probe) return;
    bool attached = false;
    if (probe->init() && (attached = probe->attach(platform)) && probe->start(platform)) {
        probe->setProperty("A52QEmptyKeyStoreProbe", kOSBooleanTrue);
        probe->registerService();
        IOLog("A52Q KeyStore: empty discovery probe registered; no keybags or crypto\n");
    } else {
        if (attached) probe->detach(platform);
        IOLog("A52Q KeyStore: empty discovery probe registration failed\n");
    }
    probe->release();
}
/* A52Q_EMPTY_KEYSTORE_END */

/* C AMFI callback bridge. OSBoolean's public singleton API preserves the
 * ownership/type expected by IOUserClient::copyClientEntitlement. This
 * function makes no policy decision; the C caller checks the exact signed
 * mount process, key and actual read-only root before calling it. */
extern "C" void *a52q_copy_bindfs_true(void);
extern "C" void *a52q_copy_bindfs_true(void)
{
    if (!kOSBooleanTrue) return nullptr;
    kOSBooleanTrue->retain();
    return kOSBooleanTrue;
}

/* V78: IOKit-quiet diagnostic. On V77, Settings > About hung in
 * SystemConfiguration's "Waiting for IOKit to quiesce (or timeout)": configd's
 * InterfaceNamer only publishes *QUIET* once the service plane's busy count
 * reaches zero, and it never did. Read-only: at 20, 45, 90 and 180 s log each
 * service whose own busy count (its busy state minus that of the children it
 * provides) is non-zero, to the console and /private/var/a52q-dev.log. */
extern "C" void a52q_devlog(const char *fmt, ...);
extern "C" int a52q_iokit_daemon_fallback(void);
extern "C" int a52q_boot_fast(void);       /* V89r37, below */

/* V81: CPU/L3 performance. The live DT has qcom,clk-cpu-osm-atoll at
 * 0x18321000 (L3), 0x18323000 (pwrcl, cpu0-5) and 0x18325800 (perfcl,
 * cpu6-7), 0x1400 each. Nothing in this kernel ever voted a frequency, so
 * the clusters stayed where the bootloader left them. Like Linux
 * clk-cpu-osm (v2 register map), read the LUT (FREQ_REG 0x110 + 32*i: src
 * bits 31:30, core count 18:16, L-value 7:0; a repeated L-value ends it)
 * and write the highest all-core index to DCVS_PERF_STATE_DESIRED (0x920 +
 * 4*n). OSM/CPRh sequence the voltage and LMh still limits in hardware.
 * Boot-arg a52qosm=0: log only. */
extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
#define A52OSM_ENABLE        0x0
#define A52OSM_CORE_DCVS     0xbc
#define A52OSM_FREQ          0x110
#define A52OSM_DESIRED       0x920
#define A52OSM_CYCLES        0x9c0
#define A52OSM_TABLE         40
struct a52q_osm_domain {
    const char *name;
    uint64_t phys;
    unsigned cores;
    volatile uint32_t *regs;
    unsigned entries, chosen, per_core, enabled;
    uint32_t boot_desired;
    uint32_t mhz[A52OSM_TABLE];
    uint8_t cc[A52OSM_TABLE];
};
static a52q_osm_domain a52q_osm[3] = {
    {"l3", 0x18321000ULL, 1, NULL, 0, 0, 0, 0, 0, {0}, {0}},
    {"pwrcl", 0x18323000ULL, 6, NULL, 0, 0, 0, 0, 0, {0}, {0}},
    {"perfcl", 0x18325800ULL, 2, NULL, 0, 0, 0, 0, 0, {0}, {0}},
};
static void a52q_osm_start(void);
static void a52q_osm_report(unsigned seconds);

static void
a52q_osm_start(void)
{
    unsigned apply = 1;
    PE_parse_boot_argn("a52qosm", &apply, sizeof(apply));
    /* V82: on V81 perfcl read ENABLE bit 0 clear, so it was skipped, yet its
     * cycle counter ran (65.8M-70.8M per 100 ms, i.e. about LUT index 0, 652
     * MHz) next to a valid 13-entry LUT (652..2323 MHz). Vote perfcl
     * anyway; a52qosmbig=0 restores the V81 behaviour. */
    unsigned big = 1;
    PE_parse_boot_argn("a52qosmbig", &big, sizeof(big));
    for (unsigned d = 0; d < 3; d++) {
        a52q_osm_domain *o = &a52q_osm[d];
        o->regs = (volatile uint32_t *)ml_io_map((vm_offset_t)o->phys, 0x1400);
        if (!o->regs) continue;
        o->enabled = o->regs[A52OSM_ENABLE / 4] & 1;
        o->per_core = o->regs[A52OSM_CORE_DCVS / 4] & 1;
        o->boot_desired = o->regs[A52OSM_DESIRED / 4];
        uint32_t prev_l = 0xffffffffU;
        unsigned max_cc = 0;
        for (unsigned i = 0; i < A52OSM_TABLE; i++) {
            uint32_t v = o->regs[(A52OSM_FREQ + 32 * i) / 4];
            uint32_t src = (v >> 30) & 3, lval = v & 0xff, cc = (v >> 16) & 7;
            if (i > 0 && lval == prev_l) break;
            prev_l = lval;
            o->mhz[i] = src ? (uint32_t)((19200000ULL * lval) / 1000000ULL) : 300;
            o->cc[i] = (uint8_t)cc;
            if (cc > max_cc) max_cc = cc;
            o->entries = i + 1;
        }
        o->chosen = 0;
        for (unsigned i = 0; i < o->entries; i++) {
            if (o->cc[i] == max_cc && o->mhz[i] >= o->mhz[o->chosen]) o->chosen = i;
        }
        bool ok = (o->enabled || (big && d == 2)) && o->entries >= 2 && o->mhz[o->chosen] >= 300 && o->mhz[o->chosen] <= 3000;
        IOLog("A52OSM %s en=%u percore=%u entries=%u boot_desired=%u max=%u:%uMHz cc=%u apply=%u ok=%d\n",
            o->name, o->enabled, o->per_core, o->entries, o->boot_desired, o->chosen, o->mhz[o->chosen],
            o->cc[o->chosen], apply, ok ? 1 : 0);
        if (!apply || !ok) continue;
        unsigned n = o->per_core ? o->cores : 1;
        for (unsigned c = 0; c < n; c++) o->regs[A52OSM_DESIRED / 4 + c] = o->chosen;
        __asm__ volatile("dsb sy" ::: "memory");
    }
}

static void
a52q_osm_report(unsigned seconds)
{
    for (unsigned d = 0; d < 3; d++) {
        a52q_osm_domain *o = &a52q_osm[d];
        if (!o->regs) continue;
        char table[200];
        unsigned len = 0;
        table[0] = 0;
        for (unsigned i = 0; i < o->entries && len < sizeof(table) - 12; i++) {
            len += snprintf(table + len, sizeof(table) - len, "%s%u/%u", i ? "," : "", o->mhz[i], o->cc[i]);
        }
        uint32_t c0 = o->regs[A52OSM_CYCLES / 4];
        IODelay(100000);
        uint32_t c1 = o->regs[A52OSM_CYCLES / 4];
        a52q_devlog("A52OSM t=%us %s en=%u percore=%u boot_desired=%u chosen=%u desired0=%u cycles100ms=%u lut=%s\n",
            seconds, o->name, o->enabled, o->per_core, o->boot_desired, o->chosen,
            o->regs[A52OSM_DESIRED / 4], c1 - c0, table);
    }
}

static void a52q_busy_scan(unsigned seconds);
static void a52q_busy_thread(void *arg, wait_result_t result);
static void a52q_busy_start(void);

static void
a52q_busy_scan(unsigned seconds)
{
    IOService *root = IOService::getServiceRoot();
    unsigned total = root ? (unsigned)root->getBusyState() : 0, busy = 0, logged = 0;
    IORegistryIterator *it = IORegistryIterator::iterateOver(gIOServicePlane, kIORegistryIterateRecursively);
    if (it) {
        IORegistryEntry *entry;
        while ((entry = it->getNextObject())) {
            IOService *service = OSDynamicCast(IOService, entry);
            if (!service) continue;
            UInt32 state = service->getBusyState();
            if (!state) continue;
            busy++;
            UInt32 children = 0;
            OSIterator *ci = service->getChildIterator(gIOServicePlane);
            if (ci) {
                OSObject *object;
                while ((object = ci->getNextObject())) {
                    IOService *child = OSDynamicCast(IOService, object);
                    if (child && child->getProvider() == service) children += child->getBusyState();
                }
                ci->release();
            }
            if (state <= children || logged >= 32) continue;
            logged++;
            IOService *provider = service->getProvider();
            IOLog("A52BUSY t=%us id=0x%llx class=%s name=%s own=%u busy=%u state=0x%x inactive=%d provider=%s\n",
                seconds, service->getRegistryEntryID(), service->getMetaClass()->getClassName(),
                service->getName(), (unsigned)(state - children), (unsigned)state,
                (unsigned)service->getState(), service->isInactive() ? 1 : 0,
                provider ? provider->getMetaClass()->getClassName() : "-");
            a52q_devlog("A52BUSY t=%us id=0x%llx class=%s name=%s own=%u busy=%u state=0x%x inactive=%d provider=%s\n",
                seconds, service->getRegistryEntryID(), service->getMetaClass()->getClassName(),
                service->getName(), (unsigned)(state - children), (unsigned)state,
                (unsigned)service->getState(), service->isInactive() ? 1 : 0,
                provider ? provider->getMetaClass()->getClassName() : "-");
        }
        it->release();
    }
    IOLog("A52BUSY t=%us root=%u busy-services=%u logged=%u\n", seconds, total, busy, logged);
    a52q_devlog("A52BUSY t=%us root=%u busy-services=%u logged=%u\n", seconds, total, busy, logged);
}

static void
a52q_busy_thread(void *arg __unused, wait_result_t result __unused)
{
    static const unsigned at[] = {20, 45, 60, 90, 180};
    unsigned now = 0;
    /* V89r37: iOS starts at about 12 s. In trial 14 its keybag step waited for this hold and
     * driverkitd only starts after that step, so nothing moved until the 60 s release. */
    if (a52q_boot_fast()) {
        IOSleep(18 * 1000);
        now = 18;
        int released = a52q_iokit_daemon_fallback();
        a52q_devlog("A52IOKITD: fallback release=%d at %us\n", released, now);
    }
    for (unsigned i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
        IOSleep((at[i] - now) * 1000);
        now = at[i];
        a52q_busy_scan(now);
        if (now == 20 || now == 180) a52q_osm_report(now);
        /* V79: if no IOKit daemon has released the StartIOKitMatching hold
         * by 60 s, release it once (no-op if driverkitd already did). */
        if (now == 60) {
            int released = a52q_iokit_daemon_fallback();
            IOLog("A52IOKITD: fallback release=%d at %us\n", released, now);
            a52q_devlog("A52IOKITD: fallback release=%d at %us\n", released, now);
        }
    }
}

/*
 * V88 speed experiment, staged inside one boot so a single trial compares:
 *   stage 0 (0..90 s)    baseline (V87 behaviour)
 *   stage 1 (90..150 s)  + RPMh BCM max vote for DDR/LLCC (a52qddr=0 skips)
 *   stage 2 (150 s ..)   + write-combining panel push (a52qfbwc=0 skips)
 * A52PERF lines (console + /var/a52q-dev.log) every 10 s up to 300 s.
 */
extern "C" int sweet_rpmh_bcm_max(void);
extern "C" int a52q_ui_set_fast(int);
extern "C" void a52q_ui_perf_report(unsigned, unsigned);
extern "C" void a52q_top_report(unsigned); /* V89r37: CPU time per process */
extern "C" int a52q_gpu_probe_start(void); /* GPU phase 1; no-op unless a52qgpu=N */
extern "C" void a52q_heartbeat(unsigned);   /* V89r20: RAM-console freeze heartbeat */
extern "C" void a52q_metal_kick(void);      /* V89r20: restart a52qmtlkick processes */
extern "C" bool a52q_v2_ready(void);
static void a52q_perf_thread(void *arg, wait_result_t result);

/* V89r37 faster start, boot-arg a52qboot=1. bsd_init (IOKitInitializeTime) waits up to
 * 30 s for the resource IORTC, a clock chip driver this port does not have, before it
 * starts iOS. The GPU is started in that time and the resource is published when it is
 * done, so iOS finds Metal at once and backboardd need not be restarted. The 30 s limit
 * stays: a GPU start that hangs or fails delays iOS no longer than before. */
extern "C" int a52q_boot_ddr_done(void);
extern "C" void a52q_boot_gpu_done(int metal);
extern "C" void *initproc;                 /* bsd_init.c: launchd, NULL until it exists */
static int a52boot_ddr, a52boot_early;

extern "C" int
a52q_boot_fast(void)
{
    unsigned v = 0;
    return PE_parse_boot_argn("a52qboot", &v, sizeof(v)) && v == 1;
}

extern "C" int
a52q_boot_ddr_done(void)
{
    return __atomic_load_n(&a52boot_ddr, __ATOMIC_ACQUIRE);
}

extern "C" void
a52q_boot_gpu_done(int metal)
{
    if (!a52q_boot_fast()) return;
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    bool early = initproc == NULL;
    if (metal && early) __atomic_store_n(&a52boot_early, 1, __ATOMIC_RELEASE);
    a52q_devlog("A52BOOT: GPU start ended at %llu ms, Metal %s, %s iOS; clock wait released\n",
        ns / NSEC_PER_MSEC, metal ? "ready" : "NOT ready", early ? "before" : "after");
    IOService::publishResource("IORTC", kOSBooleanTrue);
}

static void
a52q_perf_thread(void *arg __unused, wait_result_t result __unused)
{
    /* V89: both V88 speed steps as early as they can succeed (DDR/LLCC vote
     * retried while RPMh is busy or not yet mapped; WC alias once the panel
     * mapping exists), then a report every 30 s for one hour. */
    unsigned ddr = 1, wc = 1, stage = 0;
    unsigned ddr_tries = 0;
    unsigned mtl = 0, kick_at = 0;
    bool kicked = false, quick = a52q_boot_fast();
    const unsigned first = quick ? 5 : 20;
    PE_parse_boot_argn("a52qddr", &ddr, sizeof(ddr));
    PE_parse_boot_argn("a52qfbwc", &wc, sizeof(wc));
    PE_parse_boot_argn("sweetmtl", &mtl, sizeof(mtl));
    /* V89r37: the vote before the first 5 s round, once a second while RPMh is busy. */
    for (unsigned i = 0; quick && ddr == 1 && i < 4; i++) {
        IOSleep(1000);
        int err = sweet_rpmh_bcm_max();
        ddr_tries++;
        a52q_devlog("A52PERF early DDR/LLCC max vote errno=%d try=%u\n", err, ddr_tries);
        if (!err) {
            ddr = 2;
            stage |= 1;
        } else if (err != 16 /* EBUSY */) {
            ddr = 0;
        }
    }
    if (ddr != 1) __atomic_store_n(&a52boot_ddr, 1, __ATOMIC_RELEASE);
    for (unsigned now = 5; now <= 3600; now += 5) {
        IOSleep(5 * 1000);
        a52q_heartbeat(now);
        if (!kicked && __atomic_load_n(&a52boot_early, __ATOMIC_ACQUIRE)) {
            a52q_devlog("A52BOOT: Metal was ready before iOS, no restart of backboardd\n");
            kicked = true;
        }
        /* V89r20: Metal clients that started before the accelerator restart once, 10 s after it is ready. */
        if (mtl == 2 && !kicked && a52q_v2_ready()) {
            if (!kick_at) {
                kick_at = now + 10;
            } else if (now >= kick_at) {
                IOLog("A52PERF t=%us Metal ready: restarting a52qmtlkick processes\n", now);
                a52q_metal_kick();
                kicked = true;
            }
        }
        if (ddr == 1 && now >= first) {
            int err = sweet_rpmh_bcm_max();
            ddr_tries++;
            IOLog("A52PERF t=%us DDR/LLCC max vote errno=%d try=%u\n", now, err, ddr_tries);
            a52q_devlog("A52PERF t=%us DDR/LLCC max vote errno=%d try=%u\n", now, err, ddr_tries);
            if (!err) {
                ddr = 2;
                stage |= 1;
            } else if (err != 16 /* EBUSY */ || ddr_tries >= 20) {
                ddr = 0; /* a real failure: never retry an uncertain RPMh transaction */
            }
            if (ddr != 1) __atomic_store_n(&a52boot_ddr, 1, __ATOMIC_RELEASE);
        }
        if (wc == 1 && now >= first) {
            int fast = a52q_ui_set_fast(1);
            if (fast == 1 || now >= 120) {
                IOLog("A52PERF t=%us write-combining push=%d\n", now, fast);
                a52q_devlog("A52PERF t=%us write-combining push=%d\n", now, fast);
                wc = fast == 1 ? 2 : 0;
                if (fast == 1) stage |= 2;
            }
        }
        if (now % 30 == 0) a52q_ui_perf_report(now, stage);
        if (now % 60 == 0) a52q_top_report(now);
    }
}

static void
a52q_busy_start(void)
{
    int ui = 0;
    if (!PE_parse_boot_argn("a52q_ui", &ui, sizeof(ui)) || ui != 1) return;
    thread_t thread;
    if (kernel_thread_start(a52q_busy_thread, NULL, &thread) != KERN_SUCCESS) {
        IOLog("A52BUSY: diagnostic thread start failed\n");
        return;
    }
    thread_deallocate(thread);
    if (kernel_thread_start(a52q_perf_thread, NULL, &thread) != KERN_SUCCESS) {
        IOLog("A52PERF: thread start failed\n");
        return;
    }
    thread_deallocate(thread);
}

class A52PlatformExpert : public IODTPlatformExpert {
    OSDeclareDefaultStructors(A52PlatformExpert);
public:
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void processTopLevel(IORegistryEntry *root) APPLE_KEXT_OVERRIDE;
    const char *deleteList(void) APPLE_KEXT_OVERRIDE;
    const char *excludeList(void) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(A52PlatformExpert, IODTPlatformExpert);

bool A52PlatformExpert::start(IOService *provider)
{
    IOLog("A52Q platform: starting CPU bootstrap and local cache query\n");
    if (!IODTPlatformExpert::start(provider)) {
        return false;
    }
    registerService();
    AppleMobileFileIntegrity *cacheService = new AppleMobileFileIntegrity;
    if (cacheService) {
        bool attached = false;
        if (cacheService->init() && (attached = cacheService->attach(this)) && cacheService->start(this)) {
            cacheService->setProperty("A52QLocalDevelopment", kOSBooleanTrue);
            cacheService->registerService();
            IOLog("A52Q local AMFI: registered measured boot-cache query only; no Apple validation claim\n");
        } else {
            if (attached) cacheService->detach(this);
            IOLog("A52Q local AMFI: software provider initialization failed\n");
        }
        cacheService->release();
    }
    a52q_aks_probe_register(this);
    a52q_register_development_power(this);
    a52q_osm_start();
    a52q_busy_start();
    (void)a52q_gpu_probe_start();
    IOLog("A52Q platform: registered\n");
    return true;
}

const char *A52PlatformExpert::deleteList(void) { return "()"; }
const char *A52PlatformExpert::excludeList(void) { return "('chosen', 'defaults', 'cpus', 'options', 'arm-io', 'pram')"; }

void A52PlatformExpert::processTopLevel(IORegistryEntry *root)
{
    /* createNubs assigns the logical CPU IDs from the parsed topology.
     * GIC/timer are owned by pexpert; publish no unimplemented I/O devices. */
    IORegistryEntry *cpus = root->childFromPath("cpus", gIODTPlane);
    if (cpus == NULL) {
        panic("A52Q platform: missing bootstrap CPU node");
    }
    createNubs(this, IODTFindMatchingEntries(cpus, kIODTExclusive, NULL));
    cpus->release();
    int ui=0;
    if (PE_parse_boot_argn("a52q_ui",&ui,sizeof(ui)) && ui==1) {
        IORegistryEntry *armio=root->childFromPath("arm-io",gIODTPlane);
        if (armio) {
            /* Profile exposes only disp0 plus the existing GIC (excluded).
             * No Samsung bus, clock or reset drivers are enabled. */
            createNubs(this,IODTFindMatchingEntries(armio,kIODTExclusive,"('gic')"));
            armio->release();
        }
    }
}

/* GPU phase 10: SweetAccelerator (NativeAdreno ABI) on the a52q_gpu.c core. */
#include "A52Accelerator.cpp"

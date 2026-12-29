/*
 * A52 SweetAccelerator (GPU phase 10, a52qgpu=13): the Adreno 618 for Vulkan
 * (Mesa's Turnip, its darwin kernel backend) and, through metal2vulkan, for
 * Metal (userland/metal2: SweetMetal2.bundle).
 *
 * Adapted from ios-pipa xnu 0170 iokit/Kernel/arm/SweetAccelerator.cpp
 * (github.com/nishant713/ios-pipa 830ec1c9, MIT, userland/metal2/LICENSE.ios-pipa),
 * itself after IOS-26-Hot's 0096/0115/0116 (MIT). Re-hosted on this kernel's own
 * A618 core (a52q_gpu.c phase 10, a52q_v2_*): one ring and lock shared with the
 * GPU present, 39-bit GPU tables, a 4 GiB window per client at (i + 1) * 4 GiB.
 * The ABI is userland/metal2/turnip/NativeAdrenoABI.h, copied here as A52GPUABI.h.
 *
 * Boot-arg sweetmtl:
 *   0 (default)  nothing is published
 *   1            SweetAcceleratorVK: Vulkan only (vktest with
 *                TU_DARWIN_SERVICE=SweetAcceleratorVK); Metal finds no device
 *   2            SweetAccelerator, an IOAcceleratorES with MetalPluginName
 *                SweetMetal2 / MetalPluginClassName SweetMTL2Device
 * Included at the end of A52PlatformExpert.cpp (A52Q only).
 */
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <pexpert/pexpert.h>
#include "A52GPUABI.h"

extern "C" {
void proc_selfname(char *buf, int size);
bool a52q_v2_ready(void);
int a52q_v2_window(uint64_t *base, uint64_t *size);
void a52q_v2_window_free(uint64_t base);
bool a52q_v2_map(uint64_t iova, const uint64_t *pages, uint32_t n, bool read_only);
void a52q_v2_unmap(uint64_t iova, uint64_t bytes);
uint32_t a52q_v2_submit(const uint64_t *iova, const uint32_t *dwords, uint32_t n, bool *busy);
int a52q_v2_wait(uint32_t fence, uint64_t timeout_ns);
uint32_t a52q_v2_faults(void);
uint64_t a52q_v2_timestamp(void);
int a52q_accel_start(void);
void *get_bsdtask_info(task_t);
void a52q_raise_limit(struct proc *p, const char *name, const char *when); /* a52q_data_proxy.c: only raises, to boot-arg entitled_max_task_pmem MB */
void a52q_km(unsigned method, unsigned step, uint64_t arg); /* a52q_data_proxy.c, V89r26 */
void a52q_devlog(const char *fmt, ...) __printflike(1, 2); /* /var/a52q-dev.log */
}

#define A52V2_OPEN_TYPE         0x4147          /* Turnip's darwin backend's default */
#define A52V2_OPEN_DIRECT       2
#define A52V2_TUNNEL            0x4e544e4cu     /* 'NTNL' */
#define A52V2_MAX_BOS           65536
#define A52V2_PAGEBUF           1024            /* 4K pages per a52q_v2_map call */

/* What the Adreno 618 is to Turnip: qcom,chipid 0x06010800 (Mesa
 * freedreno_devices FD618), 512 KiB GMEM at the UCHE GMEM range hw_init
 * programs (0x100000), the UCHE trap base hw_init programs, atoll UBWC
 * (highest bank bit 14, as RB_NC_MODE_CNTL in hw_init). */
#define A52V2_CHIP_ID           0x06010800u
#define A52V2_GMEM_BYTES        0x80000u
#define A52V2_GMEM_BASE         0x100000ull
#define A52V2_UCHE_TRAP_BASE    0x1fffffffff000ull

struct A52V2BO {
	IOMemoryDescriptor *md;         /* NULL: free slot */
	uint64_t bytes;
	uint64_t iova;                  /* while mapped, else 0 */
	bool imported;
	bool dead;                      /* V89r30: freed by the client, kept until fence passes */
	uint32_t fence;
};

class IOAcceleratorES : public IOService {
	OSDeclareDefaultStructors(IOAcceleratorES);
};

OSDefineMetaClassAndStructors(IOAcceleratorES, IOService);

class SweetAccelerator : public IOAcceleratorES {
	OSDeclareDefaultStructors(SweetAccelerator);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(SweetAccelerator, IOAcceleratorES);

bool
SweetAccelerator::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty("MetalPluginName", "SweetMetal2");
	setProperty("MetalPluginClassName", "SweetMTL2Device");
	setProperty("IOGLBundleName", "SweetMetal2");
	setProperty("model", "Adreno 618");
	setProperty(kIOUserClientClassKey, "SweetAcceleratorUserClient");
	registerService();
	IOLog("A52 MTL: IOAcceleratorES published (MetalPluginName SweetMetal2)\n");
	return true;
}

class SweetAcceleratorVK : public IOService {
	OSDeclareDefaultStructors(SweetAcceleratorVK);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(SweetAcceleratorVK, IOService);

bool
SweetAcceleratorVK::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty("model", "Adreno 618");
	setProperty(kIOUserClientClassKey, "SweetAcceleratorUserClient");
	registerService();
	IOLog("A52 MTL: SweetAcceleratorVK published: Vulkan (Turnip) only\n");
	return true;
}

/* V89r36: the surfaces backboardd hands to the display, mapped for the GPU's copy of the
 * finished frame. They cycle through two or three; four stay mapped, in a window of their
 * own, each kept (retained and wired) until its last copy has passed. */
extern "C" {
void flush_dcache64(addr64_t addr, unsigned count, int phys);
bool a52q_gpu_frame_done(uint32_t seq);
uint32_t a52q_gpu_frame(uint64_t src, uintptr_t cpu, uint32_t pitch, uint32_t x, uint32_t y);
bool a52q_gpu_show(void *memory, uintptr_t cpu, uint32_t offset, uint32_t pitch, uint32_t x, uint32_t y);
unsigned a52q_gpu_disp(unsigned bit);
}
#define A52SCAN_SLOTS   4
#define A52SCAN_BYTES   (32ull << 20)
struct A52Scan {
	IOMemoryDescriptor *md;
	uint64_t bytes;
	uint32_t seq;
	uint64_t used;
};
static A52Scan a52scan[A52SCAN_SLOTS];
static IOLock *a52scan_lock;
static uint64_t a52scan_base, a52scan_uses, *a52scan_pages;

static void
a52scan_drop(unsigned i)
{
	a52q_v2_unmap(a52scan_base + i * A52SCAN_BYTES, a52scan[i].bytes);
	a52scan[i].md->complete();
	a52scan[i].md->release();
	bzero(&a52scan[i], sizeof(a52scan[i]));
}

/* The slot of this memory, mapped now if it is new; -1: not possible. */
static int
a52scan_slot(IOMemoryDescriptor *md)
{
	int free = -1, oldest = -1;
	uint64_t bytes = md->getLength(), iova;

	for (unsigned i = 0; i < A52SCAN_SLOTS; i++) {
		if (a52scan[i].md == md && a52scan[i].bytes == bytes) {
			return (int)i;
		}
	}
	for (unsigned i = 0; i < A52SCAN_SLOTS; i++) {
		/* only this table still holds it: the surface is gone */
		if (a52scan[i].md != NULL && a52scan[i].md->getRetainCount() == 1 && a52q_gpu_frame_done(a52scan[i].seq)) {
			a52scan_drop(i);
		}
		if (a52scan[i].md == NULL) {
			free = (int)i;
		} else if (a52q_gpu_frame_done(a52scan[i].seq) && (oldest < 0 || a52scan[i].used < a52scan[oldest].used)) {
			oldest = (int)i;
		}
	}
	if (free < 0 && oldest >= 0) {
		a52scan_drop((unsigned)oldest);
		free = oldest;
	}
	if (free < 0 || bytes == 0 || bytes > A52SCAN_BYTES || (bytes & 4095) || md->prepare() != kIOReturnSuccess) {
		return -1;
	}
	iova = a52scan_base + (unsigned)free * A52SCAN_BYTES;
	for (uint64_t off = 0; off < bytes;) {
		uint64_t start = off;
		uint32_t n = 0;
		for (; n < A52V2_PAGEBUF && off < bytes; n++, off += 4096) {
			IOByteCount seg = 0;
			addr64_t pa = md->getPhysicalSegment(off, &seg, kIOMemoryMapperNone);
			if (pa == 0 || (pa & 4095)) {
				break;
			}
			a52scan_pages[n] = pa;
		}
		if ((n < A52V2_PAGEBUF && off < bytes) || !a52q_v2_map(iova + start, a52scan_pages, n, true)) {
			a52q_v2_unmap(iova, bytes);
			md->complete();
			return -1;
		}
	}
	md->retain();
	a52scan[free].md = md;
	a52scan[free].bytes = bytes;
	return free;
}

/* From AppleCLCD::swap, which holds the surface. false: the CPU has to copy it. */
bool
a52q_gpu_show(void *memory, uintptr_t cpu, uint32_t offset, uint32_t pitch, uint32_t x, uint32_t y)
{
	IOMemoryDescriptor *md = (IOMemoryDescriptor *)memory;
	uint32_t seq = 0, rows = a52q_gpu_disp(64u) ? 2436u : 2400u;

	if (a52scan_lock == NULL || md == NULL || cpu == 0 ||
	    offset + (uint64_t)pitch * ((uint64_t)y + rows) > md->getLength()) {
		return false;
	}
	IOLockLock(a52scan_lock);
	uint64_t size = 0;
	if (a52scan_base != 0 || a52q_v2_window(&a52scan_base, &size) == 0) {
		int i = a52scan_slot(md);
		if (i >= 0) {
			/* what the CPU drew into it (nothing, if the GPU did) must be in memory */
			flush_dcache64((addr64_t)(cpu + offset + (uint64_t)y * pitch), rows * pitch, FALSE);
			seq = a52q_gpu_frame(a52scan_base + (unsigned)i * A52SCAN_BYTES + offset, cpu + offset, pitch, x, y);
			a52scan[i].used = ++a52scan_uses;
			if (seq != 0) {
				a52scan[i].seq = seq;
			}
		}
	}
	IOLockUnlock(a52scan_lock);
	return seq != 0;
}

/* From the GPU thread once phase 10's gate is met. 1 published, 0 sweetmtl=0, -1 failed. */
int
a52q_accel_start(void)
{
	uint32_t which = 0;
	IOService *provider = IOService::getPlatform();
	IOService *s;

	PE_parse_boot_argn("sweetmtl", &which, sizeof(which));
	if (which == 0) {
		return 0;
	}
	a52scan_pages = (uint64_t *)IOMallocData(sizeof(uint64_t) * A52V2_PAGEBUF);
	a52scan_lock = a52scan_pages != NULL ? IOLockAlloc() : NULL;
	s = which == 2 ? (IOService *)OSTypeAlloc(SweetAccelerator) : (IOService *)OSTypeAlloc(SweetAcceleratorVK);
	if (s == NULL || provider == NULL || !s->init() || !s->attach(provider)) {
		OSSafeReleaseNULL(s);
		IOLog("A52 MTL: cannot create the accelerator (sweetmtl=%u)\n", which);
		return -1;
	}
	if (!s->start(provider)) {
		s->detach(provider);
		s->release();
		IOLog("A52 MTL: the accelerator did not start\n");
		return -1;
	}
	s->release();
	return 1;
}

class SweetAcceleratorUserClient : public IOUserClient {
	OSDeclareDefaultStructors(SweetAcceleratorUserClient);

	task_t fTask;
	IOLock *fLock;
	A52V2BO *fBO;
	uint32_t fBOCap;
	uint64_t *fPageBuf;
	uint64_t fWinBase, fWinSize;
	uint32_t fLastFence;
	uint32_t fEpoch;
	uint64_t fFaults;
	uint64_t fBytes, fPeak;
	char fName[32];
	bool fSystem;
	bool fCapLogged;
	uint32_t fDead;                 /* V89r30: slots with dead set */

	A52V2BO *find(uint64_t handle);
	IOReturn newSlot(IOMemoryDescriptor *md, uint64_t bytes, bool imported, uint64_t *handle);
	void dropBO(A52V2BO *bo);
	void reap(uint64_t iova, uint64_t bytes);
	bool allowed(uint64_t len);
	void raiseLimit(const char *when);
	IOReturn call(uint32_t method, const void *in, uint32_t inSize, void *out, uint32_t *outSize);

public:
	using IOUserClient::initWithTask;
	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(SweetAcceleratorUserClient, IOUserClient);

bool
SweetAcceleratorUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	if (type != A52V2_OPEN_TYPE && type != A52V2_OPEN_DIRECT) {
		IOLog("A52 MTL: open type %#x refused (0x4147 or 2)\n", (unsigned)type);
		return false;
	}
	if (!a52q_v2_ready()) {
		return false;
	}
	fTask = owningTask;
	fLock = IOLockAlloc();
	fBOCap = 256;
	fBO = IONewZero(A52V2BO, fBOCap);
	fPageBuf = IONew(uint64_t, A52V2_PAGEBUF);
	if (fLock == NULL || fBO == NULL || fPageBuf == NULL || a52q_v2_window(&fWinBase, &fWinSize) != 0) {
		IOLog("A52 MTL: a client: no memory or no GPU window left\n");
		return false;
	}
	fEpoch = a52q_v2_faults();
	proc_selfname(fName, sizeof(fName));
	fSystem = !strcmp(fName, "backboardd") || !strcmp(fName, "SpringBoard");
	IOLog("A52 MTL: %s opens the GPU (window %#llx, %llu GB)\n", fName, fWinBase, fWinSize >> 30);
	a52q_devlog("A52 MTL: %s opens the GPU (window %u)\n", fName, (unsigned)(fWinBase >> 32)); /* V89r29: which clients got this far survives a reset */
	raiseLimit("open");
	a52q_km(100, 9, fWinBase);
	return true;
}

/* V89r33: the Vulkan driver and its shaders count against the client's footprint, which
 * iOS limits for Apple's much smaller driver: SBRendererService (home screen wallpaper)
 * was killed 16 times in trial 10, as were two poster extensions. */
void
SweetAcceleratorUserClient::raiseLimit(const char *when)
{
	struct proc *p = (struct proc *)get_bsdtask_info(fTask);
	if (p != NULL) {
		a52q_raise_limit(p, fName, when);
	}
}

IOReturn
SweetAcceleratorUserClient::clientClose(void)
{
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
SweetAcceleratorUserClient::free(void)
{
	a52q_km(102, 0, fLastFence);
	/* a client that exits may leave work queued: unmap only after its last fence */
	if (fLastFence != 0 && a52q_v2_wait(fLastFence, 2000000000ull) != 0) {
		IOLog("A52 MTL: %s closed with submission %u still running\n", fName, fLastFence);
	}
	if (fBO != NULL) {
		if (fPeak != 0) {
			IOLog("A52 MTL: %s closed (%llu MB held, %llu MB at most)\n", fName, fBytes >> 20, fPeak >> 20);
		}
		for (uint32_t i = 0; i < fBOCap; i++) {
			dropBO(&fBO[i]);
		}
		IODelete(fBO, A52V2BO, fBOCap);
		fBO = NULL;
	}
	if (fPageBuf != NULL) {
		IODelete(fPageBuf, uint64_t, A52V2_PAGEBUF);
		fPageBuf = NULL;
	}
	if (fWinSize != 0) {
		a52q_v2_window_free(fWinBase);
		fWinSize = 0;
	}
	if (fLock != NULL) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	a52q_km(102, 9, 0);
	IOUserClient::free();
}

A52V2BO *
SweetAcceleratorUserClient::find(uint64_t handle)
{
	return handle >= 1 && handle <= fBOCap && fBO[handle - 1].md != NULL &&
	    !fBO[handle - 1].dead ? &fBO[handle - 1] : NULL;
}

/* With fLock held: the first free slot (the table doubles when full) */
IOReturn
SweetAcceleratorUserClient::newSlot(IOMemoryDescriptor *md, uint64_t bytes, bool imported, uint64_t *handle)
{
	uint32_t i = 0;

	while (i < fBOCap && fBO[i].md != NULL) {
		i++;
	}
	if (i == fBOCap) {
		if (fBOCap >= A52V2_MAX_BOS) {
			return kIOReturnNoResources;
		}
		A52V2BO *n = IONewZero(A52V2BO, fBOCap * 2);
		if (n == NULL) {
			return kIOReturnNoMemory;
		}
		memcpy(n, fBO, sizeof(*n) * fBOCap);
		IODelete(fBO, A52V2BO, fBOCap);
		fBO = n;
		fBOCap *= 2;
	}
	fBO[i].md = md;
	fBO[i].bytes = bytes;
	fBO[i].iova = 0;
	fBO[i].imported = imported;
	fBO[i].dead = false;
	fBO[i].fence = 0;
	*handle = i + 1;
	return kIOReturnSuccess;
}

void
SweetAcceleratorUserClient::dropBO(A52V2BO *bo)
{
	if (bo->md == NULL) {
		return;
	}
	if (bo->iova != 0) {
		a52q_v2_unmap(bo->iova, bo->bytes);
	}
	if (bo->imported) {
		bo->md->complete();
	} else {
		fBytes -= bo->md->getLength();
	}
	bo->md->release();
	if (bo->dead) {
		fDead--;
	}
	bzero(bo, sizeof(*bo));
}

/* V89r30: a client may free a buffer whose last use is still queued. Unmapping it at
 * once makes the GPU fault on it, or read pages that already belong to someone else,
 * so it stays until the fence it was freed behind has passed. With fLock held: drop
 * those that are done, and wait for any that overlap [iova, iova + bytes). */
void
SweetAcceleratorUserClient::reap(uint64_t iova, uint64_t bytes)
{
	bool lost = fDead != 0 && !a52q_v2_ready();

	for (uint32_t i = 0; fDead != 0 && i < fBOCap; i++) {
		A52V2BO *bo = &fBO[i];
		if (bo->md == NULL || !bo->dead) {
			continue;
		}
		bool wanted = bytes != 0 && bo->iova < iova + bytes && iova < bo->iova + bo->bytes;
		if (lost || a52q_v2_wait(bo->fence, wanted ? 10000000000ull : 0) == 0 || wanted) {
			dropBO(bo);
		}
	}
}

/* Wired memory: programs other than backboardd/SpringBoard hold at most
 * sweetgpucap MB each (default 512; 0: no cap). */
bool
SweetAcceleratorUserClient::allowed(uint64_t len)
{
	static uint32_t cap_mb = 0xffffffffu;

	if (cap_mb == 0xffffffffu) {
		uint32_t v = 512;
		PE_parse_boot_argn("sweetgpucap", &v, sizeof(v));
		cap_mb = v ? v : 0xfffffffeu;
	}
	if (fSystem || fBytes + len <= ((uint64_t)cap_mb << 20)) {
		return true;
	}
	if (!fCapLogged) {
		fCapLogged = true;
		IOLog("A52 MTL: %s: a %llu MB buffer refused: it holds %llu MB, its cap is %u MB (sweetgpucap)\n", fName,
		    len >> 20, fBytes >> 20, cap_mb);
	}
	return false;
}

IOReturn
SweetAcceleratorUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
	a52q_km(101, 0, type);
	IOLockLock(fLock);
	IOMemoryDescriptor *md = type >= 1 && type <= fBOCap && fBO[type - 1].md != NULL && !fBO[type - 1].imported &&
	    !fBO[type - 1].dead ?
	    fBO[type - 1].md : NULL;
	if (md != NULL) {
		md->retain();
	}
	IOLockUnlock(fLock);
	if (md == NULL) {
		return kIOReturnBadArgument;
	}
	*options = (*options & ~kIOMapCacheMask) | kIOMapWriteCombineCache;
	*memory = md;
	return kIOReturnSuccess;
}

IOReturn
SweetAcceleratorUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target, __unused void *reference)
{
	const uint32_t *w = (const uint32_t *)args->structureInput;
	uint32_t isz = args->structureInput != NULL ? args->structureInputSize : 0;
	void *o = args->structureOutputDescriptor == NULL ? args->structureOutput : NULL;
	uint32_t osz = o != NULL ? args->structureOutputSize : 0;
	IOReturn r;

	bool tunnel = isz >= 8 && w[0] == A52V2_TUNNEL;
	uint32_t method = tunnel ? w[1] : selector;

	a52q_km(method, 0, isz);
	if (tunnel) {
		/* {'NTNL', 0xffffffff}: Turnip's probe for a selector that is let through */
		r = w[1] == 0xffffffffu ? kIOReturnSuccess : call(w[1], w + 2, isz - 8, o, &osz);
	} else {
		r = call(selector, isz ? args->structureInput : NULL, isz, o, &osz);
	}
	if (o != NULL) {
		args->structureOutputSize = r == kIOReturnSuccess ? osz : 0;
	}
	a52q_km(method, 9, (uint32_t)r);
	return r;
}

IOReturn
SweetAcceleratorUserClient::call(uint32_t method, const void *in, uint32_t inSize, void *out, uint32_t *outSize)
{
	static uint32_t logged;
#define V2_IN(T)        if (in == NULL || inSize != sizeof(T)) return kIOReturnBadArgument; const T *rq = (const T *)in
#define V2_OUT(T)       if (out == NULL || *outSize < sizeof(T)) return kIOReturnBadArgument; T *rp = (T *)out; \
	                bzero(rp, sizeof(T)); *outSize = sizeof(T)
	if (method < 32 && !(logged & (1u << method))) {
		logged |= 1u << method;
		IOLog("A52 MTL: method %u first used (by %s, %u bytes in)\n", method, fName, inSize);
	}
	switch (method) {
	case NativeAdrenoMethodQuery: {
		V2_OUT(NativeAdrenoAbiParams);
		rp->abi_version = NativeAdrenoAbiVersion;
		rp->input_bits = 39;            /* a52q_gpu.c phase 10: T0SZ 25 */
		rp->output_bits = 40;           /* CB_TCR2 PASize 40-bit */
		rp->flags = NativeAdrenoParamsHostImport;
		rp->max_bo_bytes = 1ULL << NativeAdrenoAbiMaxBoBytesShift;
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodGetDeviceInfo: {
		V2_OUT(NativeAdrenoAbiDeviceInfo);
		rp->chip_id = A52V2_CHIP_ID;
		rp->gmem_bytes = A52V2_GMEM_BYTES;
		rp->gmem_base = A52V2_GMEM_BASE;
		rp->uche_trap_base = A52V2_UCHE_TRAP_BASE;
		rp->va_start = fWinBase;
		rp->va_size = fWinSize;
		rp->highest_bank_bit = 14;      /* atoll qcom,highest-bank-bit */
		rp->ubwc_swizzle = 6;
		rp->macrotile_mode = 0;         /* four channel (Linux: 1 only for a650+) */
		rp->ubwc_version = 2;
		rp->flags = NativeAdrenoDeviceClientIova;
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodBoAlloc: {
		V2_IN(NativeAdrenoAbiBoAlloc);
		V2_OUT(NativeAdrenoAbiBoAllocReply);
		if (rq->bytes == 0 || (rq->bytes & 4095) || rq->bytes > (1ULL << NativeAdrenoAbiMaxBoBytesShift) ||
		    rq->align_log2 < 12 || rq->align_log2 > 24 || rq->contiguous > 1 ||
		    (rq->contiguous && rq->bytes > PAGE_SIZE)) {
			return kIOReturnBadArgument;
		}
		uint64_t len = round_page_64(rq->bytes);
		if (!allowed(len)) {
			return kIOReturnNoMemory;
		}
		raiseLimit("alloc");     /* two integer reads unless something lowered it */
		vm_offset_t align = rq->align_log2 > PAGE_SHIFT ? (vm_offset_t)1 << rq->align_log2 : PAGE_SIZE;
		IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
		    kIODirectionInOut | kIOMemoryKernelUserShared | kIOMapWriteCombineCache, (vm_size_t)len, align);
		if (md == NULL) {
			return kIOReturnNoMemory;
		}
		a52q_km(method, 1, len);
		bzero(md->getBytesNoCopy(), len);
		__asm__ volatile ("dsb sy" ::: "memory");
		a52q_km(method, 2, len);
		IOLockLock(fLock);
		reap(0, 0);
		uint64_t h = 0;
		IOReturn r = newSlot(md, rq->bytes, false, &h);
		if (r == kIOReturnSuccess) {
			fBytes += len;
			if (fBytes > fPeak) {
				fPeak = fBytes;
			}
		}
		IOLockUnlock(fLock);
		if (r != kIOReturnSuccess) {
			md->release();
			return r;
		}
		rp->handle = h;
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodBoImport: {
		V2_IN(NativeAdrenoAbiBoImport);
		V2_OUT(NativeAdrenoAbiBoAllocReply);
		if (rq->address == 0 || ((rq->address | rq->bytes) & 4095) || rq->bytes == 0 ||
		    rq->bytes > (1ULL << NativeAdrenoAbiMaxBoBytesShift)) {
			return kIOReturnBadArgument;
		}
		IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(rq->address, rq->bytes, kIODirectionInOut, fTask);
		if (md != NULL && md->prepare() != kIOReturnSuccess) {
			md->release();          /* read-only pages: pinned for reading */
			md = IOMemoryDescriptor::withAddressRange(rq->address, rq->bytes, kIODirectionOut, fTask);
			if (md != NULL && md->prepare() != kIOReturnSuccess) {
				md->release();
				md = NULL;
			}
		}
		if (md == NULL) {
			return kIOReturnBadArgument;
		}
		IOLockLock(fLock);
		uint64_t h = 0;
		IOReturn r = newSlot(md, rq->bytes, true, &h);
		IOLockUnlock(fLock);
		if (r != kIOReturnSuccess) {
			md->complete();
			md->release();
			return r;
		}
		rp->handle = h;
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodBoMap: {
		V2_IN(NativeAdrenoAbiBoMap);
		V2_OUT(NativeAdrenoAbiBoMapReply);
		if (!(rq->permissions & 1) || (rq->permissions & ~3u) || (rq->iova & 4095) || rq->reserved) {
			return kIOReturnBadArgument;
		}
		IOLockLock(fLock);
		A52V2BO *bo = find(rq->handle);
		IOReturn r = kIOReturnSuccess;
		if (bo == NULL) {
			r = kIOReturnBadArgument;
		} else if (bo->iova != 0) {
			r = kIOReturnBusy;
		} else if (rq->iova < fWinBase || rq->iova + bo->bytes > fWinBase + fWinSize || rq->iova + bo->bytes < rq->iova) {
			r = kIOReturnBadArgument;
		}
		if (r == kIOReturnSuccess) {
			reap(rq->iova, bo->bytes);
		}
		/* the pages in 4K steps (16K VM pages, any 4K-aligned import), mapped in pieces */
		for (uint64_t off = 0; r == kIOReturnSuccess && off < bo->bytes;) {
			uint32_t n = 0;
			uint64_t start = off;
			for (; n < A52V2_PAGEBUF && off < bo->bytes; n++, off += 4096) {
				IOByteCount seg = 0;
				addr64_t pa = bo->md->getPhysicalSegment(off, &seg, kIOMemoryMapperNone);
				if (pa == 0 || (pa & 4095)) {
					r = kIOReturnVMError;
					break;
				}
				fPageBuf[n] = pa;
			}
			if (r == kIOReturnSuccess && !a52q_v2_map(rq->iova + start, fPageBuf, n, !(rq->permissions & 2))) {
				r = kIOReturnNoResources;
			}
		}
		if (r == kIOReturnSuccess) {
			bo->iova = rq->iova;
			rp->iova = rq->iova;
		} else if (bo != NULL && bo->iova == 0 && r != kIOReturnBadArgument && r != kIOReturnBusy) {
			a52q_v2_unmap(rq->iova, bo->bytes);
		}
		IOLockUnlock(fLock);
		return r;
	}
	case NativeAdrenoMethodBoFree: {
		V2_IN(NativeAdrenoAbiBoFree);
		IOLockLock(fLock);
		A52V2BO *bo = find(rq->handle);
		reap(0, 0);
		if (bo != NULL && bo->iova != 0 && fLastFence != 0 && a52q_v2_wait(fLastFence, 0) != 0) {
			bo->dead = true;
			bo->fence = fLastFence;
			fDead++;
		} else if (bo != NULL) {
			dropBO(bo);
		}
		IOLockUnlock(fLock);
		return bo != NULL ? kIOReturnSuccess : kIOReturnBadArgument;
	}
	case NativeAdrenoMethodBoCpuMap: {
		V2_IN(NativeAdrenoAbiBoCpuMap);
		V2_OUT(NativeAdrenoAbiBoCpuMapReply);
		IOLockLock(fLock);
		A52V2BO *bo = find(rq->handle);
		IOReturn r = bo == NULL || bo->imported ? kIOReturnBadArgument : kIOReturnSuccess;
		if (r == kIOReturnSuccess) {
			rp->token = (uint32_t)rq->handle;
			rp->bytes = bo->md->getLength();
		}
		IOLockUnlock(fLock);
		return r;
	}
	case NativeAdrenoMethodBoCpuUnmap:
		return kIOReturnSuccess;
	case NativeAdrenoMethodSubmit: {
		V2_IN(NativeAdrenoAbiSubmit);
		V2_OUT(NativeAdrenoAbiSubmitReply);
		if (rq->buffer_count == 0 || rq->buffer_count > NativeAdrenoAbiMaxBuffers || rq->reserved) {
			return kIOReturnBadArgument;
		}
		uint64_t iova[NativeAdrenoAbiMaxBuffers];
		uint32_t dw[NativeAdrenoAbiMaxBuffers];
		for (uint32_t i = 0; i < rq->buffer_count; i++) {
			const NativeAdrenoAbiSubmitBuffer *b = &rq->buffers[i];
			if ((b->bytes & 3) || b->bytes == 0 || b->bytes / 4 > 0xfffff || b->iova < fWinBase ||
			    b->iova + b->bytes > fWinBase + fWinSize) {
				return kIOReturnBadArgument;
			}
			iova[i] = b->iova;
			dw[i] = (uint32_t)(b->bytes / 4);
		}
		if (rq->wait_fence != 0 && a52q_v2_wait((uint32_t)rq->wait_fence, rq->wait_timeout_ns) != 0) {
			return kIOReturnTimeout;
		}
		bool busy = false;
		uint32_t fence = a52q_v2_submit(iova, dw, rq->buffer_count, &busy);
		if (fence == 0) {
			return busy ? kIOReturnBusy : kIOReturnNotReady;
		}
		fLastFence = fence;
		rp->fence = fence;
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodWaitFence: {
		V2_IN(NativeAdrenoAbiWaitFence);
		return a52q_v2_wait((uint32_t)rq->fence, rq->timeout_ns) != 0 ? kIOReturnTimeout : kIOReturnSuccess;
	}
	case NativeAdrenoMethodGetTimestamp: {
		V2_OUT(NativeAdrenoAbiTimestamp);
		rp->ticks = a52q_v2_timestamp();
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodGetStatus: {
		V2_OUT(NativeAdrenoAbiStatus);
		/* a hang since the last look lost this client's queued work */
		uint32_t now = a52q_v2_faults();
		if (now != fEpoch) {
			fEpoch = now;
			if (fLastFence != 0) {
				fFaults++;
			}
		}
		rp->faults = fFaults;
		rp->suspends = 0;
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodSetMetadata:
		return kIOReturnSuccess;
	case NativeAdrenoMethodGetMetadata: {
		V2_OUT(NativeAdrenoAbiMetadata);
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodCreateQueue: {
		V2_OUT(NativeAdrenoAbiQueueReply);
		rp->queue = 1;                  /* one ring: every queue is the ring */
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodCloseQueue:
		return kIOReturnSuccess;
	default:
		return kIOReturnUnsupported;
	}
#undef V2_IN
#undef V2_OUT
}

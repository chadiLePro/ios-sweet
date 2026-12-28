"""Add A52-only software graphics guards to the fully patched upstream units.

Original Redmi paths and cached surface-lookup fix remain intact. No DSI,
clock, reset or allocator reservation changes occur in these transforms.
"""
import hashlib

PINS = {'SweetSurface.h': '3a3efd984200566285009001ca114aff39c3e6ee597a7ace9511ebdc75137425', 'SweetSurface.cpp': '2a4e100968439a0a72012b008d40d6ec4723515a9952f4ce1f4d178814b02dba', 'SweetFramebuffer.cpp': 'aa561c09542267087427deee903fb7afacb20e2265044a8e1b12586b5337565f', 'SweetWatchdog.cpp': '21df34ee7be7c60f9f9866d4e659ca610385e21007b4a7a61ab99afaeb9fb9e1'}


def transform(name, source):
    if name not in PINS or hashlib.sha256(source.encode()).hexdigest()!=PINS[name]:
        raise ValueError('unexpected patched software source: '+name)
    def change(old,new):
        nonlocal source
        if source.count(old)!=1:raise ValueError(name+': software ABI anchor changed')
        source=source.replace(old,new)
    change('#if defined(SWEET)', '#if defined(SWEET) || defined(A52Q)')
    if name=='SweetSurface.h': return source
    if name=='SweetSurface.cpp':
        change('#define SWEET_SURFACE_MAX_ALLOC         (256u << 20)',
            '#if defined(A52Q)\n#define SWEET_SURFACE_MAX_ALLOC (32u << 20)\n#else\n#define SWEET_SURFACE_MAX_ALLOC         (256u << 20)\n#endif')
        change('#define SWEET_SURFACE_WIRED_MAX         (1536ull << 20)',
            '#if defined(A52Q)\n#define SWEET_SURFACE_WIRED_MAX (384ull << 20)\n#else\n#define SWEET_SURFACE_WIRED_MAX         (1536ull << 20)\n#endif')
        change('#include "SweetSurface.h"','#include "SweetSurface.h"\n#if defined(A52Q)\n#include "a52q_ui_bridge.h"\n#include <pexpert/pexpert.h>\n#endif')
        change('\tIOLockLock(sweet_surface_lock);\n\tif (kernelMap == NULL && memory != NULL)',
            '#if defined(A52Q)\n\treturn a52q_ui_pixels();\n#endif\n\tIOLockLock(sweet_surface_lock);\n\tif (kernelMap == NULL && memory != NULL)')
        change('\tSweetSurface *s = sweet_surface_alloc();\n\tif (s == NULL) {\n\t\treturn NULL;',
            '#if defined(A52Q)\n\tif (!a52q_ui_physical_allowed(phys,width,height,bytesPerRow)) return NULL;\n#endif\n\tSweetSurface *s = sweet_surface_alloc();\n\tif (s == NULL) {\n\t\treturn NULL;')
        change('\ts->mapCache = kIOMapWriteCombineCache;',
            '#if defined(A52Q)\n'
            '\t/* V75: Device (InhibitCache) user mappings made the CA software\n'
            '\t * blender take EXC_ARM_DA_ALIGN on unaligned NEON loads (backboardd\n'
            '\t * SIGBUS 0x101, 5 V74 reports). Normal non-cacheable allows them and\n'
            '\t * still bypasses the cache. a52qsurfdev=1 restores the V38 mapping. */\n'
            '\t{ unsigned a52dev=0; PE_parse_boot_argn("a52qsurfdev",&a52dev,sizeof(a52dev));\n'
            '\t  s->mapCache = a52dev ? kIOMapInhibitCache : kIOMapWriteCombineCache; }\n'
            '#else\n\ts->mapCache = kIOMapWriteCombineCache;\n#endif')
        change('IOCoreSurfaceRoot::start(IOService *provider)\n{',
            'IOCoreSurfaceRoot::start(IOService *provider)\n{\n#if defined(A52Q)\n\tint ui=0;\n\tif (!PE_parse_boot_argn("a52q_ui",&ui,sizeof(ui)) || ui!=1) return false;\n#endif')
    elif name=='SweetFramebuffer.cpp':
        change('#include "SweetSurface.h"', '#include "SweetSurface.h"\n#if defined(A52Q)\n#include <IOKit/IOBufferMemoryDescriptor.h>\n#include "a52q_ui_bridge.h"\n#include "a52q_ui_copy.h"\n#endif')
        change('#include "a52q_ui_copy.h"','#include "a52q_ui_copy.h"\n#include "a52q_fb_console.h"')
        change('\tvoid present(const uint8_t *rec);',
            '\tvoid present(const uint8_t *rec);\n#if defined(A52Q)\n\tIOBufferMemoryDescriptor *fShadowMD, *fPrevMD;\n\tuint8_t *fShadow, *fPrev;\n\tIOLock *fShadowLock;\n\tvoid compose(const uint8_t *rec);\n\tbool push();\n\tbool handoffConsole();\n#endif')
        change('OSDefineMetaClassAndStructors(AppleCLCD, IOMobileFramebuffer);',
            'OSDefineMetaClassAndStructors(AppleCLCD, IOMobileFramebuffer);\n'
            '#if defined(A52Q)\n'
            'static IOReturn\na52q_console_handoff_action(OSObject *, void *, void *, void *, void *)\n{\n'
            '\treturn a52q_fb_console_handoff() ? kIOReturnSuccess : kIOReturnNotReady;\n}\n'
            'bool\nAppleCLCD::handoffConsole()\n{\n'
            '\t/* Timer rendering and surface export share the recursive workloop gate. */\n'
            '\treturn fWorkLoop && fWorkLoop->runAction(a52q_console_handoff_action, this)==kIOReturnSuccess;\n}\n#endif')
        change('\t\tout[0] = sweet_surface_port_in_task(fFB->fSurface, fTask);',
            '#if defined(A52Q)\n\t\tif (!fFB->handoffConsole()) return kIOReturnNotReady;\n#endif\n'
            '\t\tout[0] = sweet_surface_port_in_task(fFB->fSurface, fTask);')
        change('AppleCLCD::present(const uint8_t *rec)\n{',
            '#if defined(A52Q)\nvoid\nAppleCLCD::compose(const uint8_t *rec)\n{\n\tIOLockLock(fShadowLock);\n\t/* V76: the 10 MB black clear ran on every swap. Skip it when an enabled\n\t * layer passes the copy checks below and covers the whole panel. */\n\tbool a52cover = false;\n\tfor (uint32_t l = 0; l < SWEET_FB_LAYERS && !a52cover; l++) {\n\t\tuint32_t lid = get32(rec, 0x54 + 4 * l);\n\t\tconst uint8_t *la = rec + 0x64 + 16 * l, *lb = rec + 0xc4 + 16 * l;\n\t\tif (!(get32(rec, 0x104) & (1u << l)) || lid == 0) continue;\n\t\tint64_t lsx = (int32_t)get32(la, 0), lsy = (int32_t)get32(la, 4);\n\t\tint64_t ldx = (int32_t)get32(lb, 0), ldy = (int32_t)get32(lb, 4);\n\t\tint64_t lw = (int32_t)get32(lb, 8), lh = (int32_t)get32(lb, 12);\n\t\tif (lsx < 0 || lsy < 0 || ldx < 0 || ldy < 0 || lw <= 0 || lh <= 0) continue;\n\t\tSweetSurface *ls = sweet_surface_copy(lid);\n\t\tif (ls == NULL) continue;\n\t\tint64_t px = ldx - fOffX, py = ldy - fOffY;\n\t\tint64_t csx = lsx - (px < 0 ? px : 0), csy = lsy - (py < 0 ? py : 0);\n\t\tif (ls != fSurface && ls->memory != NULL && ls->pixelFormat == SWEET_FB_FORMAT_BGRA &&\n\t\t    ls->elementWidth == 1 && ls->elementHeight == 1 && (ls->bytesPerElement == 0 || ls->bytesPerElement == 4) &&\n\t\t    px <= 0 && py <= 0 && px + lw >= (int64_t)fWidth && py + lh >= (int64_t)fHeight &&\n\t\t    csx + (int64_t)fWidth <= (int64_t)ls->width && csy + (int64_t)fHeight <= (int64_t)ls->height &&\n\t\t    (uint64_t)ls->offset + (uint64_t)(csy + fHeight - 1) * ls->bytesPerRow + (uint64_t)(csx + fWidth) * 4 <= ls->memory->getLength()) {\n\t\t\ta52cover = true;\n\t\t}\n\t\tls->release();\n\t}\n\tif (!a52cover) {\n\t\tfor (uint64_t i = 0; i < (uint64_t)fRowBytes * fHeight / 4; i++) ((uint32_t *)fShadow)[i] = 0xff000000U;\n\t}\n#else\nvoid\nAppleCLCD::present(const uint8_t *rec)\n{\n#endif')
        change('void\n#if defined(A52Q)\nvoid\nAppleCLCD::compose', '#if defined(A52Q)\nvoid\nAppleCLCD::compose')
        change('AppleCLCD::vsyncFired(OSObject *owner, IOTimerEventSource *sender)\n{',
            'AppleCLCD::vsyncFired(OSObject *owner, IOTimerEventSource *sender)\n{\n#if defined(A52Q)\n\ta52q_fb_console_tick(0);\n#endif')
        change('\tAppleCLCD *fb = (AppleCLCD *)owner;',
            '\tAppleCLCD *fb = (AppleCLCD *)owner;\n#if defined(A52Q)\n'
            '\tIOLockLock(fb->fLock);\n\tunsigned a52off=fb->fPowerOff;\n\tIOLockUnlock(fb->fLock);\n'
            '\ta52q_ui_heartbeat(a52off);\n#endif')
        change('\t\t    args->scalarOutputCount, args->structureOutputSize, ret);',
            '\t\t    args->scalarOutputCount, args->structureOutputSize, ret);\n#if defined(A52Q)\n'
            '\t\tstatic unsigned a52logged;\n'
            '\t\tif (__atomic_fetch_add(&a52logged,1U,__ATOMIC_RELAXED)<64) {\n'
            '\t\t\tchar body[168];\n'
            '\t\t\tsnprintf(body,sizeof(body),"call proc=%.16s pid=%d sel=%u ret=%08x out=%u/%llx/%llx in=%u/%u",\n'
            '\t\t\t    name,proc_selfpid(),selector,ret,outCount,(unsigned long long)out[0],(unsigned long long)out[1],\n'
            '\t\t\t    args->scalarInputCount,args->structureInputSize);\n'
            '\t\t\ta52q_ui_observe(5,body);\n\t\t}\n#endif')
        change('extern "C" int sweet_console_muted;     /* osfmk/console/serial_console.c */',
            '#if defined(SWEET)\nextern "C" int sweet_console_muted;     /* osfmk/console/serial_console.c */\n#endif')
        change('\tPE_Video video;', '#if defined(SWEET)\n\tPE_Video video;\n#endif')
        change('\tPE_current_console(&video);\n\tfPhys = video.v_baseAddr;\n\tfWidth = (uint32_t)video.v_width;\n\tfHeight = (uint32_t)video.v_height;\n\tfRowBytes = (uint32_t)video.v_rowBytes;',
            '#if defined(A52Q)\n\tif (!a52q_ui_framebuffer(&fPhys,&fWidth,&fHeight,&fRowBytes)) return false;\n#else\n\tPE_current_console(&video);\n\tfPhys = video.v_baseAddr;\n\tfWidth = (uint32_t)video.v_width;\n\tfHeight = (uint32_t)video.v_height;\n\tfRowBytes = (uint32_t)video.v_rowBytes;\n#endif')
        change('\t\tOSSafeReleaseNULL(fWorkLoop);\n\t\treturn false;\n\t}',
            '\t\tOSSafeReleaseNULL(fWorkLoop);\n\t\treturn false;\n\t}\n#if defined(A52Q)\n\t{\n\t\tuint64_t sbytes = (uint64_t)fRowBytes * fHeight;\n\t\tfShadowLock = IOLockAlloc();\n\t\tfShadowMD = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, sbytes, page_size);\n\t\tfPrevMD = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, sbytes, page_size);\n\t\tif (!fShadowLock || !fShadowMD || !fPrevMD) { IOLog("SWEET FB: no shadow\\n"); return false; }\n\t\tfShadow = (uint8_t *)fShadowMD->getBytesNoCopy();\n\t\tfPrev = (uint8_t *)fPrevMD->getBytesNoCopy();\n\t\tfor (uint64_t i = 0; i < sbytes / 4; i++) ((uint32_t *)fShadow)[i] = 0xff000000U;\n\t\tbzero(fPrev, sbytes);\n\t\t(void)a52q_gpu_present_register(fShadow, sbytes);\n\t}\n#endif')
        change('AppleCLCD::swap(const uint8_t *rec)\n{\n\tIOLockLock(fLock);',
            'AppleCLCD::swap(const uint8_t *rec)\n{\n#if defined(A52Q)\n\tcompose(rec);\n#endif\n\tIOLockLock(fLock);')
        change('\t\tif (step <= 6) {\n\t\t\tfor (uint32_t y = 0; y < fb->fHeight; y++) {',
            '\t\tif (step <= 6) {\n#if defined(A52Q)\n\t\t\tbzero(fb->fPrev, (size_t)fb->fRowBytes * fb->fHeight);\n#endif\n\t\t\tfor (uint32_t y = 0; y < fb->fHeight; y++) {')
        change('\tbool flush = fb->fDirty && (count % fb->fFlushTicks) == 0;\n\tuint8_t *rec = NULL;\n\tif (flush) {\n\t\trec = (uint8_t *)IOMallocData(SWEET_FB_SWAP_REC_SIZE);\n\t\tif (rec != NULL) {\n\t\t\tmemcpy(rec, fb->fPending, SWEET_FB_SWAP_REC_SIZE);\n\t\t\tfb->fDirty = false;\n\t\t}\n\t}\n\tIOLockUnlock(fb->fLock);\n\tif (rec != NULL) {\n\t\tfb->present(rec);\n\t\tIOFreeData(rec, SWEET_FB_SWAP_REC_SIZE);\n\t}\n\tsender->setTimeoutUS(SWEET_FB_VSYNC_US);',
            '#if defined(A52Q)\n\tbool flush = fb->fDirty && (count % fb->fFlushTicks) == 0;\n\tif (flush) fb->fDirty = false;\n\tIOLockUnlock(fb->fLock);\n\tif (flush && !fb->push()) {\n\t\tIOLockLock(fb->fLock); fb->fDirty = true; IOLockUnlock(fb->fLock);\n\t}\n\tsender->setTimeoutUS(SWEET_FB_VSYNC_US);\n#else\n\tbool flush = fb->fDirty && (count % fb->fFlushTicks) == 0;\n\tuint8_t *rec = NULL;\n\tif (flush) {\n\t\trec = (uint8_t *)IOMallocData(SWEET_FB_SWAP_REC_SIZE);\n\t\tif (rec != NULL) {\n\t\t\tmemcpy(rec, fb->fPending, SWEET_FB_SWAP_REC_SIZE);\n\t\t\tfb->fDirty = false;\n\t\t}\n\t}\n\tIOLockUnlock(fb->fLock);\n\tif (rec != NULL) {\n\t\tfb->present(rec);\n\t\tIOFreeData(rec, SWEET_FB_SWAP_REC_SIZE);\n\t}\n\tsender->setTimeoutUS(SWEET_FB_VSYNC_US);\n#endif')
        change('\tfFlushTicks = (hz == 0 || hz >= 60) ? 1 : 60 / hz;',
            '\tfFlushTicks = (hz == 0 || hz >= 60) ? 1 : 60 / hz;\n#if defined(A52Q)\n'
            '\t/* V75: the panel auto-refreshes from fPixels (V61), so pushing changed rows\n'
            '\t * does not kick the pipe; a52q_ui_flush stays at most 1 Hz in push().\n'
            '\t * a52qfbhz (1..60, V76 default 30) sets the row-push rate (was fixed 1 Hz). */\n'
            '\t{ unsigned a52hz=30; PE_parse_boot_argn("a52qfbhz",&a52hz,sizeof(a52hz));\n'
            '\t  if (a52hz<1) a52hz=1; if (a52hz>60) a52hz=60; fFlushTicks=60/a52hz; }\n#endif')
        change('\t\t\tsweet_console_muted = 1;', '#if defined(SWEET)\n\t\t\tsweet_console_muted = 1;\n#endif')
        old='\t\t\t\tmemcpy((void *)(fPixels + (uint64_t)(dy + y) * fRowBytes + (uint64_t)dx * 4),\n\t\t\t\t    (const void *)(src + s->offset + (uint64_t)(sy + y) * s->bytesPerRow + (uint64_t)sx * 4),\n\t\t\t\t    (size_t)w * 4);'
        a52copy='''			int copied=a52q_ui_copy_rect((volatile uint32_t *)fShadow,(uint64_t)fRowBytes*fHeight,fWidth,fHeight,fRowBytes,
			    (const uint8_t *)src,s->memory->getLength(),s->width,s->height,s->bytesPerRow,s->offset,sx,sy,dx,dy,w,h);
			/* Bounded read-only evidence: preserve the copy, format, mapping and START.
			 * Samples compare memory after copying; concurrent producer writes may
			 * cause mismatches, so this is not a GPU fence or a rendering claim. */
			static unsigned a52copy_attempt;
			unsigned attempt=__atomic_add_fetch(&a52copy_attempt,1U,__ATOMIC_RELAXED);
			if (attempt<=2048 && !(attempt&(attempt-1))) {
				uint32_t shash=2166136261U,dhash=2166136261U,first=0;
				unsigned different=0,varied=0;
				if (copied) {
					__asm__ volatile("dsb sy" ::: "memory");
					for (unsigned sample=0;sample<64;sample++) {
						uint64_t index=(uint64_t)sample*((uint64_t)w*h-1)/63;
						uint32_t x=(uint32_t)(index%(uint32_t)w),y=(uint32_t)(index/(uint32_t)w);
						uint32_t sv=*(const volatile uint32_t *)(src+s->offset+(uint64_t)(sy+y)*s->bytesPerRow+(uint64_t)(sx+x)*4);
						uint32_t dv=*(const volatile uint32_t *)(fShadow+(uint64_t)(dy+y)*fRowBytes+(uint64_t)(dx+x)*4);
						if (!sample) first=sv;
						varied+=sv!=first;different+=sv!=dv;
						shash=(shash^sv)*16777619U;dhash=(dhash^dv)*16777619U;
					}
				}
				char body[168];
				snprintf(body,sizeof(body),"blit n=%u sid=%u ok=%d sp=%u dp=%u off=%u r=%d,%d,%d,%d,%d,%d sh=%08x dh=%08x neq=%u vary=%u",
				    attempt,id,copied,s->bytesPerRow,fRowBytes,s->offset,sx,sy,dx,dy,w,h,shash,dhash,different,varied);
				a52q_ui_observe(5,body);
			}'''
        oldloop='\t\t\tfor (int32_t y = 0; y < h; y++) {\n'+old+'\n\t\t\t}'
        new='#if defined(A52Q)\n'+a52copy+'\n#else\n'+oldloop+'\n#endif'
        old=oldloop
        change(old,new)
        change('\t\tif (src != 0 && bpe == 4) {', '#if defined(A52Q)\n\t\tif (s->pixelFormat!=SWEET_FB_FORMAT_BGRA) src=0;\n#endif\n\t\tif (src != 0 && bpe == 4) {')
        change('\t\ts->release();\n\t}\n}\n\nbool\nIOMobileFramebufferUserClient::initWithTask',
            '\t\ts->release();\n\t}\n#if defined(A52Q)\n\tIOLockUnlock(fShadowLock);\n#endif\n}\n\n#if defined(A52Q)\nbool\nAppleCLCD::push()\n{\n\tif (!a52q_fb_console_handoff()) return false;\n\tbool changed = false;\n\tIOLockLock(fShadowLock);\n\tfor (uint32_t y = 0; y < fHeight; y++) {\n\t\tconst uint64_t *s = (const uint64_t *)(fShadow + (uint64_t)y * fRowBytes);\n\t\tuint64_t *p = (uint64_t *)(fPrev + (uint64_t)y * fRowBytes);\n\t\tif (memcmp(s, p, fWidth * 4) == 0) continue;\n\t\tvolatile uint64_t *d = (volatile uint64_t *)(fPixels + (uint64_t)y * fRowBytes);\n\t\tfor (uint32_t i = 0; i < fWidth / 2; i++) d[i] = s[i];\n\t\tmemcpy(p, s, fWidth * 4);\n\t\tchanged = true;\n\t}\n\tIOLockUnlock(fShadowLock);\n\tif (changed) { static uint32_t last_h; uint32_t h = 2166136261U; const uint32_t *w = (const uint32_t *)fPrev; uint32_t nw = (fRowBytes * fHeight) / 4; for (uint32_t i = 0; i < nw; i += 64) h = (h ^ w[i]) * 16777619U; if (h != last_h) { static uint64_t last_kick; uint64_t now = mach_absolute_time(), gap = 0; absolutetime_to_nanoseconds(now - last_kick, &gap); if (!last_kick || gap >= NSEC_PER_SEC) { last_h = h; last_kick = now; __asm__ volatile("dsb sy" ::: "memory"); (void)a52q_ui_flush(); } } }\n\treturn true;\n}\n#endif\n\nbool\nIOMobileFramebufferUserClient::initWithTask')
        change('\tif (fb->fPowerOff) {',
            '\tif (fb->fPowerOff) {\n#if defined(A52Q)\n'
            '\t\tif (a52q_fb_console_owner()!=2) {\n'
            '\t\t\tstatic bool reported=false;\n'
            '\t\t\tif (!reported) { reported=true; IOLog("A52Q FB: preserved boot-owned frame during power-off request\\n"); }\n'
            '\t\t\tIOLockUnlock(fb->fLock);\n'
            '\t\t\tsender->setTimeoutUS(SWEET_FB_VSYNC_US);\n\t\t\treturn;\n\t\t}\n#endif')
        change('\t\t\t\t\trow[x] = step < 6 ? (row[x] >> 1) & 0x7f7f7f7f : 0;',
            '#if defined(A52Q)\n'
            '\t\t\t\t\trow[x] = 0xff000000U | (step < 6 ? (row[x] >> 1) & 0x007f7f7fU : 0);\n'
            '#else\n\t\t\t\t\trow[x] = step < 6 ? (row[x] >> 1) & 0x7f7f7f7f : 0;\n#endif')
        change('\t\tsender->setTimeoutUS(SWEET_FB_VSYNC_US);\n\t\treturn;',
            '#if defined(A52Q)\n\t\tif (step<=6) (void)a52q_ui_flush();\n#endif\n\t\tsender->setTimeoutUS(SWEET_FB_VSYNC_US);\n\t\treturn;')
        # V88 speed: time every compose (swap) and push; push writes changed rows
        # through the write-combining mapping once the A52PERF thread enables it.
        change('AppleCLCD::compose(const uint8_t *rec)\n{\n\tIOLockLock(fShadowLock);',
            'AppleCLCD::compose(const uint8_t *rec)\n{\n\tIOLockLock(fShadowLock);\n\tuint64_t a52t0 = mach_absolute_time();')
        change('\t\ts->release();\n\t}\n#if defined(A52Q)\n\tIOLockUnlock(fShadowLock);\n#endif\n}',
            '\t\ts->release();\n\t}\n#if defined(A52Q)\n\ta52q_ui_perf_compose(a52t0);\n\tIOLockUnlock(fShadowLock);\n#endif\n}')
        change('\tbool changed = false;\n\tIOLockLock(fShadowLock);\n\tfor (uint32_t y = 0; y < fHeight; y++) {',
            '\tbool changed = false;\n\tIOLockLock(fShadowLock);\n\tuint64_t a52t0 = mach_absolute_time();\n'
            '\tuintptr_t a52fast = a52q_ui_push_base();\n\tunsigned a52rows = 0;\n'
            # GPU phase 9: the GPU copies the whole shadow into the panel; -1 means it
            # just switched off, so forget fPrev and let the CPU repush every row.
            '\t{\n\t\tint a52gpu = a52q_gpu_present(fShadow, (uint64_t)fRowBytes * fHeight);\n'
            '\t\tif (a52gpu > 0) {\n\t\t\ta52q_ui_perf_push(a52t0, fHeight);\n\t\t\tIOLockUnlock(fShadowLock);\n'
            '\t\t\tstatic uint64_t a52gpu_kick; uint64_t now = mach_absolute_time(), gap = 0;\n'
            '\t\t\tabsolutetime_to_nanoseconds(now - a52gpu_kick, &gap);\n'
            '\t\t\tif (!a52gpu_kick || gap >= NSEC_PER_SEC) { a52gpu_kick = now; (void)a52q_ui_flush(); }\n'
            '\t\t\treturn true;\n\t\t}\n'
            '\t\tif (a52gpu < 0) bzero(fPrev, (size_t)fRowBytes * fHeight);\n\t}\n'
            '\tfor (uint32_t y = 0; y < fHeight; y++) {')
        change('\t\tvolatile uint64_t *d = (volatile uint64_t *)(fPixels + (uint64_t)y * fRowBytes);\n'
            '\t\tfor (uint32_t i = 0; i < fWidth / 2; i++) d[i] = s[i];\n',
            '\t\tif (a52fast) {\n'
            '\t\t\tmemcpy((void *)(a52fast + (uint64_t)y * fRowBytes), s, fWidth * 4);\n'
            '\t\t} else {\n'
            '\t\t\tvolatile uint64_t *d = (volatile uint64_t *)(fPixels + (uint64_t)y * fRowBytes);\n'
            '\t\t\tfor (uint32_t i = 0; i < fWidth / 2; i++) d[i] = s[i];\n'
            '\t\t}\n'
            '\t\ta52rows++;\n')
        change('\t\tchanged = true;\n\t}\n\tIOLockUnlock(fShadowLock);\n\tif (changed) {',
            '\t\tchanged = true;\n\t}\n'
            '\tif (a52fast && changed) __asm__ volatile("dsb sy" ::: "memory");\n'
            '\ta52q_ui_perf_push(a52t0, a52rows);\n'
            '\tIOLockUnlock(fShadowLock);\n\tif (changed) {')
    elif name=='SweetWatchdog.cpp':
        change('#include <sys/proc.h>', '#include <sys/proc.h>\n#if defined(A52Q)\n#include <pexpert/pexpert.h>\n#endif')
        change('IOWatchdog::start(IOService *provider)\n{',
            'IOWatchdog::start(IOService *provider)\n{\n#if defined(A52Q)\n\tint ui=0;\n\tif (!PE_parse_boot_argn("a52q_ui",&ui,sizeof(ui)) || ui!=1) return false;\n#endif')
    return source

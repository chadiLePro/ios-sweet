"""V89r35: finished frames and a steady 60 Hz clock in the A52 SweetFramebuffer (after display_trace).

swap(): wait for the GPU work queued so far before the CPU copies the surface. Trial 12
showed unfinished GPU tiles on the screen as rectangles. The timer aims at fixed times;
it was re-armed 16.7 ms after the panel copy ended, so every copy slowed the frame clock.
Both do nothing new unless their bit of the boot-arg a52qdisp is set (a52q_gpu.c).

V89r36 (bit 32): one surface that covers the panel is copied by the GPU, queued behind the
work that draws it. Everything else still waits for the GPU and is copied by the CPU.
"""

TARGET = 'iokit/Kernel/arm/SweetFramebuffer.cpp'

EXTERNS = """extern "C" bool a52q_gpu_frame_ready(void);
extern "C" bool a52q_gpu_frame_is_gpu(void);
extern "C" void a52q_gpu_frame_owner(bool);
extern "C" void a52q_gpu_frame_cpu(void);
extern "C" bool a52q_gpu_show(void *, uintptr_t, uint32_t, uint32_t, uint32_t, uint32_t);
"""
SWAP = """\tbool a52shown = false;
	uint64_t a52t0 = mach_absolute_time();
	if (a52q_gpu_frame_ready()) {
		uint32_t a52n = 0, a52l = 0;
		for (uint32_t l = 0; l < SWEET_FB_LAYERS; l++) {
			if ((get32(rec, 0x104) & (1u << l)) && get32(rec, 0x54 + 4 * l) != 0) { a52n++; a52l = l; }
		}
		SweetSurface *s = a52n == 1 ? sweet_surface_copy(get32(rec, 0x54 + 4 * a52l)) : NULL;
		if (s != NULL) {
			const uint8_t *a = rec + 0x64 + 16 * a52l, *b = rec + 0xc4 + 16 * a52l;
			int64_t sx = (int32_t)get32(a, 0), sy = (int32_t)get32(a, 4), dx = (int32_t)get32(b, 0), dy = (int32_t)get32(b, 4);
			int64_t w = (int32_t)get32(b, 8), h = (int32_t)get32(b, 12), px = dx - fOffX, py = dy - fOffY;
			if (s != fSurface && s->memory != NULL && s->pixelFormat == SWEET_FB_FORMAT_BGRA && s->elementWidth == 1 &&
			    s->elementHeight == 1 && (s->bytesPerElement == 0 || s->bytesPerElement == 4) && sx >= 0 && sy >= 0 &&
			    dx >= 0 && dy >= 0 && w > 0 && h > 0 && px <= 0 && py <= 0 && px + w >= (int64_t)fWidth &&
			    py + h >= (int64_t)fHeight && sx - px + (int64_t)fWidth <= (int64_t)s->width &&
			    sy - py + (int64_t)fHeight <= (int64_t)s->height) {
				if (!a52q_gpu_frame_is_gpu()) {
					IOLockLock(fShadowLock);
					a52q_gpu_frame_owner(true);
					IOLockUnlock(fShadowLock);
				}
				a52shown = a52q_gpu_show(s->memory, s->kernelAddress(), s->offset, s->bytesPerRow,
				    (uint32_t)(sx - px), (uint32_t)(sy - py));
			}
			s->release();
		}
	}
	if (a52shown) {
		a52q_ui_perf_compose(a52t0);
	} else {
		a52q_gpu_frame_cpu();
		a52q_gpu_settle();
		compose(rec);
	}
"""


def transform(text):
    def change(old, new):
        nonlocal text
        if text.count(old) != 1:
            raise ValueError('display 60 anchor changed: ' + old[:80])
        text = text.replace(old, new, 1)

    change('extern "C" void a52q_kp(unsigned, int);\n',
           'extern "C" void a52q_kp(unsigned, int);\nextern "C" void a52q_gpu_settle(void);\n'
           'extern "C" uint32_t a52q_ui_next_tick_us(uint32_t);\n' + EXTERNS)
    change('\tcompose(rec);\n', SWAP)
    change('\tIOLockLock(fShadowLock);\n\tuint64_t a52t0 = mach_absolute_time();\n\t/* V76',
           '\tIOLockLock(fShadowLock);\n\ta52q_gpu_frame_owner(false);\n\tuint64_t a52t0 = mach_absolute_time();\n\t/* V76')
    change('\t\tif (a52gpu < 0) bzero(', '\t\tif (a52gpu == 2) { IOLockUnlock(fShadowLock); return false; }\n\t\tif (a52gpu < 0) bzero(')
    change('fb->fDirty = true; IOLockUnlock(fb->fLock);\n\t}\n\tsender->setTimeoutUS(SWEET_FB_VSYNC_US);\n#else',
           'fb->fDirty = true; IOLockUnlock(fb->fLock);\n\t}\n'
           '\tsender->setTimeoutUS(a52q_ui_next_tick_us(SWEET_FB_VSYNC_US));\n#else')
    return text

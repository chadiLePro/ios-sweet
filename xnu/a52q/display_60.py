"""V89r35: finished frames and a steady 60 Hz clock in the A52 SweetFramebuffer (after display_trace).

swap(): wait for the GPU work queued so far before the CPU copies the surface. Trial 12
showed unfinished GPU tiles on the screen as rectangles. The timer aims at fixed times;
it was re-armed 16.7 ms after the panel copy ended, so every copy slowed the frame clock.
Both do nothing new unless their bit of the boot-arg a52qdisp is set (a52q_gpu.c).
"""

TARGET = 'iokit/Kernel/arm/SweetFramebuffer.cpp'


def transform(text):
    def change(old, new):
        nonlocal text
        if text.count(old) != 1:
            raise ValueError('display 60 anchor changed: ' + old[:80])
        text = text.replace(old, new, 1)

    change('extern "C" void a52q_kp(unsigned, int);\n',
           'extern "C" void a52q_kp(unsigned, int);\nextern "C" void a52q_gpu_settle(void);\n'
           'extern "C" uint32_t a52q_ui_next_tick_us(uint32_t);\n')
    change('\tcompose(rec);\n', '\ta52q_gpu_settle();\n\tcompose(rec);\n')
    change('fb->fDirty = true; IOLockUnlock(fb->fLock);\n\t}\n\tsender->setTimeoutUS(SWEET_FB_VSYNC_US);\n#else',
           'fb->fDirty = true; IOLockUnlock(fb->fLock);\n\t}\n'
           '\tsender->setTimeoutUS(a52q_ui_next_tick_us(SWEET_FB_VSYNC_US));\n#else')
    return text

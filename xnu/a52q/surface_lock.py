"""V89r40: a read-only IOSurface lock waits for the GPU, in the A52 SweetSurface.

Trial 16: PosterBoard compressed wallpaper previews while the GPU still drew them. The saved
files are black up to one block in reading order and right after it. An iPhone's lock waits
for the GPU's writes; this driver's lock only returned a counter. a52q_gpu_read_lock()
(a52q_gpu.c) does the waiting; locks for writing return at once, as before.
"""

TARGET = 'iokit/Kernel/arm/SweetSurface.cpp'
LOCK = ('IOSurfaceRootUserClient::trapLock(void *id, __unused void *options, void *seedOut,\n'
        '    void *, void *, void *)\n{\n'
        '\tSweetSurface *s = sweet_surface_held(fLock, fRefs, (uint32_t)(uintptr_t)id);\n'
        '\tif (s == NULL) {\n\t\treturn kIOReturnNotFound;\n\t}\n')
INCLUDE = '#include "a52q_ui_bridge.h"\n'


def transform(source):
    if 'a52q_gpu_read_lock' in source:
        raise ValueError('SweetSurface.cpp: already edited')
    for old, new in (
            (INCLUDE, INCLUDE + 'extern "C" bool a52q_gpu_read_lock(uint32_t, bool);\n'
             'extern "C" void flush_dcache64(addr64_t, unsigned, int);\n'),
            (LOCK, LOCK + '#if defined(A52Q)\n'
             '\tIOBufferMemoryDescriptor *a52b = OSDynamicCast(IOBufferMemoryDescriptor, s->memory);\n'
             '\tif (a52b != NULL && a52q_gpu_read_lock(s->id, ((uintptr_t)options & kIOSurfaceLockReadOnly) != 0)) {\n'
             '\t\t/* it was still being drawn: drop what the CPU caches hold of it */\n'
             '\t\tflush_dcache64((addr64_t)(uintptr_t)a52b->getBytesNoCopy(), (unsigned)s->allocSize, FALSE);\n'
             '\t}\n#endif\n')):
        if source.count(old) != 1:
            raise ValueError('SweetSurface.cpp: lock anchor changed')
        source = source.replace(old, new)
    return source
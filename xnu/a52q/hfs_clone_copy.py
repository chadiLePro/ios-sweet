"""V85: clonefile(2) fallback for regular files on HFS (A52 /var).

Observed (post-V84 installd/Library/Logs/MobileInstallation): every staged
system app (Calendar, Mail, Shortcuts...) fails in
-[MIFileManager _stageURLByCopying:...] with "clonefile failed ... Operation
not supported" (POSIX 45), because HFS has no VNOP_CLONEFILE. The /var of a
real iPhone is APFS. A clone is a copy-on-write copy, so a full data copy is
observably equivalent for the caller (only space use differs).

Only when VNOP_CLONEFILE returns ENOTSUP, for a VREG source on an HFS vnode
(VT_HFS), with no target vnode: create the target with the attributes the
clone path already prepared, copy the data fork, then apply the source BSD
flags last (an immutable source must not block the copy). Directories,
symlinks, other filesystems and every other error keep the original result.
The existing post-processing (attribute fallback, MAC label, name/parent,
fsevents) runs unchanged on the created vnode.
"""
TARGET = 'bsd/vfs/vfs_syscalls.c'
FUNCTION = 'static int\nclonefile_internal('
CALL = '\terror = VNOP_CLONEFILE(fvp, tdvp, &tvp, cnp, &nva, vnop_flags, ctx);\n'
HOOK = '''#if defined(ARM64_BOARD_CONFIG_A52Q)
\tif (error == ENOTSUP && v_type == VREG && tvp == NULLVP) {
\t\terror = a52q_clone_copy(fvp, tdvp, &tvp, cnp, &nva, ctx);
\t}
#endif
'''
HELPER = r'''#if defined(ARM64_BOARD_CONFIG_A52Q)
static int a52q_clone_copy(vnode_t fvp, vnode_t tdvp, vnode_t *tvpp,
    struct componentname *cnp, struct vnode_attr *nva, vfs_context_t ctx);
/* V85: HFS has no clonefile; emulate it for regular files by a data copy. */
static int
a52q_clone_copy(vnode_t fvp, vnode_t tdvp, vnode_t *tvpp,
    struct componentname *cnp, struct vnode_attr *nva, vfs_context_t ctx)
{
	static unsigned lines;
	const int chunk = 64 * 1024;
	struct vnode_attr source, flags_va;
	vnode_t tvp = NULLVP;
	uint32_t flags = 0;
	int have_flags = 0, error, residual = 0;
	off_t size, offset;
	caddr_t buffer;

	if (vnode_vtype(fvp) != VREG || vnode_tag(fvp) != VT_HFS ||
	    vnode_mount(fvp) != vnode_mount(tdvp)) {
		return ENOTSUP;
	}
	VATTR_INIT(&source);
	VATTR_WANTED(&source, va_data_size);
	if ((error = vnode_getattr(fvp, &source, ctx)) != 0) {
		return error;
	}
	if (!VATTR_IS_SUPPORTED(&source, va_data_size)) {
		return ENOTSUP;
	}
	size = (off_t)source.va_data_size;
	if (VATTR_IS_ACTIVE(nva, va_flags)) {
		flags = nva->va_flags;
		have_flags = 1;
		VATTR_CLEAR_ACTIVE(nva, va_flags);
	}
	error = VNOP_CREATE(tdvp, &tvp, cnp, nva, ctx);
	if (have_flags) {
		VATTR_SET_ACTIVE(nva, va_flags);
		VATTR_SET_SUPPORTED(nva, va_flags);
	}
	if (error != 0 || tvp == NULLVP) {
		return error ? error : EIO;
	}
	buffer = kalloc_data(chunk, Z_WAITOK);
	if (buffer == NULL) {
		error = ENOMEM;
	}
	for (offset = 0; !error && offset < size;) {
		int count = (int)MIN((off_t)chunk, size - offset);
		error = vn_rdwr(UIO_READ, fvp, buffer, count, offset, UIO_SYSSPACE,
		    IO_NOAUTH, vfs_context_ucred(ctx), &residual, vfs_context_proc(ctx));
		if (!error && residual) {
			error = EIO;
		}
		if (!error) {
			error = vn_rdwr(UIO_WRITE, tvp, buffer, count, offset, UIO_SYSSPACE,
			    IO_NOAUTH, vfs_context_ucred(ctx), &residual, vfs_context_proc(ctx));
		}
		if (!error && residual) {
			error = EIO;
		}
		offset += count;
	}
	if (buffer != NULL) {
		kfree_data(buffer, chunk);
	}
	if (error) {
		(void)VNOP_REMOVE(tdvp, tvp, cnp, 0, ctx);
		vnode_put(tvp);
		return error;
	}
	if (have_flags && flags != 0) {
		VATTR_INIT(&flags_va);
		VATTR_SET(&flags_va, va_flags, flags);
		(void)vnode_setattr(tvp, &flags_va, ctx);
	}
	if (__atomic_fetch_add(&lines, 1U, __ATOMIC_RELAXED) < 4) {
		printf("A52Q clonefile: HFS data-copy fallback (%lld bytes)\n", (long long)size);
	}
	*tvpp = tvp;
	return 0;
}
#endif

'''


def transform(text):
    if 'a52q_clone_copy' in text:
        raise ValueError('clonefile fallback already applied')
    if text.count(FUNCTION) != 1 or text.count(CALL) != 1:
        raise ValueError('clonefile_internal anchors changed')
    begin = text.index(FUNCTION)
    if text.index(CALL) < begin:
        raise ValueError('VNOP_CLONEFILE call outside clonefile_internal')
    text = text.replace(CALL, CALL + HOOK)
    return text[:begin] + HELPER + text[begin:]

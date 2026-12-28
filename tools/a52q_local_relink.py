#!/usr/bin/env python3
"""Rebuild changed A52Q kernel units on Linux/WSL and relink the CI kernel.

GitHub's Mac runners are often unavailable. A full build is still made there;
this tool reuses one: it needs the CI artifact (object archive, link options,
buildtree.tgz) and the exact source it was built from. It recompiles only the
units in UNITS, swaps them into a copy of the archive and links with ld64.

  a52q_local_relink.py --artifact kernel/run241-attempt5 --base-source OLD_TREE \
      --work ~/a52/relink --llvm LLVM18_BIN --ld arm64-apple-darwin20.0.0-ld

It refuses to run if the base source does not reproduce the artifact's staged
files, or if any other file under xnu/a52q or shim/a52q differs (such a change
needs a full build). Upstream clang lacks Apple's __builtin_xnu_* type queries:
the recorded answers are read from the base object, and a type without one is a
compile error. Not a boot claim. No CTF or dSYM is produced.
"""
import argparse, concurrent.futures, hashlib, importlib.util, json, os, re, shlex
import shutil, struct, subprocess, sys, tarfile
from pathlib import Path

RUNNER = '/Users/runner/work/ios-sweet/ios-sweet/dxb'
NAME = 'kernel.development.a52q'
# source file -> staged directory
STAGED = {'a52q_data_proxy.c': 'bsd/dev', 'a52q_ui_bridge.c': 'bsd/dev', 'a52q_gpu.c': 'bsd/dev',
          'A52Accelerator.cpp': 'iokit/Kernel/arm', 'a52q_early.c': 'osfmk/arm64'}
# compiled unit, component, archive member
UNITS = [('osfmk/arm64/sweet_early.c', 'osfmk', 'sweet_early.o'),
         ('bsd/dev/a52q_data_proxy.c', 'bsd', 'a52q_data_proxy.o'),
         ('bsd/dev/a52q_ui_bridge.c', 'bsd', 'a52q_ui_bridge.o'),
         ('bsd/dev/sweet_rpmh.c', 'bsd', 'sweet_rpmh.o'),              # includes a52q_gpu.c
         ('iokit/Kernel/arm/SweetPlatformExpert.cpp', 'iokit', 'SweetPlatformExpert.cpo')]  # A52Accelerator.cpp
# Cortex-A55/A76: LRCPC but not LRCPC2, so ldapur/stlur must never be emitted.
CPU = ['-mcpu=cortex-a55', '-march=armv8.2-a+crypto+rcpc', '-Xclang', '-target-feature', '-Xclang', '-rcpc-immo']
CHKSTK = '''.section __TEXT,__text,regular,pure_instructions
.build_version macos, 15, 0
.p2align 2
.globl ___chkstk_darwin
___chkstk_darwin:
b ___chkstk_darwin_probe
___chkstk_darwin_probe:
cmp x9, #1, lsl #12
mov x10, sp
b.lo 2f
1: sub x10, x10, #1, lsl #12
ldrb wzr, [x10]
sub x9, x9, #1, lsl #12
cmp x9, #1, lsl #12
b.hi 1b
2: sub x10, x10, x9
ldrb wzr, [x10]
ret
; profiling is not built in: report an empty profile and refuse to write one
.globl ___llvm_profile_get_size_for_buffer_internal
___llvm_profile_get_size_for_buffer_internal:
mov x0, #0
ret
.globl ___llvm_profile_write_buffer_internal
___llvm_profile_write_buffer_internal:
mov w0, #-1
ret
.subsections_via_symbols
'''


def run(cmd, **kw):
    r = subprocess.run([str(c) for c in cmd], capture_output=True, text=True, **kw)
    if r.returncode:
        raise SystemExit(f'{Path(str(cmd[0])).name} failed:\n' + (r.stdout + r.stderr)[-3000:])
    return r.stdout


def staged(source, name):
    here = Path(source) / 'xnu/a52q'
    text = (here / name).read_text()
    if name == 'a52q_early.c':
        spec = importlib.util.spec_from_file_location('text_console_' + str(abs(hash(here))), here / 'text_console.py')
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        text = module.early(text)
    return text


def others(source):
    out = {}
    for top in ('xnu/a52q', 'shim/a52q'):
        for p in sorted((Path(source) / top).rglob('*')):
            if p.is_file() and '__pycache__' not in p.parts and p.name not in (*STAGED, 'text_console.py'):
                out[p.relative_to(source).as_posix()] = hashlib.sha256(p.read_bytes().replace(b'\r\n', b'\n')).hexdigest()
    return out


def sections(d):
    n, o, secs, sym = struct.unpack_from('<I', d, 16)[0], 32, [], None
    for _ in range(n):
        c, z = struct.unpack_from('<II', d, o)
        if c == 0x19:
            for i in range(struct.unpack_from('<I', d, o + 64)[0]):
                q = o + 72 + 80 * i
                a, sz, off, _, ro, nr, _ = struct.unpack_from('<QQIIIII', d, q + 32)
                secs.append((d[q:q + 16].rstrip(b'\0').decode(), a, sz, off, ro, nr))
        elif c == 2:
            sym = struct.unpack_from('<4I', d, o + 8)
        o += z
    return secs, sym


def kalloc_records(d):
    """[(section, name, signature, raw scalar words)] of a relocatable object."""
    secs, sym = sections(d)

    def cstr(a):
        for _, sa, sz, off, _, _ in secs:
            if sa <= a < sa + sz:
                o = off + a - sa
                return d[o:d.index(b'\0', o)].decode()
        raise SystemExit('unresolved kalloc string')
    out = []
    for n, _, sz, off, ro, nr in secs:
        if n not in ('__kalloc_type', '__kalloc_var'):
            continue
        size, sig = (64, 32) if n == '__kalloc_type' else (80, 64)
        rel = {a: (w & 0xffffff, w >> 27 & 1) for a, w in (struct.unpack_from('<iI', d, ro + 8 * i) for i in range(nr))}
        for k in range(0, sz, size):
            f = []
            for j in range(0, size, 8):
                v = struct.unpack_from('<Q', d, off + k + j)[0]
                if k + j in rel:
                    i, ext = rel[k + j]
                    v = cstr(v + (struct.unpack_from('<Q', d, sym[0] + 16 * i + 8)[0] if ext else 0))
                f.append(v)
            out.append((n, f[2], f[sig // 8], tuple(x for x in f if isinstance(x, int))))
    return out


def type_header(records):
    sig = {}
    for _, name, s, _ in records:
        if sig.setdefault(name[5:], s) != s:
            raise SystemExit('conflicting signatures for ' + name)
    h = ['#pragma once', '#ifdef __cplusplus', 'extern "C++" {',
         'template<class T> struct a52_xt { static_assert(sizeof(T) == 0, "type has no recorded XNU signature"); };']
    for name, s in sig.items():
        t = name
        if name == 'uint64_t':
            t, s = 'unsigned long long', '2'
        else:
            h.append(('struct ' if name == 'A52V2BO' else 'class ') + name + ';')
        mask = 0
        for c in s:
            mask |= 1 << int(c, 16)
        h.append(f'template<> struct a52_xt<{t}> {{ static constexpr char s[] = "{s}"; static constexpr unsigned m = {mask:#x}; }};')
    return '\n'.join(h + ['}', '#define __builtin_xnu_type_signature(...) (a52_xt<__VA_ARGS__>::s)',
                          '#define __builtin_xnu_type_summary(...) (a52_xt<__VA_ARGS__>::m)', '#endif', ''])


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--artifact', type=Path, required=True)
    p.add_argument('--base-source', type=Path, required=True, help='repository tree of the commit the artifact was built from')
    p.add_argument('--source', type=Path, default=Path(__file__).resolve().parents[1])
    p.add_argument('--work', type=Path, required=True)
    p.add_argument('--llvm', type=Path, required=True, help='directory with clang, llvm-ar and llvm-objdump')
    p.add_argument('--ld', type=Path, required=True)
    a = p.parse_args()
    for k in ('artifact', 'base_source', 'source', 'work', 'llvm', 'ld'):
        setattr(a, k, getattr(a, k).expanduser().resolve())
    art, link = a.artifact, a.artifact / (NAME + '.link')
    digest = hashlib.sha256((art / NAME).read_bytes()).hexdigest()
    if (art / 'SHA256SUMS').read_text().split()[0] != digest:
        raise SystemExit('base kernel hash differs')
    if others(a.base_source) != others(a.source):
        raise SystemExit('a file outside the recompiled units changed: full build needed')
    tree, objs = a.work / 'tree', a.work / 'obj'
    if not (tree / 'xnu').exists():
        tree.mkdir(parents=True)
        with tarfile.open(art / 'buildtree.tgz') as t:
            t.extractall(tree, filter='data')
    shutil.rmtree(objs, ignore_errors=True)
    objs.mkdir(parents=True)
    report = json.loads((art / 'a52q-overlay.json').read_text())['files_sha256']
    for name, folder in STAGED.items():
        if hashlib.sha256(staged(a.base_source, name).encode()).hexdigest() != report[f'{folder}/{name}']:
            raise SystemExit('base source does not reproduce the artifact: ' + name)
    for f, h in report.items():
        if Path(f).name not in STAGED and hashlib.sha256((tree / 'xnu' / f).read_bytes()).hexdigest() != h:
            raise SystemExit('build tree differs from the artifact: ' + f)
    for name, folder in STAGED.items():
        (tree / 'xnu' / folder / name).write_text(staged(a.source, name))
    archive = a.work / (NAME + '.a')
    shutil.copyfile(link / (NAME + '.a'), archive)
    order = run([a.llvm / 'llvm-ar', 't', archive])
    run([a.llvm / 'llvm-ar', 'x', archive, UNITS[-1][2]], cwd=a.work)
    base_records = kalloc_records((a.work / UNITS[-1][2]).read_bytes())
    (a.work / 'xnu_types.h').write_text(type_header(base_records))
    # clang rejects *(void *) inside a check that generates no code: skip it for C++.
    roots = []
    for i, f in enumerate((tree / 'xnu/osfmk/kern/kalloc.h', tree / 'build/xnu.obj/EXPORT_HDRS/osfmk/kern/kalloc.h')):
        s, n = re.subn(r'(#define KALLOC_TYPE_ASSERT_COMPATIBLE_POINTER\(ptr, type\)) *\\\n(?:.*\\\n)*.*\n',
                       r'\1 _Static_assert(1, "")\n', f.read_text())
        if n != 1:
            raise SystemExit('kalloc.h check not found')
        (a.work / f'kalloc{i}.h').write_text(s)
        roots.append({'type': 'file', 'name': str(f), 'external-contents': str(a.work / f'kalloc{i}.h')})
    (a.work / 'vfs.yaml').write_text(json.dumps({'version': 0, 'roots': roots}))

    def compile_unit(unit):
        source, component, member = unit
        cwd = tree / 'build/xnu.obj/DEVELOPMENT_ARM64_A52Q' / component / 'DEVELOPMENT'

        def flags(name):
            s = (cwd / name).read_text().replace('\0', ' ').replace('\n', ' ')
            s = re.sub(r'(-D\w+=)(\(\(.*?\)[^()]*\))', lambda m: m[1] + shlex.quote(m[2]), s)
            return [w.replace(RUNNER, str(tree)) for w in shlex.split(s)[1:] if not w.startswith('-I/Applications')]
        cxx = source.endswith('.cpp')
        cmd = [a.llvm / 'clang', '-target', 'arm64-apple-macos15.0']
        if cxx:
            cmd += ['--driver-mode=g++', *flags('.CXXFLAGS')]
        cmd += flags('.CFLAGS') + CPU + ['-w', f'-fmacro-prefix-map={tree}={RUNNER}']
        if cxx:
            cmd += ['-include', a.work / 'xnu_types.h', '-ivfsoverlay', a.work / 'vfs.yaml']
        run(cmd + ['-c', tree / 'xnu' / source, '-o', objs / member], cwd=cwd)
        code = run([a.llvm / 'llvm-objdump', '-d', '--mcpu=cortex-a55', '--no-show-raw-insn', objs / member])
        if '<unknown>' in code or re.search(r'\t(?:ldapur|stlur)', code):
            raise SystemExit(member + ' has an instruction the A52 CPU lacks')
    with concurrent.futures.ThreadPoolExecutor(len(UNITS)) as pool:
        list(pool.map(compile_unit, UNITS))
    if sorted(kalloc_records((objs / UNITS[-1][2]).read_bytes())) != sorted(base_records):
        raise SystemExit('kalloc type records changed: full build needed')
    run([a.llvm / 'llvm-ar', 'r', archive, *(objs / m for _, _, m in UNITS)])
    if run([a.llvm / 'llvm-ar', 't', archive]) != order:
        raise SystemExit('archive member order changed')
    (a.work / 'chkstk.s').write_text(CHKSTK)
    run([a.llvm / 'clang', '-target', 'arm64-apple-macos15.0', '-c', a.work / 'chkstk.s', '-o', a.work / 'chkstk.o'])
    base = (art / NAME).read_bytes()
    pos = base.index(b'__symbolsets\0\0\0\0__LINKINFO')
    size, off = struct.unpack_from('<QI', base, pos + 40)
    (a.work / 'symbolsets').write_bytes(base[off:off + size])
    options = []
    for w in shlex.split((link / (NAME + '.linkarguments')).read_text()):
        if w.startswith('-Wl,'):
            options += w[4:].split(',')
    options.remove('-new_linker')
    # ld64 applies this rename (ld-prime does not); the CI kernel keeps the segment.
    if options[-3:] != ['-rename_segment', '__LASTDATA_CONST', '__LAST']:
        raise SystemExit('link options changed')
    out = a.work / NAME
    run([a.ld, '-arch', 'arm64', '-platform_version', 'macos', '15.0', '15.0', *options[:-3],
         '-sectalign', '__TEXT', '__copyio_vectors', '0x10', '-S', '-sectcreate', '__LINKINFO', '__symbolsets', a.work / 'symbolsets',
         art / 'libfirehose_kernel.a', '-force_load', archive, a.work / 'chkstk.o',
         '-exported_symbols_list', link / (NAME + '.exp'), '-alias_list', link / (NAME + '.alias.exp'), '-o', out])
    sys.path.insert(0, str(a.source / 'tools'))
    from a52q_payload import validate_kernel
    validate_kernel(out.read_bytes())
    result = hashlib.sha256(out.read_bytes()).hexdigest()
    (a.work / 'SHA256SUMS').write_text(f'{result}  {NAME}\n')
    (a.work / 'relink.json').write_text(json.dumps({'target': 'A52Q', 'base_kernel_sha256': digest, 'kernel_sha256': result,
        'units': [u[0] for u in UNITS], 'sources_sha256': {n: hashlib.sha256(staged(a.source, n).encode()).hexdigest() for n in STAGED},
        'status': 'locally relinked with upstream clang and ld64; no CTF/dSYM; no boot claim'}, indent=2) + '\n')
    print(result)


if __name__ == '__main__':
    main()
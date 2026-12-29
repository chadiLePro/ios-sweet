#!/usr/bin/env python3
"""Package an A52Q kernel into an iOS BOOT image (V89r40 settings). Linux/WSL.

Runs the existing steps in order: UFS-only payload, root plan, /var plan, final
payload, shim build, BOOT image. Each step keeps its own checks. It writes files
in --out only, never to a phone. See docs/A52Q-BUILD.md for the inputs.
"""
import argparse, hashlib, json, subprocess, sys, time
from pathlib import Path

TOOLS = Path(__file__).resolve().parent
FEATURES = ['--memory-mib', 3968, '--smp-cpus', 8, '--ios-exec-development', '--local-boot-manifest',
            '--development-ui-recorded-profile', '--writable-var-development', '--abort-reason', '--gpu-probe', 13,
            '--sweetmtl', 2, '--mtl-kick', 'backboardd,SpringBoard', '--gpu-perf', 7, '--gpu-client-mb', 512,
            '--display-sync', 127, '--fast-start']


def run(name, *args):
    start = time.time()
    r = subprocess.run([sys.executable, '-B', str(TOOLS / name), *map(str, args)], capture_output=True, text=True, cwd=TOOLS)
    print(f'{name}: exit {r.returncode}, {time.time() - start:.0f} s', flush=True)
    if r.returncode:
        raise SystemExit((r.stdout + r.stderr)[-3000:])


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    for name, text in (('kernel', 'kernel.development.a52q'), ('evidence', 'files captured from the phone (cmdline, iomem, live.dtb, boot.img ...)'),
                       ('gpu-firmware', 'directory with the Adreno 618 firmware from the phone'), ('cpu-log', 'console of the CPU diagnostic'),
                       ('ufs-build', 'build.json of the UFS read test'), ('ufs-log', 'console of the UFS read test'),
                       ('gpt-capture', 'captured partition table'), ('root', 'iOS root image'), ('root-record', 'its .verified.json'),
                       ('var', 'iOS /var image'), ('var-record', 'its .verified.json'), ('out', 'new output directory')):
        p.add_argument('--' + name, type=Path, required=True, help=text)
    a = p.parse_args()
    for k, v in vars(a).items():
        setattr(a, k, v.expanduser().resolve())
    a.out.mkdir(parents=True)               # refuses an existing directory
    ufs, root, var, final, image = (a.out / n for n in ('ufs-only.payload', 'root-plan.json', 'var-plan.json', 'ios.payload', 'a52q-ios-UNTESTED.img'))
    base = ['--kernel', a.kernel, '--evidence', a.evidence, '--cpu-log', a.cpu_log,
            '--ufs-selftest-build', a.ufs_build, '--ufs-selftest-log', a.ufs_log]
    run('a52q_payload.py', *base, '--out', ufs)
    run('a52q_persistent_root.py', '--image', a.root, '--validation', a.root_record, '--gpt-capture', a.gpt_capture,
        '--ufs-payload', str(ufs) + '.json', '--kernel', a.kernel, '--out', root)
    run('a52q_persistent_data.py', '--image', a.var, '--validation', a.var_record, '--root-plan', root,
        '--gpt-capture', a.gpt_capture, '--out', var)
    run('a52q_payload.py', *base, *FEATURES, '--ufs-ios-root-plan', root, '--development-var-plan', var,
        '--gpu-firmware', a.gpu_firmware, '--out', final)
    run('build_a52q_diag.py', '--evidence', a.evidence, '--payload', final, '--out', a.out / 'shim')
    run('package_a52q_diag.py', '--evidence', a.evidence, '--build', a.out / 'shim', '--mkbootimg', TOOLS / 'mkbootimg.py',
        '--ufs-ios-root-plan', root, '--out', image)
    print('boot-args:', json.loads(Path(str(final) + '.json').read_text())['boot_args'])
    print('BOOT', hashlib.sha256(image.read_bytes()).hexdigest(), image)


if __name__ == '__main__':
    main()

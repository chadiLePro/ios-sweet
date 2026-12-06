"""V85 kernel overlay: XPC extension cache pins, HFS clonefile fallback, hw.machine guard."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'xnu/a52q'))
import hfs_clone_copy  # noqa: E402


def other_board(text):
    lines, depth = [], 0
    for line in text.splitlines():
        if line == '#if defined(ARM64_BOARD_CONFIG_A52Q)':
            depth += 1
        elif depth and line == '#endif':
            depth -= 1
        elif not depth and line.strip():
            lines.append(line)
    return '\n'.join(lines)


SOURCE = ('int x;\nstatic int\nclonefile_internal(vnode_t fvp)\n{\n' + hfs_clone_copy.CALL +
          '\n\tif (!error && tvp) {\n\t}\n}\n')


class CloneCopyTransformTests(unittest.TestCase):
    def test_hook_and_helper_are_a52q_only(self):
        changed = hfs_clone_copy.transform(SOURCE)
        self.assertEqual(other_board(changed), other_board(SOURCE))
        self.assertLess(changed.index('a52q_clone_copy(vnode_t fvp'), changed.index('static int\nclonefile_internal('))
        # forward declaration precedes the definition
        self.assertLess(changed.index('static int a52q_clone_copy('), changed.index('\na52q_clone_copy(vnode_t fvp'))
        self.assertIn('error == ENOTSUP && v_type == VREG && tvp == NULLVP', changed)
        self.assertIn('vnode_tag(fvp) != VT_HFS', changed)

    def test_rejects_reapply_and_moved_anchors(self):
        with self.assertRaises(ValueError):
            hfs_clone_copy.transform(hfs_clone_copy.transform(SOURCE))
        with self.assertRaises(ValueError):
            hfs_clone_copy.transform(SOURCE.replace(hfs_clone_copy.CALL, ''))
        with self.assertRaises(ValueError):
            hfs_clone_copy.transform(SOURCE + hfs_clone_copy.CALL)
        with self.assertRaises(ValueError):
            hfs_clone_copy.transform(hfs_clone_copy.CALL + SOURCE.replace(hfs_clone_copy.CALL, ''))


class OverlayListTests(unittest.TestCase):
    def test_kern_mib_guard_and_clone_transform_are_applied(self):
        text = (ROOT / 'xnu/a52q/apply.py').read_text(encoding='utf-8')
        self.assertIn("'bsd/kern/kern_mib.c',", text)
        self.assertIn('hfs_clone_copy.transform(read(hfs_clone_copy.TARGET))', text)
        self.assertLess(text.index('keybag_trace.vfs(read(keybag_trace.VFS))'),
                        text.index('hfs_clone_copy.transform(read(hfs_clone_copy.TARGET))'))


class XpcExtensionCachePolicyTests(unittest.TestCase):
    def test_pins_match_metadata_and_reject_mutations(self):
        compiler = shutil.which('gcc')
        if os.name == 'nt' and Path('C:/winlibs/mingw64/bin/gcc.exe').exists():
            compiler = 'C:/winlibs/mingw64/bin/gcc.exe'
        if not compiler:
            self.skipTest('native C compiler unavailable')
        meta = json.loads((ROOT / 'xnu/a52q/ios16-20H392-xpc-extensions-cache-pin.json').read_text())
        launchd = json.loads((ROOT / 'xnu/a52q/ios16-20H392-launchd-cache-pin.json').read_text())
        self.assertEqual(meta['query'], dict(launchd['query'], client_requirement=meta['query']['client_requirement']))
        self.assertTrue(all(d['executable_page_hashes_match'] for d in meta['directories']))
        self.assertFalse(meta['entitlements_granted'] or meta['platform_status_granted'])

        def array(value): return '{' + ','.join(str(b) for b in bytes.fromhex(value)) + '}'
        text = r'''
#include <assert.h>
#include <string.h>
#include "a52q_boot_cache_policy.h"
int main(void) {
 uint8_t code[32]=CODE, signature[32]=SIGNATURE, hashes[][20]={HASHES}, boot[][20]={BOOT};
 assert(a52q_xpc_ext_measurements_match(code,CODE_BYTES,signature,SIG_BYTES));
 for(unsigned i=0;i<32;i++){
  code[i]^=1;assert(!a52q_xpc_ext_measurements_match(code,CODE_BYTES,signature,SIG_BYTES));code[i]^=1;
  signature[i]^=1;assert(!a52q_xpc_ext_measurements_match(code,CODE_BYTES,signature,SIG_BYTES));signature[i]^=1;
 }
 assert(!a52q_xpc_ext_measurements_match(code,CODE_BYTES+1,signature,SIG_BYTES));
 assert(!a52q_xpc_ext_measurements_match(code,CODE_BYTES,signature,SIG_BYTES-1));
 assert(!a52q_xpc_ext_measurements_match(NULL,CODE_BYTES,signature,SIG_BYTES));
 /* the two caches never answer for each other */
 assert(!a52q_boot_cache_measurements_match(code,CODE_BYTES,signature,SIG_BYTES));
 for(unsigned i=0;i<2;i++){
  assert(a52q_xpc_ext_hash_index(hashes[i],20)==(int)i);
  assert(a52q_boot_cache_hash_index(hashes[i],20)<0);
  assert(a52q_xpc_ext_hash_index(boot[i],20)<0);
  for(unsigned j=0;j<20;j++){hashes[i][j]^=1;assert(a52q_xpc_ext_hash_index(hashes[i],20)<0);hashes[i][j]^=1;}
 }
 assert(a52q_xpc_ext_hash_index(NULL,20)<0);
 assert(a52q_xpc_ext_hash_index(hashes[0],19)<0);
 return 0;
}
'''.replace('CODE_BYTES', str(meta['bytes'])).replace('SIG_BYTES', str(meta['signature_bytes']))
        text = text.replace('CODE', array(meta['sha256'])).replace('SIGNATURE', array(meta['signature_sha256']))
        text = text.replace('HASHES', ','.join(array(d['cdhash']) for d in meta['directories']))
        text = text.replace('BOOT', ','.join(array(d['cdhash']) for d in launchd['directories']))
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / 'xpc.c'
            source.write_text(text)
            executable = Path(directory) / ('xpc.exe' if os.name == 'nt' else 'xpc')
            built = subprocess.run([compiler, '-std=c11', '-Wall', '-Wextra', '-Werror',
                                    '-I', str(ROOT / 'xnu/a52q'), str(source), '-o', str(executable)],
                                   capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stderr)
            subprocess.run([str(executable)], check=True, capture_output=True)


class AmfiSourceTests(unittest.TestCase):
    def test_xpc_client_and_signature_admission_are_narrow(self):
        text = (ROOT / 'xnu/a52q/a52q_amfi.c').read_text(encoding='utf-8')
        body = text[text.index('static int a52q_xpc_ext_client_allowed(void)\n{'):]
        body = body[:body.index('\n}\n')]
        for needed in ('a52q_verified_catalog_blob(blob) < 0', 'csb_platform_binary',
                       '"com.apple.private.amfi.can-check-trust-cache"', 'CS_VALID | CS_SIGNED'):
            self.assertIn(needed, body)
        admit = text[text.index('/* V85: the same treatment for the exact XPC extension-point cache. */'):]
        admit = admit[:admit.index('return KERN_SUCCESS;')]
        for needed in ('!blob->csb_entitlements', 'a52q_xpc_ext_hash_index(blob->csb_cdhash',
                       'a52q_readonly_root_vnode(blob->csb_vnode', 'a52q_xpc_ext_files_verified(blob->csb_vnode)'):
            self.assertIn(needed, admit)
        self.assertNotIn('CS_PLATFORM_BINARY', admit)
        expert = (ROOT / 'xnu/a52q/A52PlatformExpert.cpp').read_text(encoding='utf-8')
        self.assertEqual(expert.count('a52q_amfi_query_client_allowed()'), 3)
        self.assertNotIn('a52q_boot_cache_client_allowed()', expert)


if __name__ == '__main__':
    unittest.main()

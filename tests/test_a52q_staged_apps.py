"""V89r30: the 32 stock apps may run from /var by exact measured identity only (compiles the real C)."""
import json
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SRC = (ROOT / 'xnu/a52q/a52q_amfi.c').read_text(encoding='utf-8').replace('\r\n', '\n')

PREFIX = r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include "a52q_root_code_catalog.h"
#include "a52q_boot_cache_policy.h"
#define CS_CDHASH_LEN 20
#define CS_VALID 1
#define MNT_ROOTFS 0x4000
#define VREG 1
typedef struct { int unused; } CS_GenericBlob;
struct vfsstatfs { char f_fstypename[16], f_mntfromname[64]; };
struct mount { unsigned flags; struct vfsstatfs st; };
typedef struct mount *mount_t;
struct vnode { int type; mount_t mp; };
typedef struct vnode *vnode_t;
struct cs_blob { unsigned csb_flags; uint8_t csb_cdhash[20]; vnode_t csb_vnode; const void *csb_entitlements_blob, *csb_der_entitlements_blob; };
struct vnode root_vnode; vnode_t rootvnode = &root_vnode;
static size_t xml_n, der_n; static int ufs = 1, boot_client, ext_client;
static mount_t vnode_mount(vnode_t v) { return v->mp; }
static int vnode_vtype(vnode_t v) { return v->type; }
static unsigned vfs_flags(mount_t m) { return m->flags; }
static struct vfsstatfs *vfs_statfs(mount_t m) { return &m->st; }
int a52q_ufs_root_named(const char *n) { return ufs && !strcmp(n, "a52ios0"); }
static int csblob_get_entitlements(struct cs_blob *b, void **o, size_t *n) { *o = (void *)b->csb_entitlements_blob; *n = xml_n; return 0; }
static int csblob_get_der_entitlements(struct cs_blob *b, const CS_GenericBlob **o, size_t *n) { *o = b->csb_der_entitlements_blob; *n = der_n; return 0; }
static int a52q_readonly_root_vnode(vnode_t v, vnode_t r) { return v == r; }
static int a52q_boot_cache_client_allowed(void) { return boot_client; }
static int a52q_xpc_ext_client_allowed(void) { return ext_client; }
static int a52q_xpc_ext_query(const uint8_t *h, size_t n) { (void)h; (void)n; return ext_client; }
static int a52q_boot_cache_files_verified(vnode_t v) { (void)v; return 1; }
static void proc_selfname(char *b, int n) { snprintf(b, (size_t)n, "installd"); }
static void a52q_devlog(const char *f, ...) { (void)f; }
static int a52q_staged_app_index(const uint8_t *hash, size_t bytes);
"""

BODY = r"""
int main(void) {
 struct mount var = {0, {"hfs", "/dev/a52var0"}};
 struct vnode file = {VREG, &var};
 static const CS_GenericBlob x, d;
 unsigned total = sizeof(a52q_root_code_pins) / sizeof(a52q_root_code_pins[0]), ok = 0;
 for (unsigned n = 0; n < total; n++) {
  const struct a52q_root_code_pin *p = &a52q_root_code_pins[n];
  struct cs_blob b = {CS_VALID, {0}, &file, p->xml_bytes ? &x : 0, p->der_bytes ? &d : 0};
  memcpy(b.csb_cdhash, p->cdhash, 20); xml_n = p->xml_bytes; der_n = p->der_bytes;
  int app = a52q_staged_app_index(p->cdhash, 20);
  assert(app == -1 || app == (int)n);
  assert(a52q_verified_catalog_blob(&b) < 0);           /* the root-only rule is unchanged on /var */
  assert(a52q_verified_app_blob(&b) == app);
  boot_client = 0; ext_client = 1; assert(a52q_boot_cache_query(p->cdhash, 20) == (app >= 0));
  ext_client = 0; assert(!a52q_boot_cache_query(p->cdhash, 20));
  if (app < 0) continue;
  ok++; printf("app=%d\n", app);
  for (int i = 0; i < 20; i++) { b.csb_cdhash[i] ^= 1; assert(a52q_verified_app_blob(&b) < 0); b.csb_cdhash[i] ^= 1; }
  b.csb_flags = 0; assert(a52q_verified_app_blob(&b) < 0); b.csb_flags = CS_VALID;
  var.flags = MNT_ROOTFS; assert(a52q_verified_app_blob(&b) < 0); var.flags = 0;
  file.type = 2; assert(a52q_verified_app_blob(&b) < 0); file.type = VREG;
  var.st.f_mntfromname[5] = 'x'; assert(a52q_verified_app_blob(&b) < 0); var.st.f_mntfromname[5] = 'a';
  var.st.f_fstypename[0] = 'x'; assert(a52q_verified_app_blob(&b) < 0); var.st.f_fstypename[0] = 'h';
  ufs = 0; assert(a52q_verified_app_blob(&b) < 0); ufs = 1;
  xml_n++; assert(!p->xml_bytes || a52q_verified_app_blob(&b) < 0); xml_n--;
  b.csb_entitlements_blob = p->xml_bytes ? 0 : &x; assert(a52q_verified_app_blob(&b) < 0);
 }
 assert(a52q_staged_app_index(a52q_root_code_pins[0].cdhash, 19) < 0 && a52q_staged_app_index(0, 20) < 0);
 /* the boot cache loader's own question is answered as before, also when it could ask about apps */
 static const uint8_t boot[20] = {0x58,0xec,0x4f,0x1a,0x22,0x52,0x06,0x8d,0x88,0x4c,0x5d,0x82,0x30,0x13,0xd6,0xcf,0x73,0xf6,0xac,0x27};
 boot_client = 1; ext_client = 1; assert(a52q_boot_cache_query(boot, 20) == 1);
 boot_client = 0; assert(a52q_boot_cache_query(boot, 20) == 0);
 assert(ok == 153);
 return 0;
}
"""


def cut(start, end):
    i = SRC.index(start)
    return SRC[i:SRC.index(end, i)]


class StagedApps(unittest.TestCase):
    def test_only_the_153_app_identities_run_from_the_data_volume(self):
        gcc = shutil.which('gcc')
        if not gcc:
            self.skipTest('no C compiler')
        c = PREFIX + cut('int a52q_boot_cache_query(const uint8_t *hash, size_t bytes);', '\n/* Membership comes from') + \
            cut('static int a52q_catalog_blob_index(', '\nstatic kern_return_t a52q_without_monitor(') + BODY
        with tempfile.TemporaryDirectory() as d:
            src, exe = Path(d) / 'apps.c', Path(d) / 'apps'
            src.write_text(c)
            r = subprocess.run([gcc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-I', str(ROOT / 'xnu/a52q'), str(src), '-o', str(exe)],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            r = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
        rows = re.findall(r'\{\{([0-9a-fx,]+)\},\d+,\d+\}', (ROOT / 'xnu/a52q/a52q_root_code_catalog.h').read_text())
        got = {bytes(int(x, 16) for x in rows[int(n)].split(',')).hex() for n in re.findall(r'app=(\d+)', r.stdout)}
        want = json.loads((ROOT / 'tests/a52q_staged_app_cdhashes.json').read_text())['code']
        self.assertEqual(got, set(want))
        self.assertEqual(len({p.split('/')[4] for p in want.values()}), 32)

    def test_admission_keeps_the_root_rule_first(self):
        m = cut('static kern_return_t a52q_without_monitor(', 'static int a52q_bindfs_task(proc_t proc, const char *name);')
        self.assertLess(m.index('a52q_verified_catalog_blob(blob)'), m.index('a52q_verified_app_blob(blob)'))
        self.assertEqual(SRC.count('a52q_verified_app_blob('), 2)


if __name__ == '__main__':
    unittest.main()

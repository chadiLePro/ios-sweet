"""V89r40: read-only surface locks wait for the GPU; GPU clients really get the raised limit."""
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
A52Q = ROOT / 'xnu/a52q'
sys.path.insert(0, str(A52Q))
import surface_lock

CC = shutil.which('cc') or shutil.which('gcc') or shutil.which('clang')
STAGED = ('#include "a52q_ui_bridge.h"\n' + surface_lock.LOCK +
          '\tIOReturn ret = sweet_surface_seed_out(s, seedOut, false);\n')

LOCK_HOST = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define POOL_SCRATCH 0
#define SCRATCH_V2_TS 0
static struct { volatile uint32_t seq; bool ready, hung; } a52m;
static uint32_t done, waited, asked; static uint64_t limit; static int rc, logs, arg = -1; static const char *who = "PosterBoard";
static uint32_t a52g_pr(uint32_t o) { (void)o; return done; }
static int a52q_v2_wait(uint32_t f, uint64_t ns) { ++waited; asked = f; limit = ns; if (!rc) done = f; return rc; }
static uint64_t mach_absolute_time(void) { static uint64_t t; return t += 1000; }
static void absolutetime_to_nanoseconds(uint64_t a, uint64_t *n) { *n = a; }
static bool PE_parse_boot_argn(const char *n, void *v, int s) { (void)n; (void)s; if (arg >= 0) *(uint32_t *)v = (uint32_t)arg; return arg >= 0; }
void proc_selfname(char *b, int n) { snprintf(b, (size_t)n, "%s", who); }
static void a52g_log(const char *f, ...) { (void)f; ++logs; }
@FN@
#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); return 1; } } while (0)
int main(int c, char **v) {
	(void)v;
	if (c > 1) { arg = 0; a52m.ready = true; a52m.seq = 9; CHECK(!a52q_gpu_read_lock(1, true) && !waited); return 0; }
	a52m.seq = 5; done = 3;
	CHECK(!a52q_gpu_read_lock(1, true) && !waited);                          /* GPU not started */
	a52m.ready = true; a52m.hung = true;
	CHECK(!a52q_gpu_read_lock(1, true) && !waited);                          /* hung: never wait */
	a52m.hung = false;
	CHECK(!a52q_gpu_read_lock(1, false) && !waited);                         /* writing */
	who = "backboardd"; CHECK(!a52q_gpu_read_lock(1, true) && !waited);
	who = "PosterBoard"; CHECK(a52q_gpu_read_lock(1, true) && waited == 1 && asked == 5 && limit == 200000000ull);
	CHECK(!a52q_gpu_read_lock(1, true) && waited == 1);                      /* all done */
	a52m.seq = 2; done = 0xfffffffeu; CHECK(a52q_gpu_read_lock(1, true) && waited == 2);  /* counter wrapped */
	a52m.seq = 3; rc = 60; CHECK(a52q_gpu_read_lock(1, true) && waited == 3);             /* late: still returns */
	for (int i = 0; i < 1000; ++i) (void)a52q_gpu_read_lock(1, true);
	CHECK(logs < 20);
	return 0;
}
'''

LIMIT_HOST = r'''
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef struct proc { int32_t p_memstat_memlimit_active, p_memstat_memlimit_inactive; } *proc_t;
int32_t memorystatus_entitled_max_task_footprint_mb; static int32_t arg = 512; static int reads, logs;
static int PE_parse_boot_argn(const char *n, void *v, int s) { ++reads; if (strcmp(n, "entitled_max_task_pmem") || s != 4 || !arg) return 0; *(int32_t *)v = arg; return 1; }
void memorystatus_act_on_entitled_task_limit(proc_t p) {
	int32_t m = memorystatus_entitled_max_task_footprint_mb; if (!m) return;
	if (p->p_memstat_memlimit_active < m) p->p_memstat_memlimit_active = m;
	if (p->p_memstat_memlimit_inactive < m) p->p_memstat_memlimit_inactive = m; }
static void a52q_devlog(const char *f, ...) { (void)f; ++logs; }
@FN@
int main(int c, char **v) {
	(void)v; struct proc m = {1600, 75}, none = {-1, -1};
	if (c > 1) { arg = c == 2 ? 0 : 99999; a52q_raise_limit(&m, "x", "open"); return !(m.p_memstat_memlimit_inactive == 75 && !logs); }
	a52q_raise_limit(&none, "x", "open");
	if (none.p_memstat_memlimit_active != -1 || logs) return 2;
	a52q_raise_limit(&m, "mediaserverd", "open");
	if (m.p_memstat_memlimit_active != 1600 || m.p_memstat_memlimit_inactive != 512 || logs != 1) return 3;
	a52q_raise_limit(&m, "mediaserverd", "alloc");
	return !(logs == 1 && reads == 1);
}
'''


def function(name, file):
    text = (A52Q / file).read_text(encoding='utf-8')
    start = re.search(r'^(?:bool|void)[ \n]' + name + r'\([^;{]*\)\n\{', text, re.M).start()
    return text[start:text.index('\n}\n', start) + 3]


class ReadLock(unittest.TestCase):
    def host(self, source, *runs):
        with tempfile.TemporaryDirectory() as d:
            c, exe = Path(d) / 't.c', Path(d) / 't'
            c.write_text(source)
            subprocess.run([CC, '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-format', c, '-o', exe], check=True)
            for args in runs:
                r = subprocess.run([exe, *args], capture_output=True, text=True, timeout=20)
                self.assertEqual((r.returncode, r.stdout), (0, ''), args)

    @unittest.skipUnless(CC, 'needs a C compiler')
    def test_waits_only_for_readers_with_gpu_work_pending(self):
        self.host(LOCK_HOST.replace('@FN@', function('a52q_gpu_read_lock', 'a52q_gpu.c')), [], ['off'])

    @unittest.skipUnless(CC, 'needs a C compiler')
    def test_limit_boot_arg_is_read_and_only_raises(self):
        self.host(LIMIT_HOST.replace('@FN@', function('a52q_raise_limit', 'a52q_data_proxy.c')), [], ['none'], ['too', 'big'])

    def test_edit_applies_once_and_refuses_other_code(self):
        out = surface_lock.transform(STAGED)
        self.assertLess(out.index('return kIOReturnNotFound;'), out.index('a52q_gpu_read_lock(s->id, '))
        self.assertLess(out.index('flush_dcache64((addr64_t)'), out.index('sweet_surface_seed_out'))    # before the caller goes on
        for bad in (out, STAGED.replace('trapLock', 'trapUnlock'), STAGED + surface_lock.LOCK):
            with self.assertRaises(ValueError):
                surface_lock.transform(bad)


if __name__ == '__main__':
    unittest.main()
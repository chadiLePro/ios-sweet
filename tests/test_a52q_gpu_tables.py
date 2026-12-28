"""The GPU page tables come back when memory is unmapped: the real C functions against fake memory."""
from pathlib import Path
import shutil, subprocess, tempfile, unittest

SRC = (Path(__file__).parents[1] / 'xnu/a52q/a52q_gpu.c').read_text(encoding='utf-8').replace('\r\n', '\n')


def between(a, b):
    i = SRC.index(a)
    return SRC[i:SRC.index(b, i)]


CODE = between('static volatile uint32_t *\na52m_tva(', 'static bool\na52m_tlb(void)\n{')
HARNESS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define A52M_TCHUNK 0x100000u
#define A52M_TCHUNKS 4u
#define A52M_TABLES (A52M_TCHUNKS * (A52M_TCHUNK >> 12))
#define POOL_GPU_L1 0u
#define __asm__
#define volatile(...) 
#undef volatile
#undef __asm__
typedef uintptr_t vm_offset_t;
static struct { vm_offset_t tpool[A52M_TCHUNKS]; uint64_t tpool_pa[A52M_TCHUNKS]; uint32_t tpool_len, tnext;
  uint16_t tlive[A52M_TABLES], tlink[A52M_TABLES]; uint32_t tfree, tpend, tfrees; bool tfull; } a52m;
static uint32_t mem[A52M_TCHUNKS][A52M_TCHUNK / 4]; static uint64_t l1[512];
static uint64_t a52g_pr64(uint32_t off) { return l1[off / 8]; }
static void a52g_pw64(uint32_t off, uint64_t v) { l1[off / 8] = v; }
#define a52g_log(...) ((void)0)
CODE
/* what the SMMU would read */
static uint64_t walk(uint64_t va) {
  uint64_t e = l1[va >> 30 & 511];
  for (int s = 21; s >= 12; s -= 9) {
    if (!(e & 1)) return 0;
    uint64_t pa = e & 0xfffffff000ull; uint32_t *t = 0;
    for (unsigned c = 0; c < A52M_TCHUNKS; c++) if (pa >= a52m.tpool_pa[c] && pa < a52m.tpool_pa[c] + A52M_TCHUNK) t = mem[c] + (pa - a52m.tpool_pa[c]) / 4;
    assert(t); e = t[(va >> s & 511) * 2] | (uint64_t)t[(va >> s & 511) * 2 + 1] << 32; }
  return e & 1 ? e & 0xfffffff000ull : 0; }
static unsigned freelist(void) { unsigned n = 0; for (uint32_t t = a52m.tfree; t; t = a52m.tlink[t - 1]) assert(++n <= A52M_TABLES); return n; }
int main(void) {
  for (unsigned c = 0; c < A52M_TCHUNKS; c++) { a52m.tpool[c] = (vm_offset_t)mem[c]; a52m.tpool_pa[c] = 0x100000000ull + c * 0x7000000ull; }
  a52m.tpool_len = A52M_TCHUNKS * A52M_TCHUNK;
  uint64_t base = 1ull << 32, two = 2ull << 20;
  /* neighbours in one table: unmapping one leaves the other */
  assert(a52m_map_page(base, 0x5000, false) && a52m_map_page(base + 4096, 0x6000, true));
  a52m_unmap_page(base); assert(!walk(base) && walk(base + 4096) == 0x6000 && !a52m.tpend);
  assert(a52m_map_page(base + 4096, 0x7000, false) && walk(base + 4096) == 0x7000);       /* remap counts once */
  a52m_unmap_page(base + 4096); assert(a52m.tpend && !l1[4]);
  assert(!a52m.tfree);                                       /* not reusable before the flush */
  a52m_reclaim(); assert(freelist() == 2 && !a52m.tpend);
  a52m_unmap_page(base + 4096); a52m_unmap_page(base + 9 * two); assert(!a52m.tpend);    /* twice / never mapped: nothing */
  /* ten times the pool, a window at a time, as apps come and go */
  for (unsigned r = 0; r < 20; r++) { uint64_t w = (uint64_t)(r % 32 + 1) << 32;
    for (unsigned i = 0; i < 500; i++) assert(a52m_map_page(w + i * two, 0x10000 + i * 4096ull, false));
    for (unsigned i = 0; i < 500; i++) assert(walk(w + i * two) == 0x10000 + i * 4096ull && !walk(w + i * two + 4096));
    for (unsigned i = 0; i < 500; i++) a52m_unmap_page(w + i * two);
    a52m_reclaim(); }
  for (unsigned i = 0; i < 512; i++) assert(!l1[i]);
  assert(freelist() == a52m.tnext >> 12 && !a52m.tfull);     /* every table is back */
  /* full: refused, and usable again after the caller's rollback */
  unsigned n = 0; while (a52m_map_page(base + n * two, 0x8000, false)) n++;
  assert(n > 1000 && a52m.tfull); for (unsigned i = 0; i <= n; i++) a52m_unmap_page(base + i * two);
  a52m_reclaim(); for (unsigned i = 0; i < 512; i++) assert(!l1[i]);
  assert(freelist() == A52M_TABLES && a52m_map_page(base, 0x9000, false) && walk(base) == 0x9000);
  /* one chunk only: still works */
  memset(&a52m.tlive, 0, sizeof a52m.tlive); memset(mem, 0, sizeof mem); memset(l1, 0, sizeof l1); a52m.tfree = a52m.tnext = 0; a52m.tpool_len = A52M_TCHUNK;
  for (n = 0; a52m_map_page(base + n * two, 0x8000, false); n++) {} assert(n > 200 && n < 256);
  puts("ok"); return 0; }
'''.replace('#define __asm__\n#define volatile(...) \n#undef volatile\n#undef __asm__\n', '')


class PageTables(unittest.TestCase):
    @unittest.skipUnless(shutil.which('gcc'), 'needs gcc')
    def test_tables_come_back(self):
        code = CODE.replace('__asm__ volatile ("dsb sy" ::: "memory");', '')
        with tempfile.TemporaryDirectory() as d:
            c, exe = Path(d) / 't.c', Path(d) / 't'
            c.write_text(HARNESS.replace('CODE', code, 1))
            subprocess.run(['gcc', '-std=gnu11', '-Wall', '-Werror', '-fsanitize=address,undefined', str(c), '-o', str(exe)], check=True)
            self.assertEqual(subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout, 'ok\n')

    def test_chunks_stay_out_of_the_shared_io_submap(self):
        # io_map.c: IO_MAP_SIZE is 8 MiB for every ml_io_map; a full one panics (trial 9)
        alloc = between('static void\na52m_tpool_alloc(void)\n{', '\n}\n')
        self.assertNotIn('ml_io_map(', alloc)
        self.assertIn('ml_io_map_unmappable((vm_offset_t)a52m.tpool_pa[n], A52M_TCHUNK, VM_WIMG_IO)', alloc)

    def test_flush_before_reuse(self):
        unmap = between('static void\na52k_a52q_v2_unmap(', '\n}\n')
        self.assertIn('if (a52m_tlb()) {\n\t\ta52m_reclaim();', unmap)
        self.assertEqual(SRC.count('a52m_reclaim();'), 1)


if __name__ == '__main__':
    unittest.main()

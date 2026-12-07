"""GPU phase 1: Adreno 618 CX power probe (docs/A52Q-GPU.md)."""
import re
import unittest
from pathlib import Path

A52Q = Path(__file__).resolve().parents[1] / 'xnu' / 'a52q'


def strip(text):
    return re.sub(r'/\*.*?\*/', '', text, flags=re.S)


class GpuProbeTests(unittest.TestCase):
    text = (A52Q / 'a52q_gpu.c').read_text(encoding='utf-8')
    body = strip(text)

    def test_off_unless_boot_arg(self):
        start = self.body[self.body.index('a52q_gpu_probe_start(void)\n{'):]
        self.assertIn('!PE_parse_boot_argn("a52qgpu", &level, sizeof(level)) || level == 0', start)
        self.assertLess(start.index('return 0;'), start.index('kernel_thread_start'))

    def test_atoll_offsets(self):
        for needed in ('#define GCC_GPU_CFG_AHB    0x71004u', '#define GCC_DDRSS_GPU_AXI  0x4452cu',
                       '#define GCC_GPU_MEMNOC_GFX 0x7100cu', '#define GCC_GPU_SNOC_DVM   0x71018u',
                       '#define GPUCC_CX_GDSCR     0x106cu', '#define GPUCC_GX_GDSCR     0x100cu',
                       '#define A52G_GPUCC_PA      0x05090000u', '#define A52G_SMMU_PA       0x05040000u'):
            self.assertIn(needed, self.body)

    def test_phase1_never_powers_gx_or_runs_gpu(self):
        writes = re.findall(r'a52g_wr\(a52g\.(\w+), (\w+)', self.body)
        self.assertTrue(writes)
        for base, reg in writes:
            self.assertIn(base, ('gpucc',), (base, reg))
            self.assertNotEqual(reg, 'GPUCC_GX_GDSCR')
        self.assertNotIn('a52g_wr(a52g.smmu', self.body)  # SMMU scan is read-only
        for forbidden in ('scm', 'zap', 'sqe', 'gmu.bin'):
            self.assertNotIn(forbidden, self.body.lower().replace('gpucc_gmu', '').replace('cx_gmu', ''))

    def test_cx_gdsc_before_gpu_clocks_linux_order(self):
        # V89r3: memnoc_gfx stays CLK_OFF while the CX GDSC is collapsed; Linux
        # (kgsl GMU) enables vddcx first, then gmu/cxo/axi/memnoc clocks.
        cx = self.body[self.body.index('a52g_cx_power(void)\n{'):]
        cx = cx[:cx.index('\n}\n')]
        self.assertLess(cx.index('GPUCC_CX_GDSCR'), cx.index('GPUCC_GMU_RCG'))
        self.assertLess(cx.index('if (!on) {'), cx.index('GPUCC_CX_GMU'))
        self.assertLess(cx.index('GPUCC_CX_GMU'), cx.index('GCC_DDRSS_GPU_AXI'))
        self.assertLess(cx.index('GCC_DDRSS_GPU_AXI'), cx.index('GCC_GPU_MEMNOC_GFX'))
        self.assertNotIn('GCC_GPU_SNOC_DVM', cx)

    def test_steps_logged_and_paused_before_writes(self):
        th = self.body[self.body.index('a52g_thread(void *arg, wait_result_t result)\n{'):]
        for step in ('step 2 next', 'step 3 next', 'step 4 next'):
            i = th.index(step)
            self.assertIn('a52g_sleep(31000);', th[i:i + 120])
        self.assertIn('level 1 stops before GPUCC', th)

    def test_static_functions_declared_before_use(self):
        for name in re.findall(r'^static \w+\n(\w+)\(', self.body, flags=re.M):
            self.assertRegex(self.body[:self.body.index(name + '(')], r'static [\w ]+\*?\s*$', name)

    def test_wired_into_build(self):
        apply = (A52Q / 'apply.py').read_text(encoding='utf-8')
        self.assertIn('#include "a52q_gpu.c"', apply)
        self.assertIn("changes['bsd/dev/a52q_gpu.c']", apply)
        pe = (A52Q / 'A52PlatformExpert.cpp').read_text(encoding='utf-8')
        self.assertIn('extern "C" int a52q_gpu_probe_start(void);', pe)
        self.assertIn('(void)a52q_gpu_probe_start();', pe)

    def test_payload_option(self):
        tool = (Path(__file__).resolve().parents[1] / 'tools' / 'a52q_payload.py').read_text(encoding='utf-8')
        self.assertIn("p.add_argument('--gpu-probe',type=int,default=0,choices=range(0,5)", tool)
        self.assertIn("(f' a52qgpu={a.gpu_probe}' if a.gpu_probe else '')", tool)
        self.assertIn("p.add_argument('--no-ddr-vote',action='store_true'", tool)
        self.assertIn("(' a52qddr=0' if a.no_ddr_vote else '')", tool)


if __name__ == '__main__':
    unittest.main()

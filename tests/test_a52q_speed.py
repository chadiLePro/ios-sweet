"""V88 speed experiment: DDR/LLCC BCM vote, write-combining push, A52PERF counters."""
import re
import unittest
from pathlib import Path

A52Q = Path(__file__).resolve().parents[1] / 'xnu' / 'a52q'


def strip(text):
    return re.sub(r'/\*.*?\*/', '', text, flags=re.S)


class BcmVoteTests(unittest.TestCase):
    text = (A52Q / 'a52q_rpmh_bcm.c').read_text(encoding='utf-8')

    def test_encoding_matches_linux_bcm_tcs_cmd(self):
        body = strip(self.text)
        self.assertIn('#define A52BCM_CMD(x, y) ((1u << 30) | (1u << 29) | (((x) & A52BCM_MASK) << 14) | ((y) & A52BCM_MASK))', body)
        self.assertIn('#define A52BCM_MASK     0x3fffu', body)
        self.assertIn('{"MC0", "SH0", "ACV"}', body)
        self.assertIn('A52BCM_CMD(0, 1u << 3)', body)

    def test_only_bcm_slave_entries_and_quarantine(self):
        body = strip(self.text)
        self.assertIn('slave != A52BCM_SLAVE || (addr >> 16) != A52BCM_SLAVE', body)
        self.assertIn('rh_poisoned = true;', body)
        self.assertIn('if (rh_poisoned) {', body)
        self.assertNotIn('RH_VRM', body)

    def test_static_functions_declared_before_use(self):
        body = strip(self.text)
        for name in re.findall(r'^static int\n(\w+)\(', body, flags=re.M):
            first = body.index(name + '(')
            self.assertTrue(body[:first].rstrip().endswith('static int'), name)

    def test_included_into_rpmh_by_apply(self):
        apply = (A52Q / 'apply.py').read_text(encoding='utf-8')
        self.assertIn('#include "a52q_rpmh_bcm.c"', apply)
        self.assertIn("changes['bsd/dev/a52q_rpmh_bcm.c']", apply)


class StagedExperimentTests(unittest.TestCase):
    def test_platform_expert_stages(self):
        pe = (A52Q / 'A52PlatformExpert.cpp').read_text(encoding='utf-8')
        for needed in ('"a52qddr"', '"a52qfbwc"', 'now == 90 && ddr', 'now == 150 && wc',
                       'sweet_rpmh_bcm_max()', 'a52q_ui_set_fast(1)', 'a52q_ui_perf_report(now, stage)',
                       'kernel_thread_start(a52q_perf_thread'):
            self.assertIn(needed, pe)

    def test_bridge_fast_path(self):
        c = (A52Q / 'a52q_ui_bridge.c').read_text(encoding='utf-8')
        body = strip(c)
        # The Device mapping stays; the WC alias is created only when enabled.
        self.assertEqual(body.count('VM_WIMG_WCOMB'), 1)
        self.assertIn('ml_io_map_unmappable(reg[0],reg[1],VM_WIMG_IO);', body)
        self.assertIn('a52ui_fb_pa=reg[0];a52ui_fb_len=reg[1];', body)
        self.assertIn('push_MBps=%llu\\n"', c)
        h = (A52Q / 'a52q_ui_bridge.h').read_text(encoding='utf-8')
        for fn in ('a52q_ui_push_base', 'a52q_ui_set_fast', 'a52q_ui_perf_compose', 'a52q_ui_perf_push',
                   'a52q_ui_perf_report'):
            self.assertIn(fn + '(', h)

    def test_software_ui_hooks(self):
        s = (A52Q / 'software_ui.py').read_text(encoding='utf-8')
        for needed in ('a52q_ui_perf_compose(a52t0)', 'a52q_ui_perf_push(a52t0, a52rows)',
                       'uintptr_t a52fast = a52q_ui_push_base();',
                       'memcpy((void *)(a52fast + (uint64_t)y * fRowBytes), s, fWidth * 4);',
                       'if (a52fast && changed) __asm__ volatile(\\"dsb sy\\" ::: \\"memory\\");'.replace('\\"', '"')):
            self.assertIn(needed, s)


if __name__ == '__main__':
    unittest.main()

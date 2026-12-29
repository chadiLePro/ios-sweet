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
        for needed in ('"a52qddr"', '"a52qfbwc"', 'ddr == 1 && now >= first', 'wc == 1 && now >= first', 'first = quick ? 5 : 20',
                       'sweet_rpmh_bcm_max()', 'a52q_ui_set_fast(1)', 'a52q_ui_perf_report(now, stage)',
                       'kernel_thread_start(a52q_perf_thread'):
            self.assertIn(needed, pe)

    def test_v89_ddr_vote_retries_only_on_busy(self):
        pe = (A52Q / 'A52PlatformExpert.cpp').read_text(encoding='utf-8')
        body = pe[pe.index('a52q_perf_thread(void *arg __unused'):pe.index('a52q_busy_start(void)\n{')]
        # Only lock/TCS contention (EBUSY=16) is retried; any other error stops for good.
        self.assertIn('err != 16 /* EBUSY */ || ddr_tries >= 20', body)
        self.assertIn('ddr = 0;', body)
        self.assertIn('now <= 3600', body)
        self.assertNotIn('\n", now', body)  # no format string broken across lines


class FastStartTests(unittest.TestCase):
    """V89r37: the GPU starts while bsd_init waits for IORTC; everything only with a52qboot=1."""
    pe = strip((A52Q / 'A52PlatformExpert.cpp').read_text(encoding='utf-8'))
    gpu = strip((A52Q / 'a52q_gpu.c').read_text(encoding='utf-8'))

    def test_switch_and_order(self):
        self.assertIn('PE_parse_boot_argn("a52qboot", &v, sizeof(v)) && v == 1', self.pe)
        done = self.pe[self.pe.index('a52q_boot_gpu_done(int metal)\n{'):]
        done = done[:done.index('\n}')]
        self.assertLess(done.index('if (!a52q_boot_fast()) return;'), done.index('publishResource("IORTC", kOSBooleanTrue)'))
        self.assertIn('if (metal && early)', done)
        th = self.gpu[self.gpu.index('a52g_thread(void *arg, wait_result_t result)\n{'):]
        self.assertLess(th.index('!a52q_boot_ddr_done()'), th.index('a52g.gcc = ml_io_map('))
        self.assertIn('i < 150u', th)                               # never waits for the vote for ever
        self.assertLess(th.index('\nout:\n'), th.index('a52q_boot_gpu_done(a52m.ready);'))
        self.assertIn('a52g.quick ? 0 : 60', th)
        self.assertIn('a52g.quick = a52g.level >= 13 && a52q_boot_fast();', self.gpu)

    def test_restart_is_skipped_only_when_metal_came_first(self):
        body = self.pe[self.pe.index('a52q_perf_thread(void *arg __unused'):self.pe.index('a52q_busy_start(void)\n{')]
        self.assertLess(body.index('__atomic_load_n(&a52boot_early'), body.index('a52q_metal_kick();'))
        self.assertIn('err != 16', body[:body.index('now <= 3600')])  # a real failure is never retried

    def test_payload_option(self):
        tool = (A52Q.parents[1] / 'tools/a52q_payload.py').read_text(encoding='utf-8')
        self.assertIn("(' a52qboot=1 a52qtouchdelay=12' if a.fast_start else '')", tool)
        self.assertIn('if a.fast_start and (a.gpu_probe != 13 or a.no_ddr_vote):', tool)

    def test_measurements_do_not_change_the_frame_path(self):
        ui = strip((A52Q / 'a52q_ui_bridge.c').read_text(encoding='utf-8'))
        swap = ui[ui.index('static void a52meas_swap(uint64_t gap_ns)'):]
        swap = swap[:swap.index('\n}')]
        self.assertLess(swap.index('ml_set_interrupts_enabled(FALSE)'), swap.index('recount_current_task_usage(&u)'))
        self.assertLess(swap.index('recount_current_task_usage(&u)'), swap.index('ml_set_interrupts_enabled(on)'))
        for bad in ('delay(', 'lck_', 'printf', 'a52q_devlog'):
            self.assertNotIn(bad, swap)


class TouchHealthTests(unittest.TestCase):
    text = (A52Q / 'a52q_touch.c').read_text(encoding='utf-8')

    def test_probe_and_reinit(self):
        body = strip(self.text)
        h = body[body.index('a52t_health(unsigned now)\n{'):]
        self.assertIn('if (a52t.active) {', h)
        self.assertLess(h.index('if (a52t.active) {'), h.index('a52t_fts_init()'))
        self.assertIn('a52t.probe_pending && a52t.echoes == a52t.echo_base', h)
        self.assertIn('{0xa0, 0x00, 0x01}', h)
        self.assertIn('ev[0] == 0x43 && ev[1] == 0x01 && ev[2] == 0xa0', body)

    def test_heartbeat_time_based_and_declared(self):
        body = strip(self.text)
        self.assertIn('static unsigned a52t_uptime_s(void);', body)
        self.assertIn('static void a52t_health(unsigned now);', body)
        self.assertLess(body.index('static void a52t_health(unsigned now);'), body.index('a52t_health(now);'))
        self.assertIn('a52t.beats < 240', body)
        self.assertNotIn('beats < 20', body)
        self.assertIn('#define A52T_LOG_BYTES (64u * 1024u)', body)
        self.assertIn('#include <mach/mach_time.h>', self.text)

    def test_fast_polling_with_fallback(self):
        body = strip(self.text)
        self.assertIn('#define A52T_BB_HALF_US  2u', body)
        # delay() is too coarse for bus edges; the pin code spins on the timer.
        line = body[body.index('a52t_bb_line(unsigned pin, bool release)\n{'):]
        line = line[:line.index('\n}')]
        self.assertIn('a52t_spin(a52t.half_us);', line)
        self.assertNotIn('delay(', line)
        # Landing/lifting is reported inside the drain, before the next read.
        poll = body[body.index('a52t_poll(void)\n{'):]
        poll = poll[:poll.index('\n}')]
        self.assertLess(poll.index('mask != a52t.active || now_ns - sent_ns >= A52T_REPORT_NS'), poll.index('more = left != 0;'))
        self.assertEqual(poll.count('a52t_report(mask);'), 2)
        loop = body[body.index('uint64_t last_read = 0;'):]
        self.assertNotIn('a52t_wait(10)', loop[:loop.index('a52t_report(0);\nout:')])
        self.assertIn('t0 - last_read < A52T_FORCE_NS', loop)
        self.assertLess(loop.index('errors == 5 && a52t.half_us < A52T_BB_SLOW_US'), loop.index('errors == 10'))
        # Timing is set before the thread that uses it can start.
        init = body[body.index('a52q_touch_init(void)\n{'):]
        self.assertLess(init.index('a52t.half_us = A52T_BB_HALF_US'), init.index('kernel_thread_start'))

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


class Profile(unittest.TestCase):
    def test_profile_is_bounded_and_only_reads(self):
        src = (A52Q / 'a52q_data_proxy.c').read_text(encoding='utf-8')
        look = src[src.index('static void a52prof_look(void *target)               /*'):src.index('static void a52prof_wait(')]
        self.assertLess(look.index('(void *)current_thread()!=target'), look.index('get_user_regs('))     # no other thread's memory
        self.assertLess(look.index('i>=A52PROF_N'), look.index('a52prof[i].pc='))
        for bad in ('lck_', 'printf', 'kalloc', 'copyin', 'set_saved_state'):       # interrupt context
            self.assertNotIn(bad, look)
        run = src[src.index('static void a52prof_thread('):src.index('static void a52prof_start(void)')]
        self.assertIn('a52v_uptime_s()<at[w]+40', run)
        self.assertIn('k+64<A52PROF_BYTES', run)
        self.assertGreaterEqual(96 * 1024, 2000 * len('ffffffffffffffff ffffffffffffffff 7\n') + 128)
        self.assertEqual(src.count('    a52prof_start();'), 1)


if __name__ == '__main__':
    unittest.main()

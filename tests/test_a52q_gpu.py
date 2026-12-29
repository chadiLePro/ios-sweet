"""GPU phases 1-6: Adreno 618 CX power probe, GMU boot, GX via the GMU, GX registers, zap shader, CP start (docs/A52Q-GPU.md)."""
import hashlib
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

A52Q = Path(__file__).resolve().parents[1] / 'xnu' / 'a52q'
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))


def strip(text):
    return re.sub(r'/\*.*?\*/', '', text, flags=re.S)


class GpuProbeTests(unittest.TestCase):
    text = (A52Q / 'a52q_gpu.c').read_text(encoding='utf-8')
    body = strip(text)
    phase1 = body[:body.index('static uint32_t\na52g_gmu_rd(')]

    def func(self, name):
        f = self.body[self.body.index(name + '(void)\n{') if name + '(void)\n{' in self.body else
                      self.body.index('\n' + name + '(') + 1:]
        return f[:f.index('\n}\n')]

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
        writes = re.findall(r'a52g_wr\(a52g\.(\w+), (\w+)', self.phase1)
        self.assertTrue(writes)
        for base, reg in writes:
            self.assertIn(base, ('gpucc',), (base, reg))
        self.assertNotIn('a52g_wr(a52g.smmu', self.phase1)  # SMMU scan is read-only
        self.assertNotIn('GX_GDSCR,', self.body.replace('#define GPUCC_GX_GDSCR', ''))
        self.assertNotIn('a52g_wr(a52g.gpucc, GPUCC_GX_GDSCR', self.body)
        for forbidden in ('sqe.fw', 'a630_sqe', 'vn_open', 'vnode'):
            self.assertNotIn(forbidden, self.body.lower())
        # Phase 1 itself never talks to TrustZone or the zap shader.
        th = self.body[self.body.index('a52g_thread(void *arg, wait_result_t result)\n{'):]
        for code in (self.func('a52g_cx_power'), th[:th.index('if (a52g.level >= 5)')]):
            self.assertNotIn('a52g_scm(', code)
            self.assertNotIn('a52g_phase5(', code)
        self.assertGxWritesOnlyInPhase6()

    def test_phase2_gated_and_paused(self):
        th = self.body[self.body.index('a52g_thread(void *arg, wait_result_t result)\n{'):]
        self.assertIn('if (a52g.level >= 5) {\n\t\tbool gate = a52g_phase2();', th)
        self.assertIn('a52g.level = level > 13 ? 13 : level;', self.body)
        p2 = self.func('a52g_phase2')
        order = [p2.index(s) for s in ('a52g_gmu_firmware()', 'a52g_gmu_memory()', 'a52g_smmu_gmu_bank()',
                                       'a52g_rpmh_ucode()', 'a52g_gmu_start(fw)', 'a52g_hfi()')]
        self.assertEqual(order, sorted(order))
        for step in ('step 5 next', 'step 6 next', 'step 7 next', 'step 8 next'):
            i = p2.index(step)
            self.assertIn('a52g_sleep(31000);', p2[i:i + 140])
        # SMMU writes only in the GMU bank and (phase 6) GPU bank setup; firmware only from the ADT.
        smmu_writes = [m.start() for m in re.finditer(r'a52g_wr\(a52g\.smmu', self.body)]
        banks = [(self.body.index(f + '(void)\n{'), len(self.func(f))) for f in ('a52g_smmu_gmu_bank', 'a52g_smmu_gpu_bank',
                                                                                   'a52g_phase9', 'a52m_tlb', 'a52g_recover')]
        i = self.body.index('a52m_bad_address(uint32_t fsr)\n{')     # V89r30: clears the sticky fault status
        banks.append((i, self.body.index('\n}\n', i) - i))
        self.assertTrue(smmu_writes)
        self.assertTrue(all(any(b < i < b + n for b, n in banks) for i in smmu_writes))
        # Phase 9 only invalidates the GPU bank TLB after adding the present mappings.
        p9 = self.func('a52g_phase9')
        self.assertEqual(re.findall(r'a52g_wr\(a52g\.smmu, c \+ (CB_\w+)', p9), ['CB_TLBIALL', 'CB_TLBSYNC'])
        self.assertEqual(p9.count('a52g_wr(a52g.smmu'), 2)
        self.assertIn('SecureDTLookupEntry(NULL, "/a52q-gpu-fw", &node)', self.body)

    def test_phase2_a618_values(self):
        for needed in ('{ 0x15df, 2 }', '{ 0x157e, 0x30090 }', '{ 0x1140, 0x80000001u }',
                       '#define GMU_CHIPID              0x06018000u', '#define GMU_FENCE_RANGE_MASK    0x80a008a0u',
                       '#define GMU_ITCM_START          0x1b400u', '#define GMU_BOOTED              0xbabeface',
                       '4u | (10u << 8), 5u | (40u << 8)', '#define GMU_SID         5u',
                       'a52g_gmu_wr(GMU_CM3_BOOT_CONFIG, 2u);', '#define GVA_HFI         0x60100000u'):
            self.assertIn(needed, self.body)
        start = self.func('a52g_gmu_start')
        self.assertLess(start.index('GMU_ITCM_START + i'), start.index('GMU_CM3_SYSRESET, 0)'))
        self.assertLess(start.index('GMU_HFI_QTBL_ADDR'), start.index('GMU_CM3_SYSRESET, 0)'))
        self.assertIn('ios-flame', self.text)
        self.assertIn('MIT', self.text)

    def test_phase3_gated_order_and_paused(self):
        th = self.body[self.body.index('a52g_thread(void *arg, wait_result_t result)\n{'):]
        self.assertIn('if (gate && a52g.level >= 6) {\n\t\t\tbool gx = a52g_phase3();', th)
        p2 = self.func('a52g_phase2')
        # cmd-db is read before any GMU write; rail vote between CM3 boot and HFI (kgsl hfi-use-reg).
        self.assertLess(p2.index('a52g.level >= 6 && !a52g_votes()'), p2.index('a52g_gmu_memory()'))
        self.assertLess(p2.index('a52g_gmu_start(fw)'), p2.index('a52g_gfx_rail_on()'))
        self.assertLess(p2.index('a52g_gfx_rail_on()'), p2.index('a52g_hfi()'))
        p3 = self.func('a52g_phase3')
        order = [p3.index(s) for s in ('a52g_hfi_tables()', 'a52g_oob(OOB_GPU', 'GMU_DCVS_PERF_SETTING',
                                       'a52g_oob(OOB_DCVS', 'a52g_oob_clear(OOB_GPU)')]
        self.assertEqual(order, sorted(order))
        for text, step in ((p2, 'step 7b next'), (p3, 'step 9 next'), (p3, 'step 10 next'), (p3, 'step 11 next')):
            i = text.index(step)
            self.assertIn('a52g_sleep(31000);', text[i:i + 160], step)
        votes = self.func('a52g_votes')
        self.assertIn('__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)', votes)
        self.assertIn('__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE)', votes)
        self.assertNotIn('rh_write', self.body)  # cmd-db and RSC are only read

    def test_phase3_kgsl_values(self):
        for needed in ('#define GMU_BOOT_SLUMBER_OPTION 0x1cbf8u', '#define GMU_GX_VOTE_IDX         0x1cbf9u',
                       '#define GMU_MX_VOTE_IDX         0x1cbfau', '#define GMU_DCVS_PERF_SETTING   0x1cbfdu',
                       '#define GMU_SPTPRAC_PWR_CLK_STATUS 0x1f8d0u', '#define GX_OFF_BITS             0xc0u',
                       '#define OOB_BOOT_SLUMBER        6u', '#define OOB_DCVS                7u',
                       '{ 0, 48, 64, 128, 192, 256, 320, 384, 384 }',
                       '{ 0, 180000, 267000, 355000, 430000, 565000, 650000, 750000, 750000 }',
                       'a52g_hfi_send(4u, msg, 43u, &val)', 'a52g_hfi_send(3u, msg, 160u, &val)',
                       'a52g_hfi_send(5u, msg, 1u, &val)', 'msg[18] = 0x60000001u;',
                       '((uint32_t)pri[k] << 16) | (j << 8) | k', '(A52G_DEFAULT_PERF & 0xffu) | (3u << 28)'):
            self.assertIn(needed, self.body)
        oob = self.func('a52g_oob')
        self.assertIn('1u << (req + 16u)', oob)
        self.assertIn('1u << (req + 24u)', oob)
        for name in ('"gfx.lvl"', '"cx.lvl"', '"mx.lvl"', '"CN0"', '"MC0"', '"SH0"', '"ACV"'):
            self.assertIn(name, self.func('a52g_votes'))

    def test_phase4_read_only_under_oob_gpu(self):
        p3 = self.func('a52g_phase3')
        # GX registers are read only while OOB_GPU is held and GX was just confirmed on.
        self.assertIn('if (a52g.level >= 7) {\n\t\t\tbool regs = gx_dcvs && a52g_phase4();', p3)
        self.assertLess(p3.index('a52g_oob(OOB_GPU'), p3.index('a52g_phase4()'))
        self.assertLess(p3.index('a52g_phase4()'), p3.index('a52g_oob_clear(OOB_GPU)'))
        p4 = self.func('a52g_phase4')
        i = p4.index('step 12 next')
        self.assertIn('a52g_sleep(31000);', p4[i:i + 140])
        self.assertLess(p4.index('a52g_gx_state("before-gx-read")'), p4.index('ml_io_map(A52G_GPU_PA'))
        for needed in ('#define A52G_GPU_PA                 0x05000000u', '#define A52G_GPU_LEN                0x40000u',
                       '#define A6XX_CP_ALWAYS_ON_COUNTER_LO 0x00980u', '#define A6XX_RBBM_STATUS            0x00210u',
                       '#define A6XX_RBBM_SECVID_TRUST_CNTL 0x0f400u'):
            self.assertIn(needed, self.body)
        self.assertGxWritesOnlyInPhase6()
        self.assertNotIn('*(volatile uint32_t *)(a52g.gpu', self.body)
        self.assertNotIn('a52g_gpu_wr(', p4)

    def test_phase5_zap_via_pas_only(self):
        p3 = self.func('a52g_phase3')
        self.assertIn('if (regs && a52g.level >= 8) {\n\t\t\t\tbool zap = a52g_phase5();', p3)
        self.assertLess(p3.index('a52g_phase5()'), p3.index('a52g_oob_clear(OOB_GPU)'))
        # One SMC site, PIL service only, PAS id 13 only.
        self.assertEqual(self.body.count('"smc #0"'), 1)
        self.assertIn('"smc #0"', self.func('a52g_smc'))
        self.assertEqual(len(re.findall(r'a52g_smc\(x\);', self.body)), 1)
        self.assertIn('a52g_smc(x);', self.func('a52g_scm_fn'))
        self.assertIn('uint64_t a0 = fn, a6 = 0;', self.func('a52g_scm_fn'))
        self.assertIn('return a52g_scm_fn(SCM_SIP_STD(SCM_SVC_PIL, cmd),', self.func('a52g_scm'))
        # Raw calls: the PIL wrapper, or INFO is_call_available queries (phase 5b controls).
        raw = re.findall(r'a52g_scm_fn\((SCM_SIP_STD\([^)]*\))', self.body)
        self.assertEqual(set(raw), {'SCM_SIP_STD(SCM_SVC_PIL, cmd)', 'SCM_SIP_STD(SCM_SVC_INFO, SCM_INFO_IS_CALL_AVAIL)'})
        self.assertIn('#define SCM_SVC_INFO            6u', self.body)
        self.assertIn('#define SCM_INFO_IS_CALL_AVAIL  1u', self.body)
        self.assertIn('#define SCM_FNID(svc, cmd)      (0x02000000ull | ((uint64_t)(svc) << 8) | (cmd))', self.body)
        calls = re.findall(r'a52g_scm\((\w+), [^,]+, ([\w\[\]]+)', self.body)
        self.assertEqual(sorted({c for c, _ in calls}), ['PAS_AUTH_AND_RESET', 'PAS_INIT_IMAGE', 'PAS_IS_SUPPORTED',
                                                         'PAS_MEM_SETUP', 'PAS_SHUTDOWN'])
        # Only the query (is_supported) takes another PAS id; every state-changing call is PAS 13.
        self.assertTrue(all(pas == 'PAS_GPU' for c, pas in calls if c != 'PAS_IS_SUPPORTED'), calls)
        self.assertEqual({pas for c, pas in calls if c == 'PAS_IS_SUPPORTED'}, {'PAS_GPU', 'pas[i]'})
        ctl = self.func('a52g_scm_controls')
        self.assertIn('{ 1u, 4u, 9u, 18u, PAS_GPU }', ctl)
        for state_changing in ('PAS_INIT_IMAGE, 2u', 'PAS_MEM_SETUP, 3u', 'PAS_AUTH_AND_RESET, 1u', 'PAS_SHUTDOWN, 1u'):
            self.assertNotIn(state_changing, ctl)
        for needed in ('#define PAS_GPU                 13u', '#define ZAP_REGION_PA           0x93b15000u',
                       '#define SCM_SVC_PIL             2u', '#define POOL_ZAP_META   0x14000u',
                       '#define POOL_LEN        0x3d000u', 'a52g_scm(PAS_INIT_IMAGE, 2u | (2u << 6), PAS_GPU'):
            self.assertIn(needed, self.body)
        p5 = self.func('a52g_phase5')
        i = p5.index('step 13 next')
        self.assertIn('a52g_sleep(31000);', p5[i:i + 160])
        # 5b: is_supported(13) is logged but no longer gates init_image (Linux zap_shader_load_mdt).
        self.assertNotIn('res != 1u) {', p5)
        order = [p5.index(s) for s in ('a52g_zap_firmware(', 'a52g_scm_controls();', 'PAS_IS_SUPPORTED', 'PAS_INIT_IMAGE', 'PAS_MEM_SETUP',
                                       'ml_io_map(ZAP_REGION_PA', 'PAS_AUTH_AND_RESET', 'PAS_SHUTDOWN')]
        self.assertEqual(order, sorted(order))
        # The zap region is outside XNU RAM (0x106000000..) and is the only new write target.
        self.assertEqual(self.body.count('ml_io_map(ZAP_REGION_PA'), 1)

    def assertGxWritesOnlyInPhase6(self):
        # GX registers are written only through a52g_gpu_wr: phase 6 setup, the logged ring and the quiet
        # present ring (CP_RB_WPTR only).
        self.assertEqual(self.body.count('a52g_wr(a52g.gpu,'), 1)
        self.assertIn('a52g_wr(a52g.gpu, dw * 4u, val);', self.func('a52g_gpu_wr'))
        allowed = [(self.body.index('\n' + f + '(') + 1, len(self.func(f))) for f in ('a52g_phase6', 'a52g_ring', 'a52g_ring_put', 'a52g_recover')]
        calls = [m.start() for m in re.finditer(r'a52g_gpu_wr\((?!uint32_t)', self.body)]
        self.assertTrue(calls)
        self.assertTrue(all(any(b < i < b + n for b, n in allowed) for i in calls))

    def test_phase6_cp_start_gated_kgsl_order(self):
        p3 = self.func('a52g_phase3')
        self.assertIn('if (zap && a52g.level >= 9) {\n\t\t\t\t\tbool cp = a52g_phase6();', p3)
        self.assertLess(p3.index('a52g_phase5()'), p3.index('a52g_phase6()'))
        self.assertLess(p3.index('a52g_phase6()'), p3.index('a52g_oob_clear(OOB_GPU)'))
        p6 = self.func('a52g_phase6')
        for step in ('step 14 next', 'step 15 next', 'step 16 next'):
            i = p6.index(step)
            self.assertIn('a52g_sleep(31000);', p6[i:i + 160], step)
        # kgsl a6xx_rb_start order: rptr addr, rb cntl, rb base, sqe base, SQE start, ME_INIT, then unsecure.
        order = [p6.index(s) for s in ('a52g_sqe_firmware(', 'a52g_gpu_tables()', 'a52g_smmu_gpu_bank()', 'hw_init[i][0]',
                                       'A6XX_CP_RB_RPTR_ADDR_LO,', 'A6XX_CP_RB_CNTL, A52G_RB_CNTL', 'A6XX_CP_RB_BASE, GVA_GPU',
                                       'A6XX_CP_SQE_INSTR_BASE_LO, GVA_GPU', 'A6XX_CP_SQE_CNTL, 1u', 'A52G_CP_ME_INIT',
                                       'A52G_CP_SET_SECURE_MODE')]
        self.assertEqual(order, sorted(order))
        self.assertIn('{ a52g_pkt7(A52G_CP_ME_INIT, 8u), 0x2fu, 3u, 0x20000000u, 0, 0, 0, 0, 0 }', p6)
        self.assertIn('{ a52g_pkt7(A52G_CP_SET_SECURE_MODE, 1u), 0 }', p6)
        self.assertIn('return off && trust == 0;', p6)
        # Secure mode is left only through the CP packet, never by writing TRUST_CNTL.
        self.assertNotIn('a52g_gpu_wr(A6XX_RBBM_SECVID_TRUST_CNTL', self.body)
        self.assertNotIn('0xf400u', p6)
        for needed in ('{ 0x08c2u, 0x010000c0u }, { 0x08c1u, 0x8040362cu }, { 0x08c3u, 128u }',
                       '{ 0x9e00u, 0x300u << 11 }', '{ 0x0010u, 3u }', '{ 0x0e0du, 0x17ffffu }',
                       '{ 0x8e08u, 1u << 1 }, { 0xb604u, 1u << 1 }, { 0xae02u, 1u << 1 }, { 0x0e01u, 1u << 21 }',
                       '{ 0x001fu, (1u << 30) | 0xcfffffu }', '#define A52G_RB_CNTL                0x209u',
                       '#define GPU_SID                     0u', '#define A52G_CP_ME_INIT             0x48u',
                       '#define A52G_CP_SET_SECURE_MODE     0x66u', '#define POOL_LEN        0x3d000u',
                       '#define GVA_GPU                     0x40000000u'):
            self.assertIn(needed, self.body)
        # The GPU stream maps only ring, scratch and SQE (never the page tables or GMU memory).
        self.assertIn('a52g_map(POOL_GPU_L3, GVA_GPU + POOL_RING, pa + POOL_RING, POOL_GPU_END - POOL_RING, false);',
                      self.func('a52g_gpu_tables'))
        self.assertLess(self.body.index('#define POOL_GPU_L3'), self.body.index('#define POOL_RING'))
        # The SQE image is copied minus its first dword and read back.
        self.assertIn('a52g_pw(POOL_SQE + i - 4u, a52g_le32(sqe + i));', p6)
        self.assertIn('"sqe", &prop, &size', self.func('a52g_sqe_firmware'))

    def test_phase6b_smr_probe(self):
        bank = self.func('a52g_smmu_gpu_bank')
        self.assertIn('static const uint32_t masks[] = { 0, 0x401u, GPU_SID_MASK };', bank)
        self.assertIn('uint32_t want = (1u << 31) | (masks[m] << 16) | GPU_SID;', bank)
        self.assertIn('tried < 2u', bank)
        # A refused SMR is cleared; the GMU SMR is never a candidate (only invalid SMRs are tried).
        self.assertIn('a52g_wr(a52g.smmu, SMMU_SMR(i), 0);', bank)
        self.assertIn('if (a52g_rd(a52g.smmu, SMMU_SMR(i)) >> 31) {\n\t\t\tcontinue;', bank)
        # No GX write unless a stream-match value stuck.
        self.assertLess(bank.index('if (!stuck) {'), bank.index('return (a52g_rd(a52g.smmu, SMMU_SMR'))
        p6 = self.func('a52g_phase6')
        self.assertLess(p6.index('a52g_smmu_gpu_bank()'), p6.index('hw_init[i][0]'))

    def test_phase7_fence_gated_after_phase6(self):
        p3 = self.func('a52g_phase3')
        self.assertIn('if (cp && a52g.level >= 10) {\n\t\t\t\t\t\tbool fence = a52g_phase7();', p3)
        self.assertLess(p3.index('a52g_phase6()'), p3.index('a52g_phase7()'))
        self.assertLess(p3.index('a52g_phase7()'), p3.index('a52g_oob_clear(OOB_GPU)'))
        p7 = self.func('a52g_phase7')
        for step in ('step 17 next', 'step 18 next'):
            i = p7.index(step)
            self.assertIn('a52g_sleep(31000);', p7[i:i + 200], step)
        # Only ring packets: no GX register write of its own.
        self.assertNotIn('a52g_gpu_wr(', p7)
        self.assertIn('{ a52g_pkt7(A52G_CP_MEM_WRITE, 3u), mem, 0, A52G_FENCE_MARK, a52g_pkt7(A52G_CP_WAIT_MEM_WRITES, 0) }', p7)
        self.assertIn('{ a52g_pkt7(A52G_CP_EVENT_WRITE, 4u), A52G_CACHE_FLUSH_TS, ts, 0, 1u }', p7)
        for needed in ('#define A52G_CP_MEM_WRITE           0x3du', '#define A52G_CP_WAIT_MEM_WRITES     0x12u',
                       '#define A52G_CP_EVENT_WRITE         0x46u', '#define A52G_CACHE_FLUSH_TS         4u'):
            self.assertIn(needed, self.body)
        # Targets stay inside the GPU-mapped scratch page, past the RPTR shadow.
        self.assertIn('#define SCRATCH_MEM                 0x100u', self.body)
        self.assertIn('#define SCRATCH_TS                  0x110u', self.body)
        # Poisoned first, so a stale zero cannot pass; gate needs both values and no fault bits.
        self.assertLess(p7.index('A52G_POISON'), p7.index('a52g_ring(wr'))
        self.assertIn('return ts_seen && clean;', p7)
        self.assertLess(p7.index('if (!seen) {'), p7.index('step 18 next'))

    def test_phase8_blit_gated_after_phase7(self):
        p3 = self.func('a52g_phase3')
        self.assertIn('if (fence && a52g.level >= 11) {\n\t\t\t\t\t\t\tbool blit = a52g_phase8();', p3)
        self.assertLess(p3.index('a52g_phase7()'), p3.index('a52g_phase8()'))
        self.assertLess(p3.index('a52g_phase8()'), p3.index('a52g_oob_clear(OOB_GPU)'))
        p8, job = self.func('a52g_phase8'), self.func('a52g_blit_job')
        for step in ('step 19 next', 'step 20 next'):
            i = p8.index(step)
            self.assertIn('a52g_sleep(31000);', p8[i:i + 260], step)
        # Ring packets only; no direct GX register write.
        self.assertNotIn('a52g_gpu_wr(', p8 + job)
        # Mesa 24.0.0 register offsets and A618 values.
        for needed in ('#define A52G_CP_BLIT                0x2cu', '#define A52G_BLIT_OP_SCALE          3u',
                       '#define A6XX_RB_2D_BLIT_CNTL        0x8c00u', '#define A6XX_GRAS_2D_BLIT_CNTL      0x8400u',
                       '#define A6XX_RB_2D_DST_INFO         0x8c17u', '#define A6XX_RB_2D_SRC_SOLID_C0     0x8c2cu',
                       '#define A6XX_GRAS_2D_DST_TL         0x8405u', '#define A6XX_SP_2D_DST_FORMAT       0xacc0u',
                       '#define A6XX_SP_PS_2D_SRC_INFO      0xb4c0u', '#define A6XX_RB_CCU_CNTL            0x8e07u',
                       '#define A6XX_RB_DBG_ECO_CNTL        0x8e04u', '#define A52G_RB_DBG_ECO_CNTL_BLIT   0x04100000u',
                       '#define A52G_FMT6_8888_UNORM        0x30u', '#define A52G_R2D_UNORM8             0x10u',
                       '#define A52G_EV_PC_CCU_FLUSH_COLOR  29u', '#define A52G_EV_LABEL               63u'):
            self.assertIn(needed, self.body)
        # Mesa order inside a job: CCU flush, bypass CCU, setup, ..., magic, CP_BLIT, restore, fences.
        order = [job.index(x) for x in ('A52G_EV_PC_CCU_FLUSH_COLOR;', 'A6XX_RB_CCU_CNTL, 1u', 'A6XX_RB_2D_BLIT_CNTL, 1u',
                                        'A6XX_SP_PS_2D_SRC_INFO, 5u', 'A6XX_RB_2D_DST_INFO, 4u', 'A6XX_GRAS_2D_DST_TL, 2u',
                                        'A52G_EV_LABEL;', 'A52G_RB_DBG_ECO_CNTL_BLIT;', 'A52G_BLIT_OP_SCALE;',
                                        'A52G_CACHE_FLUSH_TS;')]
        self.assertEqual(order, sorted(order))
        # Blit buffers sit after the SQE, inside the GPU-mapped range; CPU poisons before the GPU writes.
        self.assertIn('#define POOL_BLIT_A     0x23000u', self.body)
        self.assertIn('#define POOL_BLIT_B     0x27000u', self.body)
        self.assertLess(p8.index('A52G_POISON'), p8.index('a52g_blit_job(true'))
        self.assertIn('return copied && !bad && clean;', p8)
        self.assertLess(p8.index('if (!filled || bad) {'), p8.index('step 20 next'))

    def test_phase9_present_gated_and_safe(self):
        p3 = self.func('a52g_phase3')
        self.assertIn('if (blit && a52g.level >= 12) {\n\t\t\t\t\t\t\t\tbool present = a52g_phase9();', p3)
        self.assertLess(p3.index('a52g_phase8()'), p3.index('a52g_phase9()'))
        # GX stays on (OOB_GPU held) only while presenting.
        self.assertIn('if (a52p.state == 1 || a52m.ready) {', p3)
        self.assertLess(p3.index('if (a52p.state == 1 || a52m.ready) {'), p3.index('a52g_oob_clear(OOB_GPU);\n\t\t\ta52g_sleep(2000);'))
        p9 = self.func('a52g_phase9')
        for step in ('step 21 next', 'step 22 next'):
            i = p9.index(step)
            self.assertIn('a52g_sleep(31000);', p9[i:i + 260], step)
        # The copy test checks the tail and that nothing past the range was written.
        self.assertIn('0x4000u - 0x200u', p9)
        self.assertIn(': v != A52G_POISON', p9)
        self.assertLess(p9.index('if (!done || bad) {'), p9.index('step 22 next'))
        # Only the registered shadow of exactly the panel size, and only the known panel buffer.
        self.assertIn('fb != A52Q_UI_PHYS', p9)
        self.assertIn('!= a52p.bytes', p9)
        self.assertLess(p9.index('CB_TLBIALL'), p9.index('__atomic_store_n(&a52p.state, 1'))
        # Page tables for the present stay outside the GPU-mapped range.
        self.assertIn('#define POOL_GPU_END    0x2b000u', self.body)
        self.assertIn('#define POOL_PRESENT_L3 0x2b000u', self.body)
        self.assertNotIn('a52g_gpu_wr(', p9)
        # The present path: clean the CPU cache, quiet submit, bounded fence wait, fault check,
        # readback of the first 3 frames, and switch-off on any failure.
        pr = self.body[self.body.index('\na52k_a52q_gpu_present(const void *shadow, uint64_t bytes)'):]
        pr = pr[:pr.index('\n}\n')]
        order = [pr.index(x) for x in ('flush_dcache64(', 'a52g_ring_put(', 'us < limit', 'CB_FSR', 'a52p.checked < 3u')]
        self.assertEqual(order, sorted(order))
        for why in ('"fence timeout"', '"gpu smmu fault"', '"readback"', '"ring"', '"shadow changed"'):
            self.assertIn(why, pr)
        self.assertIn('limit = a52m.ready ? 500000u : 100000u', pr)
        self.assertLess(pr.index('lck_mtx_lock(a52m.lock);'), pr.index('a52g_ring_put('))
        self.assertLess(pr.index('a52g_ring_put('), pr.index('lck_mtx_unlock(a52m.lock);'))
        q = self.func('a52g_ring_put')
        self.assertIn('a52g_pkt7(A52G_CP_NOP, A52G_RING_DW - w - 1u)', q)
        self.assertIn('wrap ? r == w : (r <= w || w + n < r)', q)
        self.assertEqual(q.count('a52g_gpu_wr('), 1)
        self.assertIn('a52g_gpu_wr(A6XX_CP_RB_WPTR, a52g.wptr);', q)
        cb = self.func('a52g_copy_bytes')
        self.assertIn('rows = bytes / A52G_COPY_PITCH, tail = (bytes % A52G_COPY_PITCH) / 4u', cb)
        self.assertIn('#define A52G_COPY_PITCH             4096u', self.body)

    def test_level12_fast_pacing_only_for_proven_phases(self):
        self.assertIn('#define A52G_STEP_MS      31000u', self.body)
        self.assertIn('#define A52G_FAST_STEP_MS 2000u', self.body)
        self.assertIn('ms = a52g_pause(ms, a52g.fast, a52g.quick);', self.func('a52g_sleep'))
        self.assertIn('a52g.fast = a52g.level >= 12;', self.body)
        p9 = self.func('a52g_phase9')
        self.assertLess(p9.index('a52g.fast = false;'), p9.index('step 21 next'))

    def test_copy_invalidates_uche_first(self):
        # V89r15: the step 21 copy read the phase 8 fill from stale UCHE lines.
        cb = self.func('a52g_copy_bytes')
        self.assertIn('#define A52G_EV_CACHE_INVALIDATE    49u', self.body)
        self.assertLess(cb.index('A52G_EV_CACHE_INVALIDATE'), cb.index('a52g_r2d_copy('))

    def test_phase10_native_adreno_core(self):
        p3 = self.func('a52g_phase3')
        self.assertIn('if (blit && a52g.level >= 13) {\n\t\t\t\t\t\t\t\tbool v2 = a52g_phase10();', p3)
        self.assertIn('if (a52p.state == 1 || a52m.ready) {', p3)
        bank = self.func('a52g_smmu_gpu_bank')
        self.assertIn('(a52g.level >= 13 ? 25u : 32u)', bank)
        mp = self.func('a52m_map_page')
        self.assertIn('iova < (1ull << 32) || (iova >> 39)', mp)
        self.assertIn('((ro ? 3u : 1u) << 6)', mp)
        sub = self.func('a52k_a52q_v2_submit')
        self.assertIn('a52g_pkt7(A52G_CP_INDIRECT_BUFFER, 3u)', sub)
        self.assertIn('#define A52G_CP_INDIRECT_BUFFER     0x3fu', self.body)
        order = [sub.rindex(x) for x in ('lck_mtx_lock(a52m.lock);', 'A52G_CACHE_FLUSH_TS', 'a52g_ring_put(q, k)',
                                          'lck_mtx_unlock(a52m.lock);')]
        self.assertEqual(order, sorted(order))
        w = self.func('a52q_v2_wait')
        self.assertIn('(int32_t)(a52g_pr(POOL_SCRATCH + SCRATCH_V2_TS) - fence) >= 0', w)
        self.assertIn('a52m_hang(fence);', w)
        p10 = self.func('a52g_phase10')
        i = p10.index('step 23 next')
        self.assertIn('a52g_sleep(31000);', p10[i:i + 200])
        # V89r16: no contiguous allocation late in phase 10; the pool comes from GMU memory setup.
        self.assertNotIn('kmem_alloc_contig(', p10)
        mem = self.body[self.body.index('a52g_gmu_memory(void)\n{'):]
        self.assertLess(mem.index('a52m_tpool_alloc();'), mem.index('\n}\n'))
        order = [p10.index(x) for x in ('a52g_gx_state("before-v2")', 'a52q_v2_window(', 'a52q_v2_map(', 'a52q_v2_submit(',
                                         'a52q_v2_wait(', 'a52q_v2_unmap(', 'a52q_accel_start()')]
        self.assertEqual(order, sorted(order))
        self.assertLess(p10.index('if (!gate) {'), p10.index('a52q_accel_start()'))
        start = self.body[self.body.index('a52q_gpu_probe_start(void)\n{'):]
        self.assertLess(start.index('lck_mtx_alloc_init('), start.index('kernel_thread_start'))

    def test_metal_plugin_pins_are_exact_and_root_only(self):
        amfi = strip((A52Q / 'a52q_amfi.c').read_text(encoding='utf-8'))
        i = amfi.index('metal_pins[3][CS_CDHASH_LEN]')
        block = amfi[i:amfi.index('int root_code_index = a52q_verified_catalog_blob(blob);', i)]
        pins = [bytes(int(x, 16) for x in re.findall(r'0x([0-9a-f]{2})', row))
                for row in re.findall(r'\{([^{}]*)\}', block[:block.index('};')])]
        self.assertEqual([p.hex() for p in pins], ['5a7747e776f96326b4c837986f4c08d161a10be9',
                                                   'e17590bf6469a8217cf227ee629fceb032011586',
                                                   '056902708c2ecb6a264cbc0a29a16b4d9974c40e'])
        self.assertIn('i < 3; i++', block)
        for need in ('(blob->csb_flags & CS_VALID)', '!blob->csb_entitlements &&',
                     '!blob->csb_entitlements_blob && !blob->csb_der_entitlements_blob',
                     'a52q_readonly_root_vnode(blob->csb_vnode, rootvnode)'):
            self.assertIn(need, block)

    def test_phase10_accelerator_wired(self):
        acc = (A52Q / 'A52Accelerator.cpp').read_text(encoding='utf-8')
        for s in ('setProperty("MetalPluginName", "SweetMetal2");', 'setProperty("MetalPluginClassName", "SweetMTL2Device");',
                  'PE_parse_boot_argn("sweetmtl", &which, sizeof(which));', '#define A52V2_CHIP_ID           0x06010800u',
                  '#define A52V2_GMEM_BYTES        0x80000u', 'rp->input_bits = 39;', '#include "A52GPUABI.h"'):
            self.assertIn(s, acc)
        self.assertNotIn('sweet_gpu_', acc)
        pe = (A52Q / 'A52PlatformExpert.cpp').read_text(encoding='utf-8')
        self.assertTrue(pe.rstrip().endswith('#include "A52Accelerator.cpp"'))
        apply = (A52Q / 'apply.py').read_text(encoding='utf-8')
        self.assertIn("changes['iokit/Kernel/arm/A52Accelerator.cpp']", apply)
        self.assertIn("changes['iokit/Kernel/arm/A52GPUABI.h']=(HERE.parents[1]/'userland'/'metal2'/'turnip'/'NativeAdrenoABI.h')", apply)
        for name in ('a52q_v2_ready', 'a52q_v2_window', 'a52q_v2_map', 'a52q_v2_submit', 'a52q_v2_wait', 'a52q_v2_timestamp'):
            self.assertIn(name + '(', self.body)
            self.assertIn(name + '(', acc)

    def test_phase9_push_hook(self):
        ui = (A52Q / 'software_ui.py').read_text(encoding='utf-8')
        self.assertIn('int a52gpu = a52q_gpu_present(fShadow, (uint64_t)fRowBytes * fHeight);', ui)
        self.assertIn('if (a52gpu < 0) bzero(fPrev, (size_t)fRowBytes * fHeight);', ui)
        self.assertIn('(void)a52q_gpu_present_register(fShadow, sbytes);', ui)
        # GPU present is tried before the CPU row loop, with the shadow lock held.
        i = ui.index('int a52gpu = a52q_gpu_present(')
        self.assertLess(ui.index("IOLockLock(fShadowLock);\\n\\tuint64_t a52t0"), i)
        h = (A52Q / 'a52q_ui_bridge.h').read_text(encoding='utf-8')
        self.assertIn('int a52q_gpu_present(const void *, uint64_t);', h)
        self.assertIn('int a52q_gpu_present_register(const void *, uint64_t);', h)

    def test_pkt4_matches_kgsl(self):
        def par(v):
            x = 0
            for s in range(0, 32, 4):
                x ^= v >> s
            return (0x9669 >> (x & 0xf)) & 1
        pkt4 = lambda reg, cnt: 0x40000000 | cnt | (par(cnt) << 7) | ((reg & 0x3ffff) << 8) | (par(reg) << 27)
        self.assertIn('0x40000000u | cnt | ((pc & 1u) << 7) | ((reg & 0x3ffffu) << 8) | ((pr & 1u) << 27)',
                      self.func('a52g_pkt4'))
        self.assertEqual(pkt4(0x8c00, 1) & 0xf0000000, 0x40000000)
        # RB_CCU_CNTL bypass: offset 0x10000 >> 12 at bit 23, QUARTER at bit 21.
        self.assertEqual((0x10000 >> 12) << 23 | 2 << 21, 0x08400000)

    def test_pkt7_matches_kgsl(self):
        def par(v):
            x = 0
            for s in range(0, 32, 4):
                x ^= v >> s
            return (0x9669 >> (x & 0xf)) & 1
        pkt = lambda op, cnt: 0x70000000 | cnt | (par(cnt) << 15) | ((op & 0x7f) << 16) | (par(op) << 23)
        self.assertEqual((pkt(0x48, 8), pkt(0x66, 1)), (0x70c80008, 0x70e60001))
        # mainline a6xx: CP_MEM_WRITE(3), CP_EVENT_WRITE(4), CP_WAIT_MEM_WRITES(0)
        self.assertEqual((pkt(0x3d, 3), pkt(0x46, 4), pkt(0x12, 0)), (0x703d8003, 0x70460004, 0x70928000))
        self.assertIn('0x70000000u | cnt | ((pc & 1u) << 15) | ((op & 0x7fu) << 16) | ((po & 1u) << 23)',
                      self.func('a52g_pkt7'))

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
        for step in ('step 2 next', 'step 3 next', 'step 4 next'):  # phase 1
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
        self.assertIn("p.add_argument('--gpu-probe',type=int,default=0,choices=range(0,14)", tool)
        self.assertIn("p.add_argument('--gpu-firmware',type=Path", tool)
        self.assertIn("if (a.gpu_probe >= 5) != bool(a.gpu_firmware):", tool)
        self.assertIn("(f' a52qgpu={a.gpu_probe}' if a.gpu_probe else '')", tool)
        self.assertIn("p.add_argument('--no-ddr-vote',action='store_true'", tool)
        self.assertIn("p.add_argument('--sweetmtl',type=int,default=0,choices=range(0,3)", tool)
        self.assertIn("(f' sweetmtl={a.sweetmtl}' if a.sweetmtl else '')", tool)
        self.assertIn("if a.sweetmtl and a.gpu_probe < 13:", tool)
        self.assertIn("(' a52qddr=0' if a.no_ddr_vote else '')", tool)



class GpuFirmwareNodeTests(unittest.TestCase):
    def test_only_pinned_image(self):
        import a52q_payload
        self.assertEqual(a52q_payload.GMU_FW_SHA256,
                         '9ef10b2b179054fb57af25008e29feb24300c2eaaeabf907bd741786bbacbf2e')
        with self.assertRaises(ValueError):
            a52q_payload.gpu_fw_node(b'\0' * 32768)
        fw = Path('E:/A52-iOS16/firmware-gpu/a618_gmu.bin')
        if fw.exists():
            data = fw.read_bytes()
            n = a52q_payload.gpu_fw_node(data)
            self.assertEqual(n.prop('gmu'), data)
            self.assertEqual(n.prop('sha256'), hashlib.sha256(data).digest())
            self.assertIsNone(n.prop('zap-mdt'))
            d = fw.parent
            zap = ((d / 'a615_zap.mdt').read_bytes(), (d / 'a615_zap.b02').read_bytes())
            z = a52q_payload.gpu_fw_node(data, zap)
            self.assertEqual((z.prop('zap-mdt'), z.prop('zap-b02')), zap)
            with self.assertRaises(ValueError):
                a52q_payload.gpu_fw_node(data, (zap[0], zap[1][:-4] + bytes(4)))
        if fw.exists():
            sqe = (fw.parent / 'a630_sqe.fw').read_bytes()
            s = a52q_payload.gpu_fw_node(data, zap, sqe)
            self.assertEqual(s.prop('sqe'), sqe)
            with self.assertRaises(ValueError):
                a52q_payload.gpu_fw_node(data, None, sqe)  # SQE only with the zap shader
            with self.assertRaises(ValueError):
                a52q_payload.gpu_fw_node(data, zap, sqe[:-4] + bytes(4))
        self.assertEqual(a52q_payload.SQE_SHA256, 'a0e1b583f620fabe32729ce367959d1960638663244d7d0cfc21b9a5215a018b')
        self.assertEqual(a52q_payload.ZAP_MDT_SHA256, 'c4c1b3d9c461e7c6985a4fa3f25ba39d6f31e3298382cee6e9810609ed95eb91')
        self.assertEqual(a52q_payload.ZAP_B02_SHA256, '61be42f041eb6051eb9f56beb1f98ed97ab21faf2ef2df6b9151ba1a46aae878')


class GpuPerfLevel(unittest.TestCase):
    def test_raise_is_opt_in_capped_and_before_the_self_test(self):
        src = (A52Q / 'a52q_gpu.c').read_text(encoding='utf-8')
        fn = src[src.index('a52g_perf_raise(void)\n{'):src.index('/* V89r33: GPU level by temperature')]
        order = [fn.index(s) for s in ('perf = A52G_DEFAULT_PERF', '"a52qgpuperf"', 'perf <= A52G_DEFAULT_PERF', 'return;',
                                       'perf = A52G_PERF_CAP', 'GMU_DCVS_PERF_SETTING', 'a52g_oob(OOB_DCVS', 'a52g_oob_clear(OOB_DCVS)')]
        self.assertEqual(order, sorted(order))
        self.assertIn('#define A52G_PERF_CAP 5u', src)
        p10 = src[src.index('a52g_phase10(void)\n{'):]
        self.assertLess(p10.index('a52g_perf_raise();'), p10.index('a52q_v2_submit('))
        self.assertLess(p10.index('a52g_perf_raise();'), p10.index('a52q_accel_start()'))
        self.assertEqual(src.count('a52g_perf_raise();'), 1)

    def test_heat_control_c(self):
        """The real a52g_heat and a52g_heat_level, compiled and run."""
        cc = shutil.which('clang') or shutil.which('gcc')
        if not cc:
            self.skipTest('no C compiler')
        src = (A52Q / 'a52q_gpu.c').read_text(encoding='utf-8')
        code = src[src.index('/* The hotter GPU sensor'):src.index('/* V89r34: what the GPU really does')]
        main = """
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#define A52G_PERF_CAP 5u
%s
#define V(t) ((1u << 21) | ((uint32_t)(t) & 0xfffu))
int main(void) {
    assert(a52g_heat(V(298), V(302)) == 302 && a52g_heat(V(700), V(650)) == 700);
    assert(a52g_heat(298, V(302)) == -1 && a52g_heat(V(302), 0) == -1 && a52g_heat(V(-100), V(300)) == -1);
    assert(a52g_heat(0xffffffffu, V(300)) == -1 && a52g_heat(0, 0) == -1);
    for (unsigned l = 1; l <= 7; l++) for (int h = -1; h <= 1300; h++) {
        unsigned n = a52g_heat_level(l, 7, h);
        assert(n >= 1 && n <= 7 && n <= l + 1);
        if (h < 0) assert(n <= 5);
        if (h >= 720) assert(n <= l);
        if (h >= 800 && l > 3) assert(n < l);
        if (h >= 880) assert(n <= 3);
        if (h >= 950) assert(n == 1);
    }
    assert(a52g_heat_level(5, 7, 400) == 6 && a52g_heat_level(6, 7, 400) == 7 && a52g_heat_level(7, 7, 400) == 7);
    assert(a52g_heat_level(5, 5, 400) == 5);
    return 0;
}
""" % code
        with tempfile.TemporaryDirectory() as d:
            c, exe = Path(d) / 'h.c', Path(d) / 'h'
            c.write_text(main)
            subprocess.run([cc, '-Wall', '-Werror', '-o', str(exe), str(c)], check=True)
            subprocess.run([str(exe)], check=True)

    def test_step_pause_c(self):
        """The real pause choice, compiled and run (V89r37 only checked that the lines were there)."""
        src = (A52Q / 'a52q_gpu.c').read_text(encoding='utf-8')
        code = src[src.index('static unsigned\na52g_pause('):src.index('static void\na52g_sleep(unsigned ms)\n{')]
        steps = '\n'.join(l for l in src.split('\n') if l.startswith('#define A52G_') and '_STEP_MS' in l)
        main = """
int main(void) {
	assert(a52g_pause(31000, true, true) == 50 && a52g_pause(31000, false, true) == 50);
	assert(a52g_pause(31000, true, false) == 2000 && a52g_pause(31000, false, false) == 31000);
	assert(a52g_pause(1000, true, true) == 1000 && a52g_pause(2000, true, true) == 2000);
	return 0;
}
"""
        with tempfile.TemporaryDirectory() as d:
            c = Path(d) / 'p.c'
            c.write_text('#include <assert.h>\n#include <stdbool.h>\n' + steps + '\n' + code + main)
            subprocess.run([shutil.which('clang') or shutil.which('gcc') or self.skipTest('no C compiler'), '-Wall', '-Werror', '-o', str(Path(d) / 'p'), str(c)], check=True)
            subprocess.run([str(Path(d) / 'p')], check=True)

    def test_meter_c(self):
        """The real clock and busy arithmetic, compiled and run."""
        src = (A52Q / 'a52q_gpu.c').read_text(encoding='utf-8')
        code = src[src.index('struct a52g_meter {'):src.index('/* About one second of samples')]
        ui = (A52Q / 'a52q_ui_bridge.c').read_text(encoding='utf-8')
        code += ui[ui.index('static unsigned a52perf_gap_slot'):ui.index('static uint64_t a52perf_ns')]
        main = """
int main(void) {
	assert(a52g_clock_mhz(750000000u, 19200000) == 750 && a52g_clock_mhz(180215292u, 19200000) == 180 && a52g_clock_mhz(5, 0) == 0);
	struct a52g_meter m = { 0 };
	m.sec_n = 50; m.sec_busy = 50;
	a52g_meter_second(&m, 0xfffffff0u, 1000);               /* the first only sets the start */
	assert(m.secs == 0 && m.n == 50 && m.busy == 50);
	m.sec_n = 50; m.sec_busy = 10;
	a52g_meter_second(&m, 0xfffffff0u + 750000000u, 1000 + 19200000);     /* across the 32-bit wrap */
	assert(m.secs == 1 && m.lo == 750 && m.hi == 750 && m.peak == 20 && m.sec_n == 0);
	a52g_meter_second(&m, m.cyc + 650000000u, m.ticks + 19200000);
	assert(m.secs == 2 && m.lo == 650 && m.hi == 750 && m.sum == 1400 && m.n == 100 && m.busy == 60);
	a52g_meter_second(&m, 1, m.ticks + 5u * 19200000u);     /* too long: the counter may have wrapped */
	a52g_meter_second(&m, 2, 5);                            /* counter restarted by a recovery */
	assert(m.secs == 2);
	assert(a52perf_gap_slot(16700000) == 0 && a52perf_gap_slot(17000001) == 1 && a52perf_gap_slot(33400000) == 2);
	assert(a52perf_gap_slot(50000000) == 3 && a52perf_gap_slot(99000000) == 4 && a52perf_gap_slot(2000000000) == 5);
	return 0;
}
"""
        with tempfile.TemporaryDirectory() as d:
            c = Path(d) / 'm.c'
            c.write_text('#include <assert.h>\n#include <stdint.h>\n' + code + main)
            subprocess.run([shutil.which('clang') or shutil.which('gcc') or self.skipTest('no C compiler'), '-Wall', '-Werror', '-o', str(Path(d) / 'm'), str(c)], check=True)
            subprocess.run([str(Path(d) / 'm')], check=True)

    def test_display_timing_c(self):
        """V89r35: the real tick clock and the panel link decisions, compiled and run."""
        cc = shutil.which('clang') or shutil.which('gcc')
        if not cc:
            self.skipTest('no C compiler')
        ui = (A52Q / 'a52q_ui_bridge.c').read_text(encoding='utf-8')
        code = ui[ui.index('#define A52UI_TICK_NS'):ui.index('extern unsigned a52q_gpu_disp(unsigned);')]
        code += 'struct a52ui_scan { unsigned n,busy,sent; uint64_t us; };\n'
        code += ui[ui.index('static int a52ui_scan_fits'):ui.index("/* V89r36: the panel's own 60 Hz mode")]
        main = """
int main(void) {
	uint64_t due = 0, now = 5000000000ull, first = now;
	now += a52ui_tick(&due, now, 0);
	for (int i = 1; i < 600; i++) now += a52ui_tick(&due, now + (i % 7) * 2000000u, 0) + (i % 7) * 2000000u;
	assert(now - first == 600 * A52UI_TICK_NS);                     /* 0..12 ms of work does not slow the clock */
	uint64_t was = due, wait = a52ui_tick(&due, now + 20000000u, 0);
	assert(wait >= 1000000u && wait <= A52UI_TICK_NS && (due - was) % A52UI_TICK_NS == 0 && due - was == 2 * A52UI_TICK_NS);
	was = due;
	(void)a52ui_tick(&due, was, 1000000u);
	assert(due - was == A52UI_TICK_NS + 1000000u);
	assert(a52ui_tick(&due, was + 90000000000ull, 0) <= A52UI_TICK_NS + 1000000u);
	due = 1ull << 60;
	assert(a52ui_tick(&due, now, 0) == A52UI_TICK_NS);
	struct a52ui_scan s30 = { 8000, 2200, 12, 400000 }, s60 = { 8000, 4400, 24, 400000 }, slow = { 8000, 4000, 12, 400000 };
	assert(a52ui_scan_fits(&s30) && !a52ui_scan_fits(&slow));       /* 9.2 ms fits in 16.7, 16.7 ms does not */
	assert(a52ui_scan_faster(&s30, &s60) && !a52ui_scan_faster(&s30, &s30));
	struct a52ui_scan none = { 0, 0, 0, 400000 }, still = { 8000, 0, 0, 400000 }, fast = { 8000, 4400, 48, 400000 };
	assert(!a52ui_scan_fits(&none) && !a52ui_scan_fits(&still) && !a52ui_scan_fits(&fast) && !a52ui_scan_faster(&s30, &none));
	return 0;
}
"""
        with tempfile.TemporaryDirectory() as d:
            c = Path(d) / 'd.c'
            c.write_text('#include <assert.h>\n#include <stdint.h>\n' + code + main)
            subprocess.run([cc, '-Wall', '-Werror', '-o', str(Path(d) / 'd'), str(c)], check=True)
            subprocess.run([str(Path(d) / 'd')], check=True)

    def test_display_changes_are_separate_bits(self):
        gpu = strip((A52Q / 'a52q_gpu.c').read_text(encoding='utf-8'))
        settle, sync = (gpu[gpu.index('\n' + n + '(void)\n{'):] for n in ('a52q_gpu_settle', 'a52g_present_sync'))
        settle, sync = settle[:settle.index('\n}\n')], sync[:sync.index('\n}\n')]
        self.assertIn('if (!a52q_gpu_disp(1u) ||', settle)
        self.assertIn('a52q_v2_wait(fence, 100000000ull)', settle)
        self.assertIn('ns < 10000000u && !a52m.hung', sync)             # bounded, copy happens anyway
        self.assertNotIn('lck_mtx_lock', sync)
        self.assertIn('if (a52q_gpu_disp(4u) && a52m.ready) {', gpu)
        ui = strip((A52Q / 'a52q_ui_bridge.c').read_text(encoding='utf-8'))
        self.assertIn('if (!a52q_gpu_disp(2u)) return fixed_us;', ui)
        tune = ui[ui.index('void a52q_ui_refresh_tune(void)\n{'):]
        tune = tune[:tune.index('\n}\n')]
        order = [tune.index(x) for x in ('if (!a52q_gpu_disp(8u)) return;', '!a52ui_scan_fits(&a)', '*cfg=A52Q_UI_PP_AUTOREFRESH_EN|1u;',
                                         'a52ui_scan_faster(&a,&b)', '*cfg=was;')]
        self.assertEqual(order, sorted(order))
        self.assertEqual(tune.count('\n    *cfg='), 2)

    def test_panel_60hz_packets_c(self):
        """V89r36: the packets the panel gets, against Samsung's values and the Linux layout."""
        cc = shutil.which('clang') or shutil.which('gcc')
        if not cc:
            self.skipTest('no C compiler')
        ui = (A52Q / 'a52q_ui_bridge.c').read_text(encoding='utf-8')
        code = ui[ui.index('/* length, bytes: [0] 60 Hz'):ui.index('/* Wait for a picture to end')]
        code += 'struct a52ui_scan { unsigned n,busy,sent; uint64_t us; };\n'
        code += ui[ui.index('static int a52ui_scan_near'):ui.index('void a52q_ui_refresh_tune(void);')]
        main = """
int main(void) {
	for (int r = 0; r < 2; r++) for (int i = 0; i < 10; i++) {
		uint32_t w[3] = {0};
		unsigned len = a52ui_dcs_packet(w, &a52ui_rate[r][i][1], a52ui_rate[r][i][0]);
		const uint8_t *b = (const uint8_t *)w;
		for (unsigned k = 0; k < len; k++) printf("%02x", b[k]);
		printf(" ");
	}
	struct a52ui_scan s90 = { 1, 1, 18, 400070 }, s60 = { 1, 1, 12, 400070 }, none = { 0, 0, 0, 0 };
	assert(a52ui_scan_near(&s90, 45) && !a52ui_scan_near(&s90, 30) && a52ui_scan_near(&s60, 30) && !a52ui_scan_near(&s60, 45));
	assert(!a52ui_scan_near(&none, 30));
	return 0;
}
"""
        with tempfile.TemporaryDirectory() as d:
            c = Path(d) / 'p.c'
            c.write_text('#include <assert.h>\n#include <stdint.h>\n#include <stdio.h>\n' + code + main)
            subprocess.run([cc, '-Wall', '-Werror', '-o', str(Path(d) / 'p'), str(c)], check=True)
            got = subprocess.run([str(Path(d) / 'p')], check=True, capture_output=True, text=True).stdout.split()
        # samsung,vrr_tx_cmds_revD with the bytes __ss_vrr sets, inside level1_key enable/disable
        sent = [['f05a5a', '6000' + a, 'b00008f2', 'f2' + b, 'b0002c6a', '6a' + c, 'b0002868', '68' + d, 'f70f', 'f0a5a5']
                for a, b, c, d in (('00', '04', '80', '22'), ('04', 'b4', 'c0', '02'))]
        want = []
        for p in sent[0] + sent[1]:
            p = '%02x0029c0' % (len(p) // 2) + p
            want.append(p + 'f' * (-len(p) % 8))
        self.assertEqual(got, want)
        fn = strip(ui)[strip(ui).index('static int a52ui_panel_rate('):]
        fn = fn[:fn.index('\n}\n')]
        self.assertIn('for (us=0;us<20000u &&', fn)                     # bounded
        self.assertLess(fn.index('a52ui_link_gap()'), fn.index('*a52ui_dcs[A52C_TRIG]=1;'))
        self.assertEqual(1080 * 4 * 2400 & ~0xfff, 0x9c9e3400 - 0x9c000000 & ~0xfff)  # page of the last pixels

    def test_gpu_frame_copy_c(self):
        """V89r36: the copy packets, replayed in software: every pixel lands where the CPU copy puts it."""
        cc = shutil.which('clang') or shutil.which('gcc')
        if not cc:
            self.skipTest('no C compiler')
        gpu = (A52Q / 'a52q_gpu.c').read_text(encoding='utf-8')
        code = gpu[gpu.index('static void\na52g_r2d_scale('):gpu.index('/* V89r39: the whole 1125x2436 picture at')]
        code += gpu[gpu.index('static void\na52g_r2d_copy('):gpu.index('/* V89r36: a surface')] if 'a52g_r2d_copy(' not in code else ''
        names = sorted(set(re.findall(r'\b(A6XX_\w+|A52G_\w+)\b', code)))
        regs = {n: 0x1000 + 0x40 * i for i, n in enumerate(names)}
        regs['A52G_COPY_PITCH'] = 4096
        defs = ''.join('#define %s 0x%xu\n' % kv for kv in regs.items())
        main = """
#define SW 1152u
#define SH 2436u
static uint32_t surf[SW * SH], shadow[1080u * 2400u + 64], reg[0x8000];
int main(void) {
	uint32_t q[160], n = 0;
	for (uint32_t i = 0; i < SW * SH; i++) surf[i] = i * 2654435761u;
	uint64_t gva = 0x500000000ull;
	a52g_frame_rows(q, &n, gva, SW * 4, 22, 18);
	assert(n + 24 < 160);
	int blits = 0;
	for (uint32_t i = 0; i < n;) {
		uint32_t cnt = q[i] & 0xffff, op = q[i] >> 16; i++;
		if (op & 0x8000) { if ((op & 0x7fff) == A52G_CP_BLIT) {
			blits++;
			uint32_t *s = &reg[A6XX_SP_PS_2D_SRC_INFO], *d = &reg[A6XX_RB_2D_DST_INFO], *st = &reg[A6XX_GRAS_2D_SRC_TL_X], *dt = &reg[A6XX_GRAS_2D_DST_TL];
			uint64_t sa = s[2] | (uint64_t)s[3] << 32, da = d[1];
			uint32_t sp = (s[4] >> 9) << 6, dp = d[3] << 6;
			assert(!(sa & 63) && !(da & 63) && sp == SW * 8 && dp == 8640);
			uint32_t x0 = st[0] >> 8, x1 = st[1] >> 8, y0 = st[2] >> 8, y1 = st[3] >> 8, dx = dt[0] & 0xffff, dy = dt[0] >> 16;
			assert((dt[1] & 0xffff) - dx == x1 - x0 && (dt[1] >> 16) - dy == y1 - y0 && (s[1] & 0x7fff) > x1 && (s[1] >> 15) > y1);
			for (uint32_t y = y0; y <= y1; y++) for (uint32_t x = x0; x <= x1; x++) {
				uint64_t so = sa - gva + (uint64_t)y * sp + x * 4, dof = da - GVA_SHADOW + (uint64_t)(dy + y - y0) * dp + (dx + x - x0) * 4;
				assert(so + 4 <= sizeof(surf) && dof + 4 <= 4320ull * 2400);
				shadow[dof / 4] = surf[so / 4];
			}
		} } else for (uint32_t k = 0; k < cnt; k++) reg[op + k] = q[i + k];
		i += cnt;
	}
	assert(blits == 2);
	for (uint32_t y = 0; y < 2400; y++) for (uint32_t x = 0; x < 1080; x++) assert(shadow[y * 1080 + x] == surf[(y + 18) * SW + x + 22]);
	n = 0; a52g_r2d_copy(q, &n, 0x40001000u, 0x40002000u, 1024, 7);         /* the present copy is what it was */
	uint32_t *p = q; for (; *p != a52g_pkt4(A6XX_SP_PS_2D_SRC_INFO, 5u); p++) {}
	assert(p[2] == (1024u | 7u << 15) && p[3] == 0x40001000u && p[4] == 0 && p[5] == 64u << 9);
	for (; *p != a52g_pkt4(A6XX_GRAS_2D_SRC_TL_X, 4u); p++) {}
	assert(p[-1] == 64 && p[1] == 0 && p[2] == 1023u << 8 && p[3] == 0 && p[4] == 6u << 8 && p[6] == 0 && p[7] == (1023u | 6u << 16));
	return 0;
}
"""
        head = ('#include <assert.h>\n#include <stdint.h>\n' + defs + '#define GVA_SHADOW 0x41000000u\n#define A52Q_UI_STRIDE 4320u\n'
                '#define A52Q_UI_WIDTH 1080u\n#define A52Q_UI_HEIGHT 2400u\n'
                'static uint32_t a52g_pkt4(uint32_t r, uint32_t n) { return r << 16 | n; }\n'
                'static uint32_t a52g_pkt7(uint32_t o, uint32_t n) { return (o | 0x8000u) << 16 | n; }\n')
        with tempfile.TemporaryDirectory() as d:
            c = Path(d) / 'f.c'
            c.write_text(head + code + main)
            subprocess.run([cc, '-Wall', '-Werror', '-fsanitize=address,undefined', '-o', str(Path(d) / 'f'), str(c)], check=True)
            subprocess.run([str(Path(d) / 'f')], check=True)

    def test_whole_picture_fit_c(self):
        """V89r39: the scaled copy, replayed in software, fills the panel and matches the CPU's version and touch."""
        cc = shutil.which('clang') or shutil.which('gcc')
        if not cc:
            self.skipTest('no C compiler')
        gpu = (A52Q / 'a52q_gpu.c').read_text(encoding='utf-8')
        ui = (A52Q / 'a52q_ui_bridge.c').read_text(encoding='utf-8')
        touch = (A52Q / 'a52q_touch.c').read_text(encoding='utf-8')
        code = gpu[gpu.index('static void\na52g_r2d_scale('):gpu.index('/* Copy a byte range (multiple of 4')]
        cpu = ui[ui.index('int a52q_ui_fit_rect('):ui.index('static void a52ui_boot_readback(void)\n')]
        finger = touch[touch.index('static int\na52t_fit('):touch.index('static void\na52t_report(')]
        pixel = gpu[gpu.index('static bool\na52g_fit_pixel('):gpu.index('/* The first pictures are compared')]
        names = sorted(set(re.findall(r'\b(A6XX_\w+|A52G_\w+)\b', code)))
        regs = {n: 0x1000 + 0x40 * i for i, n in enumerate(names)}
        regs.update({n: int(re.search(r'#define %s +(\d+)u' % n, gpu)[1]) for n in ('A52G_FIT_W', 'A52G_FIT_H', 'A52G_FIT_PITCH')})
        regs.update(A52G_COPY_PITCH=4096, A52G_R2D_FILTER=1 << 16, A52G_FMT6_8888_UNORM=0x30)
        self.assertIn('#define A52G_R2D_FILTER             (1u << 16)', gpu)
        main = """
#define SW 1152u
#define SH 2440u
#define X 16u
#define Y 3u
static uint32_t surf[SW * SH], shadow[1080u * 2400u + 64], cpu[1080u * 2400u], fit[4352u * 1200u / 4], reg[0x8000];
static uint32_t *at(uint64_t a) {
	if (a >= 0x500000000ull) { assert(a - 0x500000000ull + 4 <= sizeof(surf)); return surf + (a - 0x500000000ull) / 4; }
	if (a >= GVA_FIT) { assert(a - GVA_FIT + 4 <= sizeof(fit)); return fit + (a - GVA_FIT) / 4; }
	assert(a >= GVA_SHADOW && a - GVA_SHADOW + 4 <= 4320ull * 2400); return shadow + (a - GVA_SHADOW) / 4;
}
int main(void) {
	uint32_t q[320], n = 0;
	for (uint32_t i = 0; i < SW * SH; i++) surf[i] = i * 2654435761u;
	a52g_fit_rows(q, &n, 0x500000000ull, SW * 4, X, Y, 0x40001000u, 7);
	assert(n + 24 < 320);
	int scaled = 0, plain = 0;
	for (uint32_t i = 0; i < n;) {
		uint32_t cnt = q[i] & 0xffff, op = q[i] >> 16; i++;
		if (op & 0x8000) { if ((op & 0x7fff) == A52G_CP_BLIT) {
			uint32_t *s = &reg[A6XX_SP_PS_2D_SRC_INFO], *d = &reg[A6XX_RB_2D_DST_INFO], *st = &reg[A6XX_GRAS_2D_SRC_TL_X], *dt = &reg[A6XX_GRAS_2D_DST_TL];
			uint64_t sa = s[2] | (uint64_t)s[3] << 32, da = d[1];
			uint32_t sp = (s[4] >> 9) << 6, dp = d[3] << 6;
			assert(!(sa & 63) && !(da & 63));
			uint32_t x0 = st[0] >> 8, y0 = st[2] >> 8, sw = (st[1] >> 8) + 1 - x0, sh = (st[3] >> 8) + 1 - y0;
			uint32_t dx = dt[0] & 0xffff, dy = dt[0] >> 16, w = (dt[1] & 0xffff) + 1 - dx, h = (dt[1] >> 16) + 1 - dy;
			int f = !!(s[0] & A52G_R2D_FILTER); assert(f == (sw != w || sh != h)); f ? scaled++ : plain++;
			assert((s[1] & 0x7fff) == x0 + sw && (s[1] >> 15) == y0 + sh);
			for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++)
				*at(da + (uint64_t)(dy + y) * dp + (dx + x) * 4) = *at(sa + (uint64_t)(y0 + (2 * y + 1) * sh / (2 * h)) * sp + (x0 + (2 * x + 1) * sw / (2 * w)) * 4);
		} } else for (uint32_t k = 0; k < cnt; k++) reg[op + k] = q[i + k];
		i += cnt;
	}
	assert(scaled == 2 && plain == 4);
	assert(a52q_ui_fit_rect(cpu, (const uint8_t *)surf, sizeof(surf), SW, SH, SW * 4, 0, X, Y, 0, 0, 1125, 2436));
	assert(!memcmp(cpu, shadow, sizeof(cpu)));
	assert(cpu[0] == surf[Y * SW + X] && cpu[1080u * 2400u - 1] == surf[(Y + 2435) * SW + X + 1124]);      /* all four edges are on the panel */
	for (uint32_t i = 0; i < 1080u * 2400u; i += 977) assert(a52g_fit_pixel((uintptr_t)surf, SW * 4, X, Y, i % 1080, i / 1080, cpu[i]));
	for (uint32_t i = 0; i < SW * SH; i++) surf[i] = 0xff404040u;
	assert(a52g_fit_pixel((uintptr_t)surf, SW * 4, X, Y, 5, 5, 0xff404142u) && !a52g_fit_pixel((uintptr_t)surf, SW * 4, X, Y, 5, 5, 0xff404240u + 0x100u));
	/* a small layer: only its own place is written; a layer past the memory: refused */
	memset(cpu, 0, sizeof(cpu));
	assert(a52q_ui_fit_rect(cpu, (const uint8_t *)surf, sizeof(surf), SW, SH, SW * 4, 0, 0, 0, 1000, 2000, 100, 100));
	uint32_t set = 0; for (uint32_t i = 0; i < 1080u * 2400u; i++) set += cpu[i] != 0;
	assert(set > 9300 && set < 9600);
	assert(!a52q_ui_fit_rect(cpu, (const uint8_t *)surf, sizeof(surf) - 4, SW, SH, SW * 4, 0, 0, 0, 0, 0, (int)SW, (int)SH));
	/* a finger on panel pixel p lands on the picture pixel shown there (SweetHID adds 22 and 18) */
	for (int on = 1; on >= 0; on--) { bits = on ? 64 : 0;
		for (int p = 0; p < 1080; p++) assert(a52t_fit(p, 1080, 1125) + 22 == (on ? (2 * p + 1) * 1125 / 2160 : p + 22));
		for (int p = 0; p < 2400; p++) assert(a52t_fit(p, 2400, 2436) + 18 == (on ? (2 * p + 1) * 2436 / 4800 : p + 18)); }
	return 0;
}
"""
        head = ('#include <assert.h>\n#include <stdint.h>\n#include <stdbool.h>\n#include <string.h>\n'
                + ''.join('#define %s 0x%xu\n' % kv for kv in regs.items()) +
                '#define GVA_SHADOW 0x41000000u\n#define GVA_FIT 0x43000000u\n#define A52Q_UI_STRIDE 4320u\n'
                '#define A52Q_UI_WIDTH 1080U\n#define A52Q_UI_HEIGHT 2400U\n'
                'static unsigned bits; static unsigned a52q_gpu_disp(unsigned b) { return bits & b; }\n'
                'static uint32_t a52g_pkt4(uint32_t r, uint32_t n) { return r << 16 | n; }\n'
                'static uint32_t a52g_pkt7(uint32_t o, uint32_t n) { return (o | 0x8000u) << 16 | n; }\n')
        with tempfile.TemporaryDirectory() as d:
            c = Path(d) / 'f.c'
            c.write_text(head + code + cpu + finger + pixel + main)
            subprocess.run([cc, '-O1', '-Wall', '-Werror', '-Wno-unused-function', '-fsanitize=address,undefined', '-o', str(Path(d) / 'f'), str(c)], check=True)
            subprocess.run([str(Path(d) / 'f')], check=True)

    def test_gpu_frames_keep_the_cpu_path(self):
        gpu = strip((A52Q / 'a52q_gpu.c').read_text(encoding='utf-8'))
        ready = gpu[gpu.index('\na52q_gpu_frame_ready(void)\n{'):]
        ready = ready[:ready.index('\n}\n')]
        for need in ('a52q_gpu_disp(32u)', 'a52p.checked >= 3u', '!a52m.hung', '!a52f.bad'):
            self.assertIn(need, ready)
        self.assertIn('a52g_pw(POOL_SCRATCH + SCRATCH_FRAME_TS, a52f.seq);', gpu)  # a recovery ends every wait
        self.assertEqual(gpu.count('return a52q_gpu_frame_is_gpu() ? 2 : -1;'), 2)
        frame = (A52Q / 'display_60.py').read_text(encoding='utf-8')
        self.assertLess(frame.index('a52q_gpu_settle();\n\t\tcompose(rec);'), frame.index('def transform'))

    def test_heat_control_never_ends_and_starts_last(self):
        src = (A52Q / 'a52q_gpu.c').read_text(encoding='utf-8')
        fn = src[src.index('a52g_heat_thread(void *arg'):src.index('a52g_heat_start(void)\n{')]
        self.assertIn('for (unsigned s = 0;; ++s)', fn)
        self.assertNotIn('thread_terminate', fn)
        self.assertIn('a52m.hung = true', fn)
        self.assertIn('k < 3u && heat < 0', fn)
        p10 = src[src.index('a52g_phase10(void)\n{'):]
        self.assertLess(p10.index('a52q_accel_start()'), p10.index('a52g_heat_start();'))
        accel = (A52Q / 'A52Accelerator.cpp').read_text(encoding='utf-8')
        self.assertEqual(accel.count('a52q_raise_limit(p, fName, when);'), 1)
        self.assertEqual([accel.count(f'raiseLimit("{w}");') for w in ('open', 'alloc')], [1, 1])

    def test_payload_option(self):
        tool = (A52Q.parents[1] / 'tools/a52q_payload.py').read_text(encoding='utf-8')
        self.assertIn("p.add_argument('--gpu-perf',type=int,default=1,choices=range(1,8)", tool)
        self.assertIn("(f' a52qgpuperf={a.gpu_perf}' if a.gpu_perf != 1 else '')", tool)


class HangWatch(unittest.TestCase):
    def test_watch_is_bounded_and_samples_before_the_3_s_limit(self):
        src = (A52Q / 'a52q_data_proxy.c').read_text(encoding='utf-8')
        self.assertIn('a52v_watch_names[96]="com.apple.WebKit.GPU"', src)
        self.assertIn('#define A52V_WATCH_N 12', src)
        fn = src[src.index('static int a52v_watch_proc(proc_t p,void *arg)\n{'):src.index('static void a52v_watch_start(void)\n{')]
        self.assertIn('if (i==A52V_WATCH_N) return PROC_RETURNED;', fn)
        self.assertIn('++a52v_watch_seen[i].age<3', fn)   # third 500 ms look after the first: at most 2 s old
        self.assertIn('delay(500000);', fn)
        self.assertEqual(src.count('    a52v_watch_start();'), 1)

    def test_gpu_opens_are_logged_to_disk(self):
        acc = (A52Q / 'A52Accelerator.cpp').read_text(encoding='utf-8')
        self.assertIn('a52q_devlog("A52 MTL: %s opens the GPU (window %u)\\n", fName, (unsigned)(fWinBase >> 32));', acc)



class FaultSurvival(unittest.TestCase):
    """V89r30: one bad address or one stuck job must not end GPU work for the whole boot."""

    @classmethod
    def setUpClass(cls):
        cls.src = (A52Q / 'a52q_gpu.c').read_text(encoding='utf-8').replace('\r\n', '\n')
        cls.acc = (A52Q / 'A52Accelerator.cpp').read_text(encoding='utf-8').replace('\r\n', '\n')

    def fn(self, head, text=None):
        text = text or self.src
        i = text.index('\n' + head)
        return text[i:text.index('\n}\n', i)]

    def test_gpu_bank_serves_accesses_after_a_fault(self):
        bank = self.fn('a52g_smmu_gpu_bank(void)\n{')
        self.assertIn('CB_SCTLR, 1u | 2u | 4u | 0x20u | 0x40u | 0x100u)', bank)   # Linux ARM_SMMU_SCTLR_HUPCF = BIT(8)
        self.assertNotIn('0x100u', self.fn('a52g_smmu_gmu_bank(void)\n{'))        # the GMU bank is unchanged

    def test_present_only_gives_up_before_clients_or_after_a_failed_recovery(self):
        pr = self.fn('a52k_a52q_gpu_present(')
        self.assertLess(pr.index('a52m_bad_address(fsr);'), pr.index('"fence timeout"'))
        self.assertIn('if (ts != seq && a52m.ready && !a52m.hung) {', pr)
        self.assertLess(pr.index('if (a52p.late && a52m.ready'), pr.index('a52g_ring_put('))

    def test_recovery_order_and_gate(self):
        r = self.fn('a52g_recover(void)\n{')
        order = [r.index(s) for s in ('a52g_gx_state("recover")', 'A6XX_CP_SQE_CNTL, 0)', 'A6XX_GBIF_HALT, 1u', 'A6XX_GBIF_HALT, 2u',
                 'A6XX_GBIF_HALT, 0)', 'A6XX_RBBM_SW_RESET_CMD, 1u', 'delay(200)', 'A6XX_RBBM_SW_RESET_CMD, 0)', 'a52m_tlb()',
                 'hw_init[i][0]', 'A6XX_CP_SQE_CNTL, 1u', 'recover me_init', 'recover secure off', 'A6XX_RBBM_SECVID_TRUST_CNTL * 4u) != 0',
                 'recover fence', 'a52m.seq = a52m.seen = seq', 'return true;')]
        self.assertEqual(order, sorted(order))
        self.assertEqual(self.src.count('hw_init[][2] = {'), 1)                    # one table for start and recovery
        h = self.fn('a52m_hang(uint32_t fence)\n{')
        self.assertIn('a52m.recovered < A52M_RECOVERIES && a52g_recover()', h)
        self.assertLess(h.index('lck_mtx_lock(a52m.lock)'), h.index('a52g_recover()'))

    def test_freed_buffers_stay_mapped_until_their_fence(self):
        free = self.acc[self.acc.index('case NativeAdrenoMethodBoFree: {'):]
        free = free[:free.index('case NativeAdrenoMethodBoCpuMap: {')]
        self.assertLess(free.index('a52q_v2_wait(fLastFence, 0) != 0'), free.index('bo->dead = true;'))
        reap = self.fn('SweetAcceleratorUserClient::reap(uint64_t iova, uint64_t bytes)\n{', self.acc)
        self.assertIn('bo->iova < iova + bytes && iova < bo->iova + bo->bytes', reap)
        self.assertIn('!fBO[handle - 1].dead', self.fn('SweetAcceleratorUserClient::find(uint64_t handle)\n{', self.acc))
        bomap = self.acc[self.acc.index('case NativeAdrenoMethodBoMap: {'):]
        self.assertLess(bomap.index('reap(rq->iova, bo->bytes);'), bomap.index('a52q_v2_map('))


if __name__ == '__main__':
    unittest.main()

"""V86 A52Q USB networking: NCM descriptors/NTB16 framing (native C) and overlay wiring."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
A52Q = ROOT / 'xnu/a52q'

NATIVE = r'''
#include <assert.h>
#include <stdio.h>
#include "a52q_ncm.h"

static uint8_t got[16][1600];
static uint32_t got_len[16];
static int got_n;
static void deliver(void *ctx, const uint8_t *f, uint32_t n)
{
	(void)ctx;
	assert(got_n < 16);
	memcpy(got[got_n], f, n);
	got_len[got_n++] = n;
}

static void descriptors(void)
{
	const uint8_t *c = a52n_cfg_desc;
	uint32_t at = 0, ifaces = 0, eps = 0, iad = 0, ncm = 0;
	assert(c[2] == A52N_CFG_LEN && c[3] == 0 && sizeof(a52n_cfg_desc) == A52N_CFG_LEN);
	while (at < A52N_CFG_LEN) {
		assert(c[at] >= 2 && at + c[at] <= A52N_CFG_LEN);
		if (c[at + 1] == 4) ifaces++;
		if (c[at + 1] == 5) { eps++; assert(c[at] == 7); }
		if (c[at + 1] == 0x0b) { iad++; assert(c[at] == 8 && c[at + 4] == 2 && c[at + 5] == 0x0d); }
		if (c[at + 1] == 0x24 && c[at + 2] == 0x1a) { ncm++; assert(c[at] == 6); }
		at += c[at];
	}
	assert(at == A52N_CFG_LEN && ifaces == 3 && eps == 3 && iad == 1 && ncm == 1);
	assert(a52n_dev_desc[0] == 18 && a52n_dev_desc[4] == 0xef && a52n_dev_desc[7] == 64);
	uint8_t s[130];
	uint32_t n = a52n_string(0xee, s);
	assert(n == 18 && s[0] == 18 && s[1] == 3 && s[2] == 'M' && s[16] == A52N_VENDOR_CODE);
	n = a52n_string(4, s);
	assert(n == 2 + 2 * 12 && s[2] == '0' && s[24] == '1');
	assert(a52n_string(5, s) == 0);
	assert(a52n_ms_compat(s) == 40 && s[0] == 40 && s[6] == 4 && s[8] == 1 && !memcmp(s + 18, "WINNCM\0\0", 8));
	assert(a52n_ntb_parameters(s) == 28 && a52n_rd16(s) == 28 && a52n_rd16(s + 2) == 1 &&
	    a52n_rd32(s + 4) == A52N_NTB_MAX && a52n_rd32(s + 16) == A52N_NTB_MAX);
}

static void roundtrip(void)
{
	static uint8_t ntb[A52N_NTB_MAX];
	struct a52n_tx t;
	uint32_t sizes[3] = { 60, 1514, 99 };
	a52n_tx_begin(&t);
	for (int i = 0; i < 3; i++) {
		assert(a52n_tx_room(&t, sizes[i], A52N_NTB_MAX));
		uint32_t at = a52n_tx_add(&t, sizes[i]);
		assert(at % 4 == 0 && at >= A52N_TX_DATA_START);
		memset(ntb + at, 0x10 + i, sizes[i]);
	}
	uint32_t block = a52n_tx_finish(&t, ntb, 7, A52N_NTB_MAX);
	assert(!memcmp(ntb, "NCMH", 4) && a52n_rd16(ntb + 6) == 7 && a52n_rd16(ntb + 8) == block);
	assert(!memcmp(ntb + 12, "NCM0", 4) && a52n_rd16(ntb + 16) == 8 + 4 * 4);
	got_n = 0;
	assert(a52n_parse(ntb, block, deliver, NULL) == 3);
	for (int i = 0; i < 3; i++) {
		assert(got_len[i] == sizes[i] && got[i][0] == 0x10 + i && got[i][sizes[i] - 1] == 0x10 + i);
	}
	/* a block of a multiple of 512 bytes gets one pad byte */
	a52n_tx_begin(&t);
	(void)a52n_tx_add(&t, 512 - A52N_TX_DATA_START);
	block = a52n_tx_finish(&t, ntb, 0, A52N_NTB_MAX);
	assert(block == 513 && a52n_rd16(ntb + 8) == 513);
	/* room: count and size limits, host input size respected */
	a52n_tx_begin(&t);
	for (int i = 0; i < (int)A52N_TX_MAX_DGRAMS; i++) {
		assert(a52n_tx_room(&t, 100, A52N_NTB_MAX));
		(void)a52n_tx_add(&t, 100);
	}
	assert(!a52n_tx_room(&t, 100, A52N_NTB_MAX));
	a52n_tx_begin(&t);
	(void)a52n_tx_add(&t, 1514);
	assert(!a52n_tx_room(&t, 1514, A52N_NTB_MIN));
	assert(!a52n_tx_room(&t, 13, A52N_NTB_MAX) && !a52n_tx_room(&t, 1519, A52N_NTB_MAX));
}

static void hostile(void)
{
	static uint8_t ntb[4096];
	memset(ntb, 0, sizeof(ntb));
	memcpy(ntb, "NCMH", 4); a52n_wr16(ntb + 4, 12); a52n_wr16(ntb + 8, 2000); a52n_wr16(ntb + 10, 12);
	memcpy(ntb + 12, "NCM0", 4); a52n_wr16(ntb + 16, 24);
	a52n_wr16(ntb + 20, 64); a52n_wr16(ntb + 22, 100);      /* ok */
	a52n_wr16(ntb + 24, 1990); a52n_wr16(ntb + 26, 100);    /* past wBlockLength: skipped */
	a52n_wr16(ntb + 28, 4); a52n_wr16(ntb + 30, 100);       /* inside the header: skipped */
	got_n = 0;
	assert(a52n_parse(ntb, sizeof(ntb), deliver, NULL) == 1 && got_len[0] == 100);
	/* the received length bounds wBlockLength */
	got_n = 0;
	assert(a52n_parse(ntb, 150, deliver, NULL) == 0 && got_n == 0);
	assert(a52n_parse(ntb, 11, deliver, NULL) == -1);
	ntb[0] = 'X';
	assert(a52n_parse(ntb, sizeof(ntb), deliver, NULL) == -1);
	ntb[0] = 'N'; ntb[12] = 'X';
	assert(a52n_parse(ntb, sizeof(ntb), deliver, NULL) == -1);
	/* an NDP chain pointing back at itself ends after 8 links */
	ntb[12] = 'N'; a52n_wr16(ntb + 18, 12);
	got_n = 0;
	assert(a52n_parse(ntb, sizeof(ntb), deliver, NULL) == 8);
}

int main(void)
{
	descriptors();
	roundtrip();
	hostile();
	puts("ok");
	return 0;
}
'''


def compiler():
    if os.name == 'nt' and Path('C:/winlibs/mingw64/bin/gcc.exe').exists():
        return 'C:/winlibs/mingw64/bin/gcc.exe'
    return shutil.which('gcc') or shutil.which('cc')


class NcmFramingTests(unittest.TestCase):
    def test_native(self):
        cc = compiler()
        if not cc:
            self.skipTest('native C compiler unavailable')
        with tempfile.TemporaryDirectory() as d:
            src = Path(d) / 'ncm.c'
            src.write_text(NATIVE)
            exe = Path(d) / ('ncm.exe' if os.name == 'nt' else 'ncm')
            built = subprocess.run([cc, '-std=c11', '-Wall', '-Wextra', '-Werror', '-I', str(A52Q),
                                    str(src), '-o', str(exe)], capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)


class DriverSourceTests(unittest.TestCase):
    text = (A52Q / 'a52q_usb.c').read_text(encoding='utf-8')

    def test_static_functions_declared_before_use(self):
        body = re.sub(r'/\*.*?\*/', '', self.text, flags=re.S)
        defs = list(re.finditer(r'^static\b[^;(]*?(\b\w+)\(', body, flags=re.M))
        self.assertGreater(len(defs), 30)
        for m in defs:
            name = m.group(1)
            first = re.search(r'\b' + name + r'\(', body).start()
            # The first mention is the declaration itself (a prototype or the definition).
            start = max(body.rfind(';', 0, first), body.rfind('}', 0, first), body.rfind('{', 0, first)) + 1
            self.assertTrue(body[start:first].lstrip().startswith('static'), name)

    def test_cold_path_is_gated_and_dt_backed(self):
        for needed in ('a52qusbcold', '"ldoa4", 880', '"ldoa11", 1800', '"ldoa17", 3075',
                       '{ 0x22, 0x210 }', '(6u << 8) | 8u', 'QUSB2_PA                0x088e3000u',
                       '0x55330000u', 'rootvnode == NULL', 'a52n_parse(', 'rtrequest(RTM_ADD'):
            self.assertIn(needed, self.text)
        # Never touches the regions AGENTS.md protects (no UFS/partition code here).
        for banned in ('ufs', 'gpt', 'persist', 'modem'):
            self.assertNotIn(banned, self.text.lower().replace('usb', ''))


    def test_bpf_for_ipconfiguration_arp(self):
        # V86r2: IPConfiguration's Manual ARP probe needs BPF on ue0 (bpf_setif ENXIO otherwise).
        body = re.sub(r'/\*.*?\*/', '', self.text, flags=re.S)
        self.assertIn('#include <net/bpf.h>', body)
        attach = body.index('bpfattach(ud.ifp, DLT_EN10MB, sizeof(struct ether_header));')
        self.assertLess(body.index('ifnet_attach(ud.ifp, NULL)'), attach)
        self.assertLess(attach, body.index('ifnet_set_flags(ud.ifp, IFF_UP | IFF_RUNNING'))
        tap_in = body.index('bpf_tap_in(ud.ifp, DLT_EN10MB, m, NULL, 0);')
        # Tapped with the Ethernet header still in the data, before it is stripped for dlil.
        self.assertLess(tap_in, body.index('mbuf_pkthdr_adjustlen(m, -ETHER_HDR_LEN)'))
        out = body[body.index('a52u_if_output(ifnet_t ifp, mbuf_t m)\n{'):]
        self.assertLess(out.index('bpf_tap_out(ifp, DLT_EN10MB, m, NULL, 0);'), out.index('lck_mtx_lock(ud.lock)'))


class OverlayWiringTests(unittest.TestCase):
    def test_apply_and_start_hook(self):
        apply = (A52Q / 'apply.py').read_text(encoding='utf-8')
        self.assertIn("replace('bsd/dev/sweet_usb.c', '#if defined(ARM64_BOARD_CONFIG_SWEET)',", apply)
        self.assertIn("for name in ('a52q_usb.c', 'a52q_ncm.h'):", apply)
        for rail in ('"ldoa4") && mv >= 870 && mv <= 900', '"ldoa11") && mv >= 1750 && mv <= 1850',
                     '"ldoa17") && mv >= 3000 && mv <= 3100'):
            self.assertIn(rail, apply)
        hid = (A52Q / 'A52HIDDigitizer.inc').read_text(encoding='utf-8')
        self.assertLess(hid.index('a52q_touch_init();\n    /* V86'), hid.index('a52q_usb_init();\n    return true;'))


if __name__ == '__main__':
    unittest.main()

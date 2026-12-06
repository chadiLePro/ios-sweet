/*
 * A52Q USB network function: CDC-NCM descriptors and NTB16 framing.
 *
 * Pure C (no kernel headers), included by bsd/dev/a52q_usb.c and compiled
 * natively by tests/test_a52q_usb.py. NCM rather than the Redmi's ECM
 * (xnu/patches/0075): Windows 10 2004+/11 bind their in-box UsbNcm driver
 * to class 02/0d (and to MS OS compatible ID "WINNCM"); Linux cdc_ncm and
 * macOS bind it too. ECM has no in-box Windows driver.
 */
#ifndef A52Q_NCM_H
#define A52Q_NCM_H
#include <stdint.h>
#include <string.h>

#define A52N_NTB_MAX            16384u          /* dwNtbIn/OutMaxSize */
#define A52N_NTB_MIN            2048u           /* smallest legal dwNtbInMaxSize */
#define A52N_DIVISOR            4u
#define A52N_TX_MAX_DGRAMS      10u
#define A52N_TX_DATA_START      64u             /* 12 NTH + NDP(8 + 4 * 11) = 64 */
#define A52N_FRAME_MIN          14u
#define A52N_FRAME_MAX          1518u
#define A52N_VENDOR_CODE        0x41u           /* MS OS 1.0 bMS_VendorCode */

/* pid.codes test VID/PID, not a product. bcdDevice 0x0085. */
static const uint8_t a52n_dev_desc[18] = {
	18, 1, 0x00, 0x02, 0xef, 0x02, 0x01, 64,
	0x09, 0x12, 0x01, 0x00, 0x85, 0x00, 1, 2, 3, 1,
};
static const uint8_t a52n_qualifier_desc[10] = {
	10, 6, 0x00, 0x02, 0xef, 0x02, 0x01, 64, 1, 0,
};
#define A52N_CFG_LEN 94
static const uint8_t a52n_cfg_desc[A52N_CFG_LEN] = {
	9, 2, A52N_CFG_LEN, 0, 2, 1, 0, 0x80, 250,      /* config: 2 interfaces, 500 mA */
	8, 0x0b, 0, 2, 0x02, 0x0d, 0x00, 0,             /* IAD: interfaces 0-1, CDC NCM */
	9, 4, 0, 0, 1, 0x02, 0x0d, 0x00, 0,             /* comm interface 0: NCM, 1 endpoint */
	5, 0x24, 0x00, 0x10, 0x01,                      /* header, CDC 1.10 */
	5, 0x24, 0x06, 0, 1,                            /* union: control 0, data 1 */
	13, 0x24, 0x0f, 4, 0, 0, 0, 0, 0xea, 0x05, 0, 0, 0, /* ethernet: MAC string 4, 1514 */
	6, 0x24, 0x1a, 0x00, 0x01, 0x01,                /* NCM 1.00, caps: packet filter */
	7, 5, 0x82, 0x03, 16, 0, 9,                     /* ep 0x82 interrupt IN, 16 bytes */
	9, 4, 1, 0, 0, 0x0a, 0x00, 0x01, 0,             /* data interface 1 alt 0: idle */
	9, 4, 1, 1, 2, 0x0a, 0x00, 0x01, 0,             /* data interface 1 alt 1: NTB */
	7, 5, 0x81, 0x02, 0x00, 0x02, 0,                /* ep 0x81 bulk IN, 512 */
	7, 5, 0x01, 0x02, 0x00, 0x02, 0,                /* ep 0x01 bulk OUT, 512 */
};
/* String 4 is the HOST side's MAC (iMACAddress); the phone uses ..:02. */
static const char *const a52n_strings[] = {
	0, "ios-sweet", "A52 iOS (USB NCM)", "0085", "02005E77EE01",
};
static const uint8_t a52n_phone_mac[6] = { 0x02, 0x00, 0x5e, 0x77, 0xee, 0x02 };

static inline uint16_t a52n_rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static inline uint32_t a52n_rd32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static inline void a52n_wr16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void a52n_wr32(uint8_t *p, uint32_t v)
{
	a52n_wr16(p, v); a52n_wr16(p + 2, v >> 16);
}

/* String descriptor idx into out (>= 128 bytes); 0 if none. 0xEE = MS OS 1.0. */
static inline uint32_t
a52n_string(unsigned idx, uint8_t *out)
{
	const char *str;
	uint32_t n = 2;

	if (idx == 0) {
		out[0] = 4; out[1] = 3; out[2] = 0x09; out[3] = 0x04;   /* en-US */
		return 4;
	}
	if (idx == 0xee) {
		str = "MSFT100";
	} else if (idx < sizeof(a52n_strings) / sizeof(a52n_strings[0])) {
		str = a52n_strings[idx];
	} else {
		return 0;
	}
	for (; *str && n < 126; str++) {
		out[n++] = (uint8_t)*str;
		out[n++] = 0;
	}
	if (idx == 0xee) {
		out[n++] = A52N_VENDOR_CODE;
		out[n++] = 0;
	}
	out[0] = (uint8_t)n;
	out[1] = 3;
	return n;
}

/* MS OS 1.0 extended compat ID (wIndex 4): function at interface 0 = WINNCM. */
static inline uint32_t
a52n_ms_compat(uint8_t *out)
{
	memset(out, 0, 40);
	a52n_wr32(out, 40);
	a52n_wr16(out + 4, 0x0100);
	a52n_wr16(out + 6, 4);
	out[8] = 1;
	out[16] = 0;            /* bFirstInterfaceNumber */
	out[17] = 1;
	memcpy(out + 18, "WINNCM", 6);
	return 40;
}

/* GET_NTB_PARAMETERS (28 bytes): NTB16 only, 16 KiB both ways, 4-byte alignment. */
static inline uint32_t
a52n_ntb_parameters(uint8_t *out)
{
	memset(out, 0, 28);
	a52n_wr16(out + 0, 28);
	a52n_wr16(out + 2, 1);
	a52n_wr32(out + 4, A52N_NTB_MAX);
	a52n_wr16(out + 8, A52N_DIVISOR);
	a52n_wr16(out + 12, A52N_DIVISOR);
	a52n_wr32(out + 16, A52N_NTB_MAX);
	a52n_wr16(out + 20, A52N_DIVISOR);
	a52n_wr16(out + 24, A52N_DIVISOR);
	return 28;
}

/*
 * Parse one received NTB16 (host -> phone). Calls deliver(ctx, frame, len)
 * for each datagram that lies inside the block. Returns the number of
 * datagrams, or -1 if the block header is invalid.
 */
typedef void (*a52n_deliver_t)(void *ctx, const uint8_t *frame, uint32_t len);

static inline int
a52n_parse(const uint8_t *p, uint32_t len, a52n_deliver_t deliver, void *ctx)
{
	uint32_t block, ndp;
	int count = 0;

	if (len < 12 || memcmp(p, "NCMH", 4) || a52n_rd16(p + 4) != 12) {
		return -1;
	}
	block = a52n_rd16(p + 8);
	if (block == 0 || block > len) {
		block = len;
	}
	ndp = a52n_rd16(p + 10);
	for (unsigned chain = 0; chain < 8 && ndp; chain++) {
		uint32_t ndp_len, entry;
		if (ndp < 12 || (ndp & 3) || ndp + 16 > block || memcmp(p + ndp, "NCM0", 4)) {
			return count ? count : -1;
		}
		ndp_len = a52n_rd16(p + ndp + 4);
		if (ndp_len < 16 || ndp + ndp_len > block) {
			return count ? count : -1;
		}
		for (entry = ndp + 8; entry + 4 <= ndp + ndp_len; entry += 4) {
			uint32_t at = a52n_rd16(p + entry), n = a52n_rd16(p + entry + 2);
			if (at == 0 || n == 0) {
				break;
			}
			if (at < 12 || at + n > block || n < A52N_FRAME_MIN || n > A52N_FRAME_MAX) {
				continue;
			}
			deliver(ctx, p + at, n);
			count++;
		}
		ndp = a52n_rd16(p + ndp + 6);
	}
	return count;
}

/*
 * Transmit NTB16 builder (phone -> host). a52n_tx_room() says whether a
 * datagram of n bytes still fits; a52n_tx_add() records it (the caller
 * copied it to the returned offset); a52n_tx_finish() writes NTH and NDP and
 * returns the transfer length. Datagrams are 4-byte aligned from offset 64.
 */
struct a52n_tx {
	uint32_t next;          /* next datagram offset */
	uint32_t end;           /* end of the last datagram */
	uint32_t count;
	uint16_t at[A52N_TX_MAX_DGRAMS], len[A52N_TX_MAX_DGRAMS];
};

static inline void
a52n_tx_begin(struct a52n_tx *t)
{
	memset(t, 0, sizeof(*t));
	t->next = A52N_TX_DATA_START;
	t->end = A52N_TX_DATA_START;
}

static inline int
a52n_tx_room(const struct a52n_tx *t, uint32_t n, uint32_t ntb_max)
{
	return t->count < A52N_TX_MAX_DGRAMS && n >= A52N_FRAME_MIN && n <= A52N_FRAME_MAX &&
	       t->next + n + 1 <= ntb_max;
}

static inline uint32_t
a52n_tx_add(struct a52n_tx *t, uint32_t n)
{
	uint32_t at = t->next;
	t->at[t->count] = (uint16_t)at;
	t->len[t->count] = (uint16_t)n;
	t->count++;
	t->end = at + n;
	t->next = (at + n + A52N_DIVISOR - 1) & ~(A52N_DIVISOR - 1);
	return at;
}

static inline uint32_t
a52n_tx_finish(struct a52n_tx *t, uint8_t *p, uint16_t sequence, uint32_t ntb_max)
{
	uint32_t block = t->end, ndp_len = 8 + 4 * (t->count + 1), i;

	/* A block that is a multiple of the 512-byte packet size would need a
	 * zero-length packet; one pad byte inside wBlockLength ends it instead. */
	if ((block % 512) == 0 && block < ntb_max) {
		p[block++] = 0;
	}
	memcpy(p, "NCMH", 4);
	a52n_wr16(p + 4, 12);
	a52n_wr16(p + 6, sequence);
	a52n_wr16(p + 8, block);
	a52n_wr16(p + 10, 12);
	memcpy(p + 12, "NCM0", 4);
	a52n_wr16(p + 16, ndp_len < 16 ? 16 : ndp_len);
	a52n_wr16(p + 18, 0);
	for (i = 0; i < t->count; i++) {
		a52n_wr16(p + 20 + 4 * i, t->at[i]);
		a52n_wr16(p + 22 + 4 * i, t->len[i]);
	}
	a52n_wr32(p + 20 + 4 * i, 0);
	return block;
}

#endif /* A52Q_NCM_H */

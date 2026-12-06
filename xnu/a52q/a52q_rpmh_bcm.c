/*
 * V88 (A52 only): RPMh BCM bandwidth vote for DDR (MC0), the system cache
 * hub (SH0) and the DDR active-client vote (ACV). Included at the end of
 * sweet_rpmh.c so it reuses the mapped RSC, cmd-db and TCS helpers.
 *
 * Nothing votes for DDR/LLCC bandwidth on this port, so the AOP may run DDR
 * at its floor; the CPU renderer (CoreAnimation SW) is bandwidth bound.
 * Encoding follows Linux qcom bcm-voter (BCM_TCS_CMD): commit bit 30, valid
 * bit 29, vote_x (average) bits 14..27, vote_y (peak) bits 0..13, each
 * clamped to 0x3fff (the clamp Linux applies too). ACV uses the apps
 * enable mask BIT(3) (Linux sc7180 bcm_acv; sm7125 derives from sc7180).
 * One ACTIVE (AMC) TCS, response required, completion checked per command;
 * an uncertain transaction quarantines RPMh for this boot, as rh_send does.
 */
#define A52BCM_SLAVE    5u
#define A52BCM_MASK     0x3fffu
#define A52BCM_CMD(x, y) ((1u << 30) | (1u << 29) | (((x) & A52BCM_MASK) << 14) | ((y) & A52BCM_MASK))
#define A52BCM_N        3u

int sweet_rpmh_bcm_max(void);
static int a52bcm_lookup(const char *res, uint32_t *address);
static int a52bcm_send(const uint32_t *address, const uint32_t *data, unsigned n);

static int
a52bcm_lookup(const char *res, uint32_t *address)
{
	uint32_t key[2] = {0, 0};
	for (unsigned i = 0; i < 8 && res[i]; ++i) {
		key[i / 4] |= (uint32_t)(uint8_t)res[i] << (8u * (i % 4));
	}
	unsigned matches = 0;
	for (unsigned i = 0; i < 8; ++i) {
		uint32_t h = 8u + 16u * i;
		unsigned slave = rh_db16(h);
		if (!slave) {
			break;
		}
		uint32_t entries = RH_DB_HEADER + rh_db16(h + 2);
		unsigned count = rh_db16(h + 6);
		if (slave < 3 || slave > 5 || (entries & 3u) || !rh_range(entries, count * RH_DB_ENTRY)) {
			printf("A52 BCM: malformed cmd-db slave header %u\n", i);
			return EINVAL;
		}
		for (unsigned j = 0; j < count; ++j) {
			uint32_t e = entries + RH_DB_ENTRY * j;
			if (rh_read(rh_db, e) != key[0] || rh_read(rh_db, e + 4) != key[1]) {
				continue;
			}
			uint32_t addr = rh_read(rh_db, e + 16);
			if (slave != A52BCM_SLAVE || (addr >> 16) != A52BCM_SLAVE || (addr & 3u)) {
				printf("A52 BCM: %s is not a BCM entry (slave=%u addr=%#x)\n", res, slave, addr);
				return EINVAL;
			}
			*address = addr;
			++matches;
			printf("A52 BCM: %s addr=%#x\n", res, addr);
		}
	}
	if (matches != 1) {
		printf("A52 BCM: %s lookup matches=%u; refusing\n", res, matches);
		return ENODEV;
	}
	return 0;
}

static int
a52bcm_send(const uint32_t *address, const uint32_t *data, unsigned n)
{
	if (n == 0 || n > rh_ncpt) {
		return EINVAL;
	}
	int chosen = -1;
	for (unsigned t = 0; t < RH_ACTIVE_N; ++t) {
		if (rh_read(rh_tcs, t * RH_TCS_STRIDE + RH_ENABLE) & ~((1u << rh_ncpt) - 1u)) {
			return EIO;
		}
		if (chosen < 0 && rh_free(t)) {
			chosen = (int)t;
		}
	}
	if (chosen < 0) {
		printf("A52 BCM: no empty idle ACTIVE TCS\n");
		return EBUSY;
	}
	unsigned t = (unsigned)chosen;
	uint32_t b = t * RH_TCS_STRIDE, bit = 1u << t, mask = (1u << n) - 1u;
	uint32_t irq_en = rh_read(rh_tcs, RH_IRQ_EN);
	if (irq_en == 0xffffffffu || !rh_free(t)) {
		return EBUSY;
	}
	if (!rh_sync(RH_IRQ_EN, irq_en & ~bit)) {
		rh_poisoned = true;
		return EIO;
	}
	if (!rh_free(t)) {
		if (!rh_sync(RH_IRQ_EN, (rh_read(rh_tcs, RH_IRQ_EN) & ~bit) | (irq_en & bit))) {
			rh_poisoned = true;
		}
		return EBUSY;
	}
	rh_poisoned = true;
	for (unsigned c = 0; c < n; ++c) {
		uint32_t cmd = b + c * RH_CMD_STRIDE;
		if (!rh_sync(cmd + RH_MSGID, RH_WRITE_ACK) || !rh_sync(cmd + RH_ADDR, address[c]) ||
		    !rh_sync(cmd + RH_DATA, data[c])) {
			return EIO;
		}
	}
	if (!rh_sync(b + RH_WAIT, mask) || !rh_sync(b + RH_ENABLE, mask) ||
	    !rh_sync(b + RH_CONTROL, 0) || !rh_sync(b + RH_CONTROL, RH_AMC_EN)) {
		return EIO;
	}
	rh_write(rh_tcs, b + RH_CONTROL, RH_AMC_EN | RH_TRIGGER);
	uint32_t irq = 0, idle = 0, status[A52BCM_N] = {0, 0, 0};
	bool done = false, progress = false;
	for (unsigned us = 0; us < RH_TIMEOUT_US; ++us) {
		irq = rh_read(rh_tcs, RH_IRQ_STATUS);
		idle = rh_read(rh_tcs, b + RH_STATUS);
		bool complete = true;
		for (unsigned c = 0; c < n; ++c) {
			status[c] = rh_read(rh_tcs, b + RH_CMD_STATUS + c * RH_CMD_STRIDE);
			complete &= status[c] != 0xffffffffu &&
			    (status[c] & (RH_ISSUED | RH_COMPLETE)) == (RH_ISSUED | RH_COMPLETE);
		}
		progress |= idle == 0 || !complete;
		if (idle && idle != 0xffffffffu && irq != 0xffffffffu &&
		    ((irq & bit) || progress) && complete) {
			done = true;
			break;
		}
		delay(1);
	}
	printf("A52 BCM: TCS%u done=%d irq=%#x idle=%#x cmd-status=%#x/%#x/%#x\n",
	    t, done, irq, idle, status[0], status[1], status[2]);
	if (!done) {
		printf("A52 BCM: timeout; TCS quarantined, IRQ remains masked; no reset/retry\n");
		return ETIMEDOUT;
	}
	if (!rh_sync(b + RH_CONTROL, RH_AMC_EN) || !rh_sync(b + RH_CONTROL, 0) ||
	    !rh_sync(b + RH_ENABLE, 0) || !rh_sync(b + RH_WAIT, 0)) {
		return EIO;
	}
	rh_write(rh_tcs, RH_IRQ_CLEAR, bit);
	if ((rh_read(rh_tcs, RH_IRQ_STATUS) & bit) ||
	    !rh_sync(RH_IRQ_EN, (rh_read(rh_tcs, RH_IRQ_EN) & ~bit) | (irq_en & bit))) {
		return EIO;
	}
	rh_poisoned = false;
	return 0;
}

int
sweet_rpmh_bcm_max(void)
{
	static const char *const names[A52BCM_N] = {"MC0", "SH0", "ACV"};
	static const uint32_t votes[A52BCM_N] = {
		A52BCM_CMD(A52BCM_MASK, A52BCM_MASK),
		A52BCM_CMD(A52BCM_MASK, A52BCM_MASK),
		A52BCM_CMD(0, 1u << 3),
	};
	if (__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
		return EBUSY;
	}
	int error = EIO;
	uint32_t address[A52BCM_N] = {0, 0, 0};
	if (rh_poisoned) {
		printf("A52 BCM: previous uncertain transaction; refusing\n");
		goto out;
	}
	error = rh_map();
	for (unsigned i = 0; !error && i < A52BCM_N; ++i) {
		error = a52bcm_lookup(names[i], &address[i]);
	}
	if (!error) {
		error = a52bcm_send(address, votes, A52BCM_N);
	}
out:
	printf("A52 BCM: DDR/LLCC max vote %s (errno=%d)\n", error ? "FAILED" : "complete", error);
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}

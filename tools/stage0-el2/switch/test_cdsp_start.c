/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* cc -fsanitize=address,undefined -I. -I../../stage1-kc/native-display test_cdsp_start.c ../../stage1-kc/native-display/Qcom{Mdt,Smem,Smp2p,Rpmh,Qmp}.c
 * Arguments (optional): cdsp_dtbs.elf qccdsp8380.mbn, to check the placement of real images.
 * The image maker, the shared memory helpers and the file reader are those of test_adsp_start.c. */
#define ADSP_TEST_PARTS
#include "test_adsp_start.c"
#include "cdsp_start.h"

#define BASE 0x8b900000u
#define TREE 0x8d900000u
enum { DB_CX = 0x30010, DB_MXC = 0x30020, DB_NSP = 0x30030, DB_CO0 = 0x50040, DB_XO = 0x30050 };

static struct cdsp_machine {
	uint32_t lock, calls[32], ids[32], n, cx, mxc, nsp, co0, xo, votes, told_on, told_off, rings;
	int fail_at, vote_dead, lock_busy, crash, silent, no_handover, up, tree_up, ready_in, metas, loads, booted;
	uint32_t in_at;
} v;

static void cdsp_item(int ready)
{
	uint32_t at = m->smem[(PART + 12) / 4], value = m->smem[(v.in_at + 36) / 4];

	if (!v.in_at) {			/* the firmware makes its own item */
		v.in_at = item(&at, CDSP_ITEM_IN, 344);
		put32(PART + 12, at);
		value = 0;
	}
	smp2p(v.in_at, 5, 0, "slave-kernel", ready ? value : 0);
}

static void cdsp_delay(void *c, uint32_t us)
{
	QcomRscLayout l = qcom_rsc_layout(m->rsc[0]);
	uint32_t base = l.tcs_stride, i;

	(void)c;
	m->waited += us;
	assert(m->waited < 60000000u);
	v.rings += m->ipcc[3] == (6u << 16 | 2);
	*tcs(l.irq_status) &= ~*tcs(l.irq_clear);
	if ((*tcs(base + l.control) >> 24 & 1) && !(v.vote_dead && ++v.votes >= (uint32_t)v.vote_dead)) {
		uint32_t enabled = *tcs(base + l.cmd_enable);

		assert(*tcs(0) & 2);
		for (i = 0; i < 4; i++) {
			uint32_t where = *tcs(base + i * l.cmd_stride + l.cmd_addr), what = *tcs(base + i * l.cmd_stride + l.cmd_data);

			if (!(enabled >> i & 1)) continue;
			switch (where) {
			case DB_CX: v.cx = what; break;
			case DB_MXC: v.mxc = what; break;
			case DB_NSP: v.nsp = what; break;
			case DB_CO0: v.co0 = what; break;
			case DB_XO: v.xo = what; break;
			default: assert(!"a vote for something else");
			}
		}
		*tcs(l.irq_status) = 2;
	}
	if (m->aoss[0x100 / 4] && !m->qmp_dead) {
		v.told_on += !strcmp((char *)&m->aoss[0x104 / 4], "{class: image, res: load_state, name: cdsp, val: on}");
		v.told_off += !strcmp((char *)&m->aoss[0x104 / 4], "{class: image, res: load_state, name: cdsp, val: off}");
		m->aoss[0x100 / 4] = 0;
	}
	if (v.up && v.ready_in && !--v.ready_in) {
		if (!v.in_at) cdsp_item(0);
		else cdsp_item(1);
		if (v.booted) put32(v.in_at + 16, 1);			/* restart done, after a run before this one */
		put32(v.in_at + 36, v.crash ? 1 : v.no_handover ? 2 : 6);
	}
}

static int64_t cdsp_scm(void *c, uint32_t cmd, uint32_t args, uint64_t a, uint64_t b, uint64_t d, uint64_t *x1)
{
	int main_image = a == CDSP_PAS;

	(void)c;
	assert(main_image || a == CDSP_PAS_DTB);
	assert(v.n < 32);
	v.calls[v.n] = cmd;
	v.ids[v.n++] = (uint32_t)a;
	if ((int)v.n == v.fail_at)
		return -22;
	switch (cmd) {
	case QCOM_SCM_PAS_IS_SUPPORTED: *x1 = 1; return 0;
	case QCOM_SCM_PAS_INIT_IMAGE:
		assert(args == 0x82 && !d && b == (uintptr_t)(main_image ? m->main_meta : m->dtb_meta) && !memcmp((void *)(uintptr_t)b, "\177ELF", 4));
		assert(v.metas & (main_image ? 1 : 2));
		return 0;
	case QCOM_SCM_PAS_MEM_SETUP:
		assert(args == 3 && b == (main_image ? BASE : TREE) && d && !(d & 4095) && d <= ROOM);
		return 0;
	case QCOM_SCM_PAS_AUTH_AND_RESET:
		assert(v.loads == 3 && v.cx == 3 && v.mxc == 3 && v.nsp == 3 && v.co0 == CDSP_BUS_ON && v.xo == 3);
		if (main_image) { assert(v.tree_up); v.up = 1; v.ready_in = v.silent ? 0 : 20; } else v.tree_up = 1;
		return 0;
	case QCOM_SCM_PAS_SHUTDOWN:
		if (main_image) v.up = 0; else v.tree_up = 0;
		return 0;
	}
	assert(0);
	return -1;
}

static void cdsp_sync(void *c, const volatile void *at, uint64_t bytes)
{
	const uint8_t *s = (const uint8_t *)m->smem, *p = (const uint8_t *)at;

	(void)c;
	if (at == &v.lock) { if (v.lock_busy && v.lock) v.lock = 7; return; }
	if (p >= s && p < s + SMEM_BYTES) assert(p >= s + PART && bytes <= 0x8000 && p + bytes <= s + PART + 0x8000);
	if (at == m->main_meta && bytes == ADSP_META_MAX) v.metas |= 1;
	if (at == m->dtb_meta && bytes == ADSP_META_MAX) v.metas |= 2;
	if (at == m->main_to && bytes == ROOM) v.loads |= 1;
	if (at == m->dtb_to && bytes == ROOM) v.loads |= 2;
}

static struct cdsp fresh_cdsp(void)
{
	static const struct { char name[8]; uint32_t address; } db[] = {
		{ "cx.lvl", DB_CX }, { "mxc.lvl", DB_MXC }, { "nsp.lvl", DB_NSP }, { "CO0", DB_CO0 }, { "xo.lvl", DB_XO },
	};
	struct cdsp c = { .a = fresh() };
	uint32_t toc = SMEM_BYTES - 0x1000, i;

	memset(&v, 0, sizeof(v));
	v.co0 = v.xo = v.cx = v.mxc = 1;				/* what UEFI asked for */
	memset(m->smem, 0, SMEM_BYTES);
	put32(toc, 0x434f5424); put32(toc + 4, 1); put32(toc + 8, 1);
	put32(toc + 32, PART); put32(toc + 36, 0x8000); put32(toc + 44, 5u << 16); put32(toc + 48, 128);
	put32(PART, 0x54525024); put32(PART + 4, 5u << 16); put32(PART + 8, 0x8000); put32(PART + 12, 32); put32(PART + 16, 0x8000);

	/* two groups: supplies (id 3) with levels, and the bus */
	memset(m->db, 0, sizeof(m->db));
	*(uint32_t *)(void *)(m->db + 4) = QCOM_CMD_DB_MAGIC;
	m->db[8] = 3; m->db[10] = 0; m->db[12] = 5 * 24; m->db[14] = 5;
	for (i = 0; i < 5; i++) {
		uint8_t *e = m->db + 144 + 24 * i, *levels = m->db + 144 + 5 * 24 + 8 * i;

		memcpy(e, db[i].name, 8);
		memcpy(e + 16, &db[i].address, 4);
		e[20] = 8; e[22] = 8 * i;
		levels[2] = 16; levels[4] = 48; levels[6] = 128;
	}
	c.a.scm = cdsp_scm; c.a.delay = cdsp_delay; c.a.sync = cdsp_sync;
	c.mutex = &v.lock;
	c.a.dtb = (struct adsp_image){ m->dtb_file, image(m->dtb_file, TREE, 1), m->dtb_meta, m->dtb_to, TREE, ROOM, { 0 } };
	c.a.main = (struct adsp_image){ m->main_file, image(m->main_file, BASE, 4), m->main_meta, m->main_to, BASE, ROOM, { 0 } };
	return c;
}

/* The screen's supplies are never let go, and nothing of the DSP's own stays on once it is off. */
static int safe(void) { return v.cx && v.mxc && v.xo && !v.lock; }
static int off(void) { return safe() && !v.up && !v.tree_up && !v.nsp && v.co0 == CDSP_BUS_OFF && v.told_off == 1; }

int main(int argc, char **argv)
{
	static const uint32_t want[][2] = { {7,18},{7,37},{1,37},{2,37},{1,18},{2,18},{5,37},{5,18} };
	struct cdsp c;
	enum cdsp_result r;
	int step;
	unsigned i;

	m = malloc(sizeof(*m));

	c = fresh_cdsp();
	r = cdsp_prepare(&c);
	if (r) printf("prepare: %s\n", cdsp_result_text(r));
	OK(r == CDSP_OK && v.n == 6 && !v.up && !v.nsp && v.cx == 1 && v.co0 == 1);	/* no supply is touched under UEFI */
	check_loaded(&c.a.main); check_loaded(&c.a.dtb);
	OK(dsp_item(&c.a, 5, 432, 340) && dsp_item(&c.a, 5, 478, 16) && dsp_item(&c.a, 5, 479, 16384) && !dsp_item(&c.a, 5, 94, 4));
	OK(dsp_item(&c.a, 5, 432, 340)[0] == QCOM_SMP2P_MAGIC && !strcmp((char *)(uintptr_t)dsp_item(&c.a, 5, 432, 340) + 20, "master-kernel"));
	r = cdsp_switch(&c);
	if (r) printf("switch: %s\n", cdsp_result_text(r));
	OK(r == CDSP_OK && v.up && v.tree_up && safe() && v.cx == 3 && v.mxc == 3 && !v.nsp && v.co0 == CDSP_BUS_OFF);
	OK(v.told_on == 1 && !v.told_off && c.a.slave == 6 && c.a.handed_over && c.a.votes_done == 3 && c.a.ready_ms <= 300);
	OK(v.rings && v.n == 8);
	for (i = 0; i < 8; i++) OK(v.calls[i] == want[i][0] && v.ids[i] == want[i][1]);

	for (step = 1; step <= 8; step++) {				/* every TrustZone call refused once */
		static const enum cdsp_result result[] = { CDSP_NO_PAS, CDSP_NO_PAS, CDSP_INIT_DTB, CDSP_SETUP_DTB, CDSP_INIT, CDSP_SETUP,
							   CDSP_AUTH_DTB, CDSP_AUTH };
		c = fresh_cdsp();
		v.fail_at = step;
		r = cdsp_prepare(&c);
		OK((r == CDSP_OK) == (step > 6));
		if (r == CDSP_OK) {
			r = cdsp_switch(&c);
			OK(off() && c.a.x0 == -22);
		}
		OK(r == result[step - 1] && safe() && !v.up && !v.nsp && (step > 6 || v.cx == 1));
	}

	for (step = 1; step <= 2; step++) {				/* the supply request stays unanswered */
		c = fresh_cdsp(); v.vote_dead = step;
		OK(cdsp_prepare(&c) == CDSP_OK && cdsp_switch(&c) == CDSP_VOTE && v.n == 6 && !v.up && !v.lock);
	}
	c = fresh_cdsp(); v.crash = 1;
	OK(cdsp_prepare(&c) == CDSP_OK && cdsp_switch(&c) == CDSP_CRASHED && off());
	c = fresh_cdsp(); v.silent = 1;
	OK(cdsp_prepare(&c) == CDSP_OK && cdsp_switch(&c) == CDSP_SILENT && off() && m->waited < 10000000u);
	c = fresh_cdsp(); v.no_handover = 1;
	OK(cdsp_prepare(&c) == CDSP_OK && cdsp_switch(&c) == CDSP_OK && safe() && !v.nsp && v.co0 == CDSP_BUS_OFF && !c.a.handed_over);
	c = fresh_cdsp(); m->qmp_dead = 1;				/* not fatal under EL1 either */
	OK(cdsp_prepare(&c) == CDSP_OK && cdsp_switch(&c) == CDSP_OK && !m->aoss[0x100 / 4]);
	c = fresh_cdsp(); v.lock_busy = 1;
	OK(cdsp_prepare(&c) == CDSP_NO_SMEM && !v.n && m->smem[(PART + 12) / 4] == 32);
	c = fresh_cdsp(); put32(PART + 16, 8192);			/* no room for the message queue */
	OK(cdsp_prepare(&c) == CDSP_NO_SMEM && !v.n && !v.lock);
	c = fresh_cdsp(); put32(SMEM_BYTES - 0x1000 + 44, 3u << 16);	/* no partition for this processor */
	OK(cdsp_prepare(&c) == CDSP_NO_SMEM && !v.n);
	for (i = 0; i < 5; i++) {
		c = fresh_cdsp(); m->db[144 + 24 * i] = '?';
		OK(cdsp_prepare(&c) == CDSP_NO_RAILS && !v.n && m->smem[(PART + 12) / 4] == 32);
	}

	/* items of a run before this one: old messages are dropped, an old "ready" or "fatal" is not believed */
	for (step = 0; step < 2; step++) {
		uint32_t at = 32, glink;

		c = fresh_cdsp();
		v.in_at = item(&at, CDSP_ITEM_IN, 344);
		glink = item(&at, CDSP_ITEM_GLINK, 16);
		put32(PART + 12, at);
		smp2p(v.in_at, 5, 0, "slave-kernel", step ? 1 : 6);
		for (i = 0; i < 4; i++) put32(glink + 4 * i, 640);
		v.booted = 1;
		OK(cdsp_prepare(&c) == CDSP_OK && c.stale && !m->smem[glink / 4] && !m->smem[glink / 4 + 3]);
		OK(cdsp_switch(&c) == CDSP_OK && v.up && c.a.ready_ms >= 150 && c.a.restart_acks == 1);
		OK(dsp_item(&c.a, 5, 432, 340)[4] & QCOM_SMP2P_FLAG_RESTART_ACK);
	}

	if (argc == 3) {
		static const uint64_t room[2] = { 0x80000, 0x2000000 }, phys[2] = { TREE, BASE };

		for (i = 0; i < 2; i++) {
			struct adsp_image f = { 0 };

			f.file = load(argv[1 + i], &f.size);
			f.meta = malloc(ADSP_META_MAX);
			f.to = malloc(room[i]);
			f.phys = phys[i]; f.room = room[i];
			OK(adsp_check_image(&c.a, &f));
			printf("%s: %u segments, span %#llx of %#llx, metadata %llu, relocatable %d\n", argv[1 + i], f.mdt.count,
			       (unsigned long long)qcom_mdt_span(&f.mdt), (unsigned long long)room[i],
			       (unsigned long long)qcom_mdt_metadata_size(&f.mdt), f.mdt.relocatable);
			f.mdt.relocatable = 0; adsp_load_image(&c.a, &f, 1); check_loaded(&f);
			free((void *)f.file); free(f.meta); free(f.to);
		}
	}
	printf("cdsp_start: %u checks passed\n", checks);
	free(m);
	return 0;
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* cc -fsanitize=address,undefined -I. -I../../stage1-kc/native-display test_adsp_start.c ../../stage1-kc/native-display/Qcom{Mdt,Smem,Smp2p,Rpmh,Qmp}.c
 * Arguments (optional): adsp_dtbs.elf qcadsp8380.mbn, to check the placement of real images. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "adsp_start.h"

#define SMEM_BYTES 0x200000u
#define PART 0x10000u
#define ROOM 0x40000u
enum { LITE = 1, FULL = 2 };

static struct machine {
	uint32_t smem[SMEM_BYTES / 4], aoss[256], rsc[0x4000 / 4], ipcc[1024];
	uint8_t db[1024], dtb_file[8192], main_file[16384];
	uint8_t dtb_meta[ADSP_META_MAX], main_meta[ADSP_META_MAX], dtb_to[ROOM], main_to[ROOM];
	uint32_t in_at, out_at, glink_at, calls[64], ids[64], n;
	int fail_at, never_vote, crash, silent, stale, running, ready_in, qmp_dead, votes_high, metas_synced, loads_synced;
	unsigned waited, aop_told;
} *m;

static void put32(uint32_t at, uint32_t v) { m->smem[at / 4] = v; }

static uint32_t item(uint32_t *at, uint16_t id, uint32_t bytes)
{
	uint32_t e = PART + *at;

	put32(e, 0xa5a5u | (uint32_t)id << 16);
	put32(e + 4, bytes);
	*at += 16 + bytes;
	return e + 16;
}

static void smp2p(uint32_t at, uint16_t me, uint16_t you, const char *name, uint32_t value)
{
	put32(at, QCOM_SMP2P_MAGIC);
	put32(at + 4, 1 | 1 << 8);
	put32(at + 8, me | (uint32_t)you << 16);
	put32(at + 12, 16 | 1 << 16);
	strcpy((char *)m->smem + at + 20, name);
	put32(at + 36, value);
}

static uint64_t image(uint8_t *f, uint64_t base, int segments)
{
	uint64_t at = 0x1000, w;
	int i;

	memcpy(f, "\177ELF\2\1\1", 7);
	w = 64; memcpy(f + 32, &w, 8);
	f[54] = 56;
	f[56] = segments + 2;
	for (i = 0; i < segments + 2; i++) {
		uint8_t *p = f + 64 + 56 * i;
		uint32_t type = i < 2 ? 0 : 1, flags = i == 1 ? 2u << 24 : i ? 1u << 27 : 7u << 24;
		uint64_t v[6] = { i ? at : 0, 0, i < 2 ? 0 : base + 0x2000ull * (i - 2), i == 0 ? 64 + 56 * (segments + 2) : i == 1 ? 0x100 : 0x500 + i, 0, 0 };

		v[4] = i < 2 ? v[3] : v[3] + 0x900;
		memcpy(p, &type, 4); memcpy(p + 4, &flags, 4); memcpy(p + 8, v, 48);
		if (i) {
			memset(f + at, 0x10 + i, v[3]);
			at += 0x800;
		}
	}
	return at;
}

static uint32_t *tcs(uint32_t off) { return &m->rsc[(0xd00 + off) / 4]; }

static void delay(void *c, uint32_t us)
{
	QcomRscLayout l = qcom_rsc_layout(m->rsc[0]);
	uint32_t base = l.tcs_stride;

	(void)c;
	m->waited += us;
	assert(m->waited < 60000000u);
	*tcs(l.irq_status) &= ~*tcs(l.irq_clear);
	if ((*tcs(base + l.control) >> 24 & 1) && !m->never_vote) {		/* a triggered request */
		assert(*tcs(0) & 2);
		assert(*tcs(base + l.cmd_addr) == 0x30030 && *tcs(base + l.cmd_stride + l.cmd_addr) == 0x30040);
		m->votes_high = *tcs(base + l.cmd_data) != 0;
		*tcs(l.irq_status) = 2;
	}
	if (m->aoss[0x100 / 4] && !m->qmp_dead) {
		m->aop_told += !strncmp((char *)&m->aoss[0x104 / 4], "{class: image, res: load_state, name: adsp, val: on}", 60);
		m->aoss[0x100 / 4] = 0;
	}
	if (m->running == FULL && m->ready_in && !--m->ready_in) {
		put32(m->in_at + 16, m->smem[(m->in_at + 16) / 4] ^ 1);		/* restart done */
		put32(m->in_at + 36, m->crash ? 1 : 6);
	}
}

static int64_t scm(void *c, uint32_t cmd, uint32_t args, uint64_t a, uint64_t b, uint64_t d, uint64_t *x1)
{
	int lite = a == ADSP_PAS_LITE || a == ADSP_PAS_DTB_LITE;

	(void)c;
	assert(a == ADSP_PAS_FULL || a == ADSP_PAS_DTB || (lite && cmd == QCOM_SCM_PAS_SHUTDOWN));
	assert(m->n < 64);
	m->calls[m->n] = cmd;
	m->ids[m->n++] = (uint32_t)a;
	if ((int)m->n == m->fail_at)
		return -22;
	switch (cmd) {
	case QCOM_SCM_PAS_IS_SUPPORTED: *x1 = 1; return 0;
	case QCOM_SCM_PAS_INIT_IMAGE:
		assert(args == 0x82 && !d && b == (uintptr_t)(a == ADSP_PAS_FULL ? m->main_meta : m->dtb_meta));
		assert(m->metas_synced & (a == ADSP_PAS_FULL ? 1 : 2));
		assert(!memcmp((void *)(uintptr_t)b, "\177ELF", 4) && m->running == LITE);
		return 0;
	case QCOM_SCM_PAS_MEM_SETUP:
		assert(args == 3 && b == (a == ADSP_PAS_FULL ? 0x87e00000u : 0x8b800000u) && d && !(d & 4095) && d <= ROOM && m->running == LITE);
		return 0;
	case QCOM_SCM_PAS_SHUTDOWN:
		if (lite) {
			assert(m->votes_high && m->loads_synced == 3);	/* all prepared, supply held */
			if (a == ADSP_PAS_LITE) { assert(m->running == LITE); m->running = 0; }
		} else if (a == ADSP_PAS_FULL)
			m->running = 0;
		return 0;
	case QCOM_SCM_PAS_AUTH_AND_RESET:
		assert(!m->running && m->votes_high);
		assert(!m->smem[m->glink_at / 4] && !m->smem[m->glink_at / 4 + 3]);
		if (a == ADSP_PAS_FULL) { m->running = FULL; m->ready_in = m->silent ? 0 : 24; }
		return 0;
	}
	assert(0);
	return -1;
}

static void sync_(void *c, const volatile void *at, uint64_t bytes)
{
	const uint8_t *s = (const uint8_t *)m->smem, *p = (const uint8_t *)at;

	(void)c;
	if (p >= s && p < s + SMEM_BYTES) assert(p >= s + PART && bytes <= 0x8000 && p + bytes <= s + PART + 0x8000);
	if (at == m->main_meta && bytes == ADSP_META_MAX) m->metas_synced |= 1;
	if (at == m->dtb_meta && bytes == ADSP_META_MAX) m->metas_synced |= 2;
	if (at == m->main_to && bytes == ROOM) m->loads_synced |= 1;
	if (at == m->dtb_to && bytes == ROOM) m->loads_synced |= 2;
}
static void copy(void *to, const void *from, uint64_t n) { memcpy(to, from, n); }
static void zero(void *to, uint64_t n) { memset(to, 0, n); }

static struct adsp fresh(void)
{
	struct adsp a = { .scm = scm, .delay = delay, .sync = sync_, .copy = copy, .zero = zero };
	uint32_t at = 32, toc = SMEM_BYTES - 0x1000, i;
	uint8_t *e;

	memset(m, 0, sizeof(*m));
	memset(m->main_to, 0xee, ROOM);
	memset(m->dtb_to, 0xee, ROOM);
	put32(toc, 0x434f5424); put32(toc + 4, 1); put32(toc + 8, 1);
	put32(toc + 32, PART); put32(toc + 36, 0x8000); put32(toc + 44, 2u << 16); put32(toc + 48, 128);
	m->glink_at = item(&at, ADSP_ITEM_GLINK, 32);
	m->out_at = item(&at, ADSP_ITEM_OUT, 344);
	m->in_at = item(&at, ADSP_ITEM_IN, 344);
	put32(PART, 0x54525024); put32(PART + 4, 2u << 16); put32(PART + 8, 0x8000); put32(PART + 12, at); put32(PART + 16, 0x8000);
	smp2p(m->out_at, 0, 2, "master-kernel", 0);
	smp2p(m->in_at, 2, 0, "slave-kernel", 6);			/* left by the reduced firmware */
	for (i = 0; i < 4; i++) put32(m->glink_at + 4 * i, 2016);
	m->rsc[0] = 0x30000;
	/* the message box as the boot stages leave it, channel open */
	{
		const uint32_t up = 0xffff, box[16] = { 0x4d41494c, 1, 0, up, up, up, up, 0, 0, up, up, up, up, 0x80, 0x100, 0 };
		for (i = 0; i < 16; i++) m->aoss[i] = box[i];
	}
	*(uint32_t *)(void *)(m->db + 4) = QCOM_CMD_DB_MAGIC;
	m->db[8] = 1; m->db[12] = 48; m->db[14] = 2;
	for (i = 0; i < 2; i++) {
		e = m->db + 144 + 24 * i;
		memcpy(e, i ? "lmx.lvl" : "lcx.lvl", 7);
		e[16] = i ? 0x40 : 0x30; e[18] = 3; e[20] = 8; e[22] = 8 * i;
		e = m->db + 144 + 48 + 8 * i;
		e[0] = 0; e[2] = 16; e[4] = 48; e[6] = i ? 0 : 64;
		if (i) e[6] = 128;
	}
	m->running = LITE;
	a.smem = (volatile uint8_t *)m->smem; a.smem_bytes = SMEM_BYTES;
	a.aoss = m->aoss; a.rsc = m->rsc; a.ipcc = m->ipcc;
	a.cmd_db = m->db; a.cmd_db_bytes = sizeof(m->db);
	a.dtb = (struct adsp_image){ m->dtb_file, image(m->dtb_file, 0x8b800000u, 1), m->dtb_meta, m->dtb_to, 0x8b800000u, ROOM, { 0 } };
	a.main = (struct adsp_image){ m->main_file, image(m->main_file, 0x87e00000u, 4), m->main_meta, m->main_to, 0x87e00000u, ROOM, { 0 } };
	return a;
}

static void check_loaded(const struct adsp_image *i)
{
	unsigned n, k;

	for (n = 0; n < i->mdt.count; n++) {
		const QcomMdtSegment *s = &i->mdt.segment[n];
		uint64_t at = s->address - i->mdt.min_address;

		if (!s->load) continue;
		assert(!memcmp(i->to + at, i->file + s->file_offset, s->file_size));
		for (k = s->file_size; k < s->memory_size; k++) assert(!i->to[at + k]);
	}
}

static unsigned checks;
#define OK(x) do { if (!(x)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); exit(1); } checks++; } while (0)

static uint8_t *load(const char *name, uint64_t *size)
{
	FILE *f = fopen(name, "rb");
	uint8_t *b;

	assert(f);
	fseek(f, 0, SEEK_END); *size = ftell(f); rewind(f);
	b = malloc(*size);
	assert(b && fread(b, 1, *size, f) == *size);
	fclose(f);
	return b;
}

#ifndef ADSP_TEST_PARTS	/* test_cdsp_start.c uses what is above */
int main(int argc, char **argv)
{
	struct adsp a;
	int step, prepared;
	unsigned i;

	m = malloc(sizeof(*m));

	a = fresh();
	OK(adsp_prepare(&a) == ADSP_OK && m->running == LITE && !m->votes_high && m->n == 6);
	check_loaded(&a.main); check_loaded(&a.dtb);
	OK(m->smem[m->glink_at / 4] == 2016);
	i = adsp_switch(&a);
	if (i) printf("result %u votes %u high %d qmp %u slave %u ready %u running %d n %u\n", i, a.votes_done, m->votes_high, a.qmp_state, a.slave, a.ready_ms, m->running, m->n);
	OK(i == ADSP_OK && m->running == FULL && !m->votes_high && a.votes_done == 2);
	OK(a.handed_over && a.restart_acks == 1 && a.slave == 6 && a.ready_ms >= 200 && a.ready_ms <= 300 && a.glink[0] == 2016);
	OK(m->smem[m->out_at / 4 + 4] & QCOM_SMP2P_FLAG_RESTART_ACK);
	OK(m->ipcc[3] == (3u << 16 | 2) && m->aop_told == 1);
	{
		static const uint32_t want[][2] = { {7,1},{7,36},{1,36},{2,36},{1,1},{2,1},{6,31},{6,41},{5,36},{5,1} };
		OK(m->n == 10);
		for (i = 0; i < 10; i++) OK(m->calls[i] == want[i][0] && m->ids[i] == want[i][1]);
	}

	/* every TrustZone call refused once */
	for (step = 1; step <= 10; step++) {
		enum adsp_result r;

		a = fresh();
		m->fail_at = step;
		r = adsp_prepare(&a);
		prepared = r == ADSP_OK;
		OK(prepared == (step > 6));
		if (prepared) {
			r = adsp_switch(&a);
			OK(r == (step == 7 ? ADSP_KEPT : step == 8 ? ADSP_OK : step == 9 ? ADSP_AUTH_DTB : ADSP_AUTH));
			OK(a.lite_stopped == (step != 7) && m->running == (step == 7 ? LITE : step == 8 ? FULL : 0));
			OK(step == 8 || a.x0 == -22);
			OK(step != 7 || (m->n == 7 && m->smem[m->glink_at / 4] == 2016));
		} else {
			OK(m->running == LITE && !a.lite_stopped);
			for (i = 0; i < m->n; i++) OK(m->calls[i] != QCOM_SCM_PAS_SHUTDOWN && m->calls[i] != QCOM_SCM_PAS_AUTH_AND_RESET);
		}
		OK(!m->votes_high);
	}

	a = fresh(); m->never_vote = 1;
	OK(adsp_prepare(&a) == ADSP_OK && adsp_switch(&a) == ADSP_VOTE && m->running == LITE && m->n == 6 && m->smem[m->glink_at / 4] == 2016);
	a = fresh(); m->crash = 1;
	OK(adsp_prepare(&a) == ADSP_OK && adsp_switch(&a) == ADSP_CRASHED && !m->running && !m->votes_high);
	a = fresh(); m->silent = 1;					/* the old "ready" is still in the item */
	OK(adsp_prepare(&a) == ADSP_OK);
	put32(m->in_at + 36, 0);
	OK(adsp_switch(&a) == ADSP_SILENT && !m->running && !m->votes_high && m->waited < 10000000u);
	a = fresh(); m->qmp_dead = 1;					/* as under EL1: not fatal */
	OK(adsp_prepare(&a) == ADSP_OK && adsp_switch(&a) == ADSP_OK && !m->aoss[0x100 / 4]);
	a = fresh(); m->rsc[0] = 0x20000;
	OK(adsp_prepare(&a) == ADSP_OK && adsp_switch(&a) == ADSP_OK);
	a = fresh(); put32(m->in_at - 16, 0xa5a5u | 444u << 16);
	OK(adsp_prepare(&a) == ADSP_NO_SMEM && !m->n);
	a = fresh(); m->db[144] = 'x';
	OK(adsp_prepare(&a) == ADSP_NO_RAILS && !m->n);

	/* cut and damaged files never reach TrustZone half checked, and never write outside the carveout */
	for (i = 0; i < a.main.size; i += 7) {
		struct adsp_image cut;
		uint8_t *exact = malloc(i ? i : 1);

		if (!(i % 700)) a = fresh();
		memcpy(exact, m->main_file, i);
		cut = a.main; cut.file = exact; cut.size = i;
		OK(!adsp_check_image(&a, &cut) || i >= 0x3000);
		free(exact);
	}
	srand(1);
	for (i = 0; i < 20000; i++) {
		if (!(i % 500)) a = fresh();
		image(m->main_file, 0x87e00000u, 4);
		for (step = 0; step < 3; step++) m->main_file[rand() % 400] = rand();
		if (adsp_check_image(&a, &a.main)) { m->metas_synced = 3; adsp_load_image(&a, &a.main, ADSP_PAS_FULL); checks++; m->n = 0; }
	}

	if (argc == 3) {
		static const uint64_t room[2] = { 0x80000, 0x3a00000 }, phys[2] = { 0x8b800000u, 0x87e00000u };

		for (i = 0; i < 2; i++) {
			struct adsp_image r = { 0 };

			r.file = load(argv[1 + i], &r.size);
			r.meta = malloc(ADSP_META_MAX);
			r.to = malloc(room[i]);
			r.phys = phys[i]; r.room = room[i];
			OK(adsp_check_image(&a, &r));
			printf("%s: %u segments, span %#llx of %#llx, metadata %llu, relocatable %d\n", argv[1 + i], r.mdt.count,
			       (unsigned long long)qcom_mdt_span(&r.mdt), (unsigned long long)room[i],
			       (unsigned long long)qcom_mdt_metadata_size(&r.mdt), r.mdt.relocatable);
			r.mdt.relocatable = 0; adsp_load_image(&a, &r, 1); check_loaded(&r);
			free((void *)r.file); free(r.meta); free(r.to);
		}
	}
	printf("adsp_start: %u checks passed\n", checks);
	free(m);
	return 0;
}
#endif

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Replaces the reduced audio DSP firmware that UEFI runs by the full one, before the switch to EL2: TrustZone starts no DSP for an
 * EL2 system. The steps and their order are the ones native-display/X1EAdspPas.h takes under EL1 (measured there on a 83ED).
 *
 * adsp_prepare() authenticates and loads both images while the reduced firmware keeps running, so every failure up to its end leaves
 * the machine as it was. adsp_switch() stops the reduced firmware and starts the full one.
 *
 * No hardware access of its own: the caller supplies the mappings and the calls, which is also what test_adsp_start.c does.
 */
#ifndef ADSP_START_H
#define ADSP_START_H
#include <stddef.h>
#include <stdint.h>
#include "QcomMdt.h"
#include "QcomQmp.h"
#include "QcomRpmh.h"
#include "QcomScm.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"

enum { ADSP_PAS_FULL = 1, ADSP_PAS_DTB = 36, ADSP_PAS_LITE = 31, ADSP_PAS_DTB_LITE = 41 };
enum { ADSP_PID = 2, ADSP_ITEM_OUT = 429, ADSP_ITEM_IN = 443, ADSP_ITEM_GLINK = 478 };
enum { ADSP_FATAL = 1, ADSP_READY = 2, ADSP_HANDOVER = 4 };	/* "slave-kernel" bits */
enum { ADSP_TCS_BLOCK = 0xd00, ADSP_TCS = 1, ADSP_META_MAX = 256 * 1024 };

enum adsp_result {
	ADSP_OK = 0,
	/* the reduced firmware still runs */
	ADSP_BAD_IMAGE, ADSP_NO_PAS, ADSP_INIT_DTB, ADSP_SETUP_DTB, ADSP_INIT, ADSP_SETUP, ADSP_NO_SMEM, ADSP_NO_RAILS, ADSP_VOTE,
	ADSP_KEPT,
	/* no DSP runs */
	ADSP_AUTH_DTB, ADSP_AUTH, ADSP_CRASHED, ADSP_SILENT,
};

struct adsp_image {
	const uint8_t *file;
	uint64_t size;
	uint8_t *meta;		/* ADSP_META_MAX bytes, page aligned, physical address = pointer */
	uint8_t *to;		/* the carveout */
	uint64_t phys, room;
	QcomMdtImage mdt;
};

struct adsp {
	void *ctx;
	int64_t (*scm)(void *ctx, uint32_t cmd, uint32_t args, uint64_t a, uint64_t b, uint64_t c, uint64_t *x1);
	void (*delay)(void *ctx, uint32_t us);
	/* writes back and drops cached lines; for memory TrustZone or the DSP looks at */
	void (*sync)(void *ctx, const volatile void *at, uint64_t bytes);
	/* optional: what comes next, and how the last TrustZone call ended (text NULL) */
	void (*tell)(void *ctx, const char *text, uint32_t cmd, uint32_t id);
	void (*copy)(void *to, const void *from, uint64_t bytes);
	void (*zero)(void *to, uint64_t bytes);
	volatile uint8_t *smem;
	uint32_t smem_bytes;
	volatile uint32_t *aoss, *rsc, *ipcc;
	const uint8_t *cmd_db;	/* an ordinary copy */
	uint32_t cmd_db_bytes;
	struct adsp_image dtb, main;
	/* results */
	int64_t x0;
	uint64_t x1;
	uint32_t lcx, lmx, lcx_level, lmx_level, votes_done, qmp_state, slave, ready_ms, restart_acks;
	uint32_t glink[4];
	uint8_t handed_over, lite_stopped;
};

static inline int adsp_file_read(void *context, uint64_t offset, void *to, size_t length)
{
	const struct adsp *a = ((void **)context)[0];
	const struct adsp_image *i = ((void **)context)[1];

	if (offset > i->size || length > i->size - offset)
		return -1;
	a->copy(to, i->file + offset, length);
	return 0;
}

static inline int adsp_pas(struct adsp *a, uint32_t cmd, uint32_t args, uint32_t id, uint64_t b, uint64_t c)
{
	a->x1 = 0;
	if (a->tell)
		a->tell(a->ctx, "TrustZone", cmd, id);
	a->x0 = a->scm(a->ctx, cmd, args, id, b, c, &a->x1);
	if (a->tell)
		a->tell(a->ctx, NULL, cmd, id);
	return a->x0 == 0 && a->x1 == 0;
}

static inline int adsp_simple(struct adsp *a, uint32_t cmd, uint32_t id)
{
	return adsp_pas(a, cmd, qcom_scm_args(1, 0, 0, 0), id, 0, 0);
}

/* Everything that can be wrong with a file, before TrustZone hears of it. */
static inline int adsp_check_image(struct adsp *a, struct adsp_image *i)
{
	void *context[2] = { a, i };
	uint64_t at, meta;
	unsigned n;

	if (qcom_mdt_parse(&i->mdt, i->size, adsp_file_read, context))
		return 0;
	meta = qcom_mdt_metadata_size(&i->mdt);
	if (!meta || meta > ADSP_META_MAX || qcom_mdt_span(&i->mdt) > i->room || !qcom_mdt_span(&i->mdt) ||
	    (i->mdt.min_address & 4095))
		return 0;
	for (n = 0; n < i->mdt.count; n++) {
		const QcomMdtSegment *s = &i->mdt.segment[n];

		if (!s->load)
			continue;
		if (s->file_size > s->memory_size || s->file_offset > i->size || s->file_size > i->size - s->file_offset ||
		    qcom_mdt_place(&i->mdt, n, i->phys, i->room, &at) || at > i->room || s->memory_size > i->room - at)
			return 0;
	}
	a->zero(i->meta, ADSP_META_MAX);
	return !qcom_mdt_metadata(&i->mdt, adsp_file_read, context, i->meta, ADSP_META_MAX);
}

static inline int adsp_init_image(struct adsp *a, struct adsp_image *i, uint32_t id)
{
	a->sync(a->ctx, i->meta, ADSP_META_MAX);
	return adsp_pas(a, QCOM_SCM_PAS_INIT_IMAGE, qcom_scm_args(2, QCOM_SCM_VAL, QCOM_SCM_RW, 0), id, (uintptr_t)i->meta, 0);
}

static inline int adsp_load_image(struct adsp *a, struct adsp_image *i, uint32_t id)
{
	uint64_t at;
	unsigned n;

	if (i->mdt.relocatable && !adsp_pas(a, QCOM_SCM_PAS_MEM_SETUP, qcom_scm_args(3, 0, 0, 0), id, i->phys, qcom_mdt_span(&i->mdt)))
		return 0;
	if (a->tell)
		a->tell(a->ctx, "copying", 0, id);
	for (n = 0; n < i->mdt.count; n++) {
		const QcomMdtSegment *s = &i->mdt.segment[n];

		if (!s->load || qcom_mdt_place(&i->mdt, n, i->phys, i->room, &at))
			continue;
		a->copy(i->to + at, i->file + s->file_offset, s->file_size);
		a->zero(i->to + at + s->file_size, s->memory_size - s->file_size);
	}
	a->sync(a->ctx, i->to, i->room);
	return 1;
}

static inline volatile uint32_t *dsp_item(struct adsp *a, uint16_t pid, uint16_t id, uint32_t bytes)
{
	QcomSmem smem = { a->smem, a->smem_bytes };
	QcomSmemPartition part;
	uint32_t at, size;

	if (qcom_smem_partition(&smem, QCOM_SMEM_HOST_APPS, pid, &part) || qcom_smem_find(&smem, &part, id, &at, &size) ||
	    size < bytes || (at & 3))
		return NULL;
	return (volatile uint32_t *)(a->smem + at);
}

static inline volatile uint32_t *adsp_item(struct adsp *a, uint16_t id, uint32_t bytes)
{
	return dsp_item(a, ADSP_PID, id, bytes);
}

static inline enum adsp_result adsp_prepare(struct adsp *a)
{
	QcomRpmhResource lcx, lmx;
	enum adsp_result r;

	if (!adsp_check_image(a, &a->dtb) || !adsp_check_image(a, &a->main))
		return ADSP_BAD_IMAGE;
	if (a->tell)
		a->tell(a->ctx, "files are fine, looking at shared memory", 0, 0);
	if (!adsp_item(a, ADSP_ITEM_OUT, QCOM_SMP2P_ITEM_BYTES) || !adsp_item(a, ADSP_ITEM_IN, QCOM_SMP2P_ITEM_BYTES) ||
	    !adsp_item(a, ADSP_ITEM_GLINK, 16))
		return ADSP_NO_SMEM;
	if (qcom_cmd_db_find(a->cmd_db, a->cmd_db_bytes, "lcx.lvl", &lcx) || qcom_cmd_db_find(a->cmd_db, a->cmd_db_bytes, "lmx.lvl", &lmx) ||
	    qcom_rpmh_level_index(&lcx, ~0u, &a->lcx_level) || qcom_rpmh_level_index(&lmx, ~0u, &a->lmx_level))
		return ADSP_NO_RAILS;
	a->lcx = lcx.address;
	a->lmx = lmx.address;
	/* x1 = 1: this service knows the processor */
	adsp_simple(a, QCOM_SCM_PAS_IS_SUPPORTED, ADSP_PAS_FULL);
	if (a->x0 || a->x1 != 1)
		return ADSP_NO_PAS;
	adsp_simple(a, QCOM_SCM_PAS_IS_SUPPORTED, ADSP_PAS_DTB);
	if (a->x0 || a->x1 != 1)
		return ADSP_NO_PAS;

	if (!adsp_init_image(a, &a->dtb, ADSP_PAS_DTB))
		return ADSP_INIT_DTB;
	r = ADSP_SETUP_DTB;
	if (adsp_load_image(a, &a->dtb, ADSP_PAS_DTB)) {
		r = ADSP_INIT;
		if (adsp_init_image(a, &a->main, ADSP_PAS_FULL)) {
			if (adsp_load_image(a, &a->main, ADSP_PAS_FULL))
				return ADSP_OK;
			r = ADSP_SETUP;
		}
	}
	return r;
}

/* Up to four requests to the power controller in one go. Each replaces what was asked of that address before. */
static inline int dsp_vote(struct adsp *a, const uint32_t *address, const uint32_t *value, unsigned count)
{
	const QcomRscLayout l = qcom_rsc_layout(a->rsc[0]);
	volatile uint32_t *tcs = a->rsc + ADSP_TCS_BLOCK / 4;
	const uint32_t bit = 1u << ADSP_TCS;
	QcomRpmhWrite w[18];
	unsigned i, n = qcom_rpmh_active_request(&l, ADSP_TCS, address, value, count, w, 18);
	int done = 0;

	if (!n)
		return 0;
	tcs[0] |= bit;		/* without it the done bit is not latched */
	tcs[l.irq_clear / 4] = bit;
	for (i = 0; i < n; i++)
		tcs[w[i].offset / 4] = w[i].value;
	for (i = 0; i < 200 && !done; i++) {
		a->delay(a->ctx, 500);	/* first: the done bit of the vote before must be gone */
		done = !!(tcs[l.irq_status / 4] & bit);
	}
	n = qcom_rpmh_finish(&l, ADSP_TCS, w, 18);
	for (i = 0; i < n; i++)
		tcs[w[i].offset / 4] = w[i].value;
	a->votes_done += done;
	return done;
}

/* Keeps the DSP's supply up while no firmware asks for it. Level 0 gives the vote back. */
static inline int adsp_vote(struct adsp *a, uint32_t lcx, uint32_t lmx)
{
	const uint32_t address[2] = { a->lcx, a->lmx }, value[2] = { lcx, lmx };

	return dsp_vote(a, address, value, 2);
}

static inline void adsp_ring(struct adsp *a, uint32_t client, uint32_t signal)
{
	a->ipcc[QCOM_IPCC_SEND / 4] = qcom_ipcc_id(client, signal);
}

static inline void adsp_ring_aop(void *context)
{
	adsp_ring(context, QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP);
}

/* Tells the always-on processor whether a DSP is wanted. Not fatal under EL1 either. */
static inline void dsp_tell_aop(struct adsp *a, const char *message)
{
	QcomQmp q;
	unsigned t;

	qcom_qmp_init(&q, a->aoss, 0x400, adsp_ring_aop, a);
	for (t = 0; t < 200 && qcom_qmp_step(&q) > 0 && q.state != QcomQmpOpen; t++)
		a->delay(a->ctx, 5000);
	if (q.state == QcomQmpOpen && qcom_qmp_send(&q, message) == QcomQmpSending) {
		for (t = 0; t < 200 && qcom_qmp_step(&q) != QcomQmpOpen; t++)
			a->delay(a->ctx, 5000);
		if (q.state != QcomQmpOpen)
			qcom_qmp_abandon(&q);
	}
	a->qmp_state = (uint32_t)q.state;
}

static inline void adsp_tell_aop(struct adsp *a)
{
	dsp_tell_aop(a, "{class: image, res: load_state, name: adsp, val: on}");
}

static inline enum adsp_result adsp_stop(struct adsp *a, enum adsp_result r)
{
	int64_t x0 = a->x0;
	uint64_t x1 = a->x1;

	adsp_simple(a, QCOM_SCM_PAS_SHUTDOWN, ADSP_PAS_FULL);
	adsp_simple(a, QCOM_SCM_PAS_SHUTDOWN, ADSP_PAS_DTB);
	adsp_vote(a, 0, 0);
	a->x0 = x0;
	a->x1 = x1;
	return r;
}

/* Only after adsp_prepare() returned ADSP_OK, and with nobody left who talks to the reduced firmware. */
static inline enum adsp_result adsp_switch(struct adsp *a)
{
	volatile uint32_t *glink;
	uint32_t value = 0, changed = 0, acked, flags, t;
	QcomSmp2p p = { 0 };
	int moved = 0;

	/* Only the items used here are ever synced: other partitions belong to other processors and are protected from this one. */
	p.out = adsp_item(a, ADSP_ITEM_OUT, QCOM_SMP2P_ITEM_BYTES);
	p.in = adsp_item(a, ADSP_ITEM_IN, QCOM_SMP2P_ITEM_BYTES);
	glink = adsp_item(a, ADSP_ITEM_GLINK, 16);
	if (!p.out || !p.in || !glink)
		return ADSP_NO_SMEM;
	a->sync(a->ctx, p.in, QCOM_SMP2P_ITEM_BYTES);
	p.remote_pid = ADSP_PID;
	p.ssr_acked = !!(p.out[4] & QCOM_SMP2P_FLAG_RESTART_ACK);
	if (a->tell)
		a->tell(a->ctx, "always-on processor", 0, 0);
	adsp_tell_aop(a);
	if (a->tell)
		a->tell(a->ctx, "supply", 0, 0);
	if (!adsp_vote(a, a->lcx_level, a->lmx_level)) {
		adsp_vote(a, 0, 0);
		return ADSP_VOTE;
	}
	if (qcom_smp2p_service(&p, "slave-kernel", &value, &changed)) {
		a->sync(a->ctx, p.out, QCOM_SMP2P_ITEM_BYTES);
		adsp_ring(a, QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P);
	}

	if (!adsp_simple(a, QCOM_SCM_PAS_SHUTDOWN, ADSP_PAS_LITE)) {
		adsp_vote(a, 0, 0);
		return ADSP_KEPT;
	}
	adsp_simple(a, QCOM_SCM_PAS_SHUTDOWN, ADSP_PAS_DTB_LITE);
	a->lite_stopped = 1;
	a->delay(a->ctx, 20000);

	/* the old firmware's messages must not reach the new one */
	a->sync(a->ctx, glink, 16);
	for (t = 0; t < 4; t++) {
		a->glink[t] = glink[t];
		glink[t] = 0;
	}
	a->sync(a->ctx, glink, 16);

	if (!adsp_simple(a, QCOM_SCM_PAS_AUTH_AND_RESET, ADSP_PAS_DTB))
		return adsp_stop(a, ADSP_AUTH_DTB);
	if (!adsp_simple(a, QCOM_SCM_PAS_AUTH_AND_RESET, ADSP_PAS_FULL))
		return adsp_stop(a, ADSP_AUTH);

	acked = p.ssr_acked;
	flags = p.in[4];
	for (t = 0; t < 600; t++) {
		a->sync(a->ctx, p.in, QCOM_SMP2P_ITEM_BYTES);
		if (qcom_smp2p_service(&p, "slave-kernel", &value, &changed)) {
			a->sync(a->ctx, p.out, QCOM_SMP2P_ITEM_BYTES);
			adsp_ring(a, QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P);
			if (p.ssr_acked != acked) {
				acked = p.ssr_acked;
				a->restart_acks++;
				moved = 1;
			}
		}
		if (changed || p.in[4] != flags)
			moved = 1;
		flags = p.in[4];
		a->slave = value;
		a->ready_ms = t * 10;
		/* the bits of the old firmware stay in the item until the new one writes it */
		if (moved || t >= 100) {
			if (value & ADSP_FATAL)
				return adsp_stop(a, ADSP_CRASHED);
			if ((value & ADSP_HANDOVER) && !a->handed_over) {
				a->handed_over = 1;
				adsp_vote(a, 0, 0);
			}
			if ((value & ADSP_READY) && (a->handed_over || t >= 180)) {
				if (!a->handed_over)
					adsp_vote(a, 0, 0);
				return ADSP_OK;
			}
		}
		a->delay(a->ctx, 10000);
	}
	return adsp_stop(a, ADSP_SILENT);
}

static inline const char *adsp_result_text(enum adsp_result r)
{
	static const char *const t[] = {
		"ok", "firmware file does not fit", "TrustZone does not know the DSP", "device tree image refused", "device tree memory refused",
		"firmware image refused", "firmware memory refused", "shared memory items missing", "supply rails not found",
		"supply vote not answered", "reduced firmware does not stop", "device tree not authenticated", "firmware not authenticated", "firmware crashed", "firmware silent",
	};
	return t[r];
}
#endif

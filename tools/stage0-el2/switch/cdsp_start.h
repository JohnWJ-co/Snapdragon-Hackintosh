/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Starts the compute DSP (the NPU) before the switch to EL2: TrustZone starts no DSP for an EL2 system. Unlike the audio DSP it is not
 * running when UEFI hands over, so nothing has to be stopped, and a failure leaves it off as UEFI does. Numbers and order are those of
 * native-cdsp/X1ECdspPas.h (measured under EL1 on a 83ED), but both images are authenticated and loaded while UEFI still runs.
 *
 * cdsp_prepare() makes the shared memory items and loads the images. cdsp_switch() powers the DSP, starts it and waits until it is up.
 * The kernel takes it over from there: it finds "ready" in the shared memory item and opens the message channel.
 *
 * CX, MXC and XO stay voted for: the screen lives on them, and nobody else asks for them until the kernel's drivers do.
 */
#ifndef CDSP_START_H
#define CDSP_START_H
#include "adsp_start.h"

enum { CDSP_PAS = 18, CDSP_PAS_DTB = 37, CDSP_PID = 5, CDSP_IPCC_CLIENT = 6 };
enum { CDSP_ITEM_IN = 94, CDSP_ITEM_OUT = 432, CDSP_ITEM_GLINK = 478, CDSP_ITEM_TX = 479, CDSP_TX_BYTES = 16384 };
enum { CDSP_CX, CDSP_MXC, CDSP_NSP, CDSP_CO0, CDSP_XO, CDSP_VOTES };
enum { CDSP_BUS_ON = 0x6fffffff, CDSP_BUS_OFF = 0x40000000, CDSP_XO_ON = 3 };

enum cdsp_result {
	CDSP_OK = 0, CDSP_BAD_IMAGE, CDSP_NO_RAILS, CDSP_NO_SMEM, CDSP_NO_PAS, CDSP_INIT_DTB, CDSP_SETUP_DTB, CDSP_INIT, CDSP_SETUP,
	CDSP_VOTE, CDSP_AUTH_DTB, CDSP_AUTH, CDSP_CRASHED, CDSP_SILENT,
};

struct cdsp {
	struct adsp a;			/* the caller's functions and mappings, the two images, the results */
	volatile uint32_t *mutex;	/* the hardware lock of the shared memory directory */
	uint32_t address[CDSP_VOTES], level[CDSP_VOTES];
	uint32_t flags;			/* of an inbound item that was there before */
	uint8_t stale;
};

static inline int cdsp_lock(struct cdsp *c)
{
	unsigned t;

	for (t = 0; t < 1000; t++) {
		*c->mutex = 1;
		c->a.sync(c->a.ctx, c->mutex, 4);
		if (*c->mutex == 1)
			return 1;
		c->a.delay(c->a.ctx, 10);
	}
	return 0;
}

/* UEFI makes none of these. Whatever an item held before is not for this firmware. */
static inline int cdsp_mailbox(struct cdsp *c)
{
	static const struct { uint16_t id; uint32_t bytes; } want[] = {
		{ CDSP_ITEM_OUT, QCOM_SMP2P_ITEM_BYTES }, { CDSP_ITEM_GLINK, 16 }, { CDSP_ITEM_TX, CDSP_TX_BYTES },
	};
	struct adsp *a = &c->a;
	QcomSmem smem = { a->smem, a->smem_bytes };
	QcomSmemPartition part;
	QcomSmp2p p = { 0 };
	volatile uint32_t *item;
	unsigned i, ok = 1;
	int rc;

	if (qcom_smem_partition(&smem, QCOM_SMEM_HOST_APPS, CDSP_PID, &part) || !cdsp_lock(c))
		return 0;
	for (i = 0; i < 3 && ok; i++) {
		rc = qcom_smem_alloc(&smem, &part, want[i].id, want[i].bytes);
		ok = (!rc || rc == QcomSmemExists) && dsp_item(a, CDSP_PID, want[i].id, want[i].bytes);
	}
	*c->mutex = 0;
	a->sync(a->ctx, c->mutex, 4);
	if (!ok)
		return 0;
	item = dsp_item(a, CDSP_PID, CDSP_ITEM_GLINK, 16);
	for (i = 0; i < 4; i++)
		item[i] = 0;
	a->sync(a->ctx, item, 16);
	item = dsp_item(a, CDSP_PID, CDSP_ITEM_OUT, QCOM_SMP2P_ITEM_BYTES);
	qcom_smp2p_init_out(&p, item, 0, CDSP_PID);
	qcom_smp2p_add_entry(&p, "master-kernel");
	a->sync(a->ctx, item, QCOM_SMP2P_ITEM_BYTES);
	item = dsp_item(a, CDSP_PID, CDSP_ITEM_IN, QCOM_SMP2P_ITEM_BYTES);
	c->stale = item != NULL;
	c->flags = item ? item[4] : 0;
	return 1;
}

static inline int cdsp_rails(struct cdsp *c)
{
	static const char *const name[CDSP_VOTES] = { "cx.lvl", "mxc.lvl", "nsp.lvl", "CO0", "xo.lvl" };
	QcomRpmhResource r;
	unsigned i;

	for (i = 0; i < CDSP_VOTES; i++) {
		if (qcom_cmd_db_find(c->a.cmd_db, c->a.cmd_db_bytes, name[i], &r) || !r.address)
			return 0;
		c->address[i] = r.address;
		c->level[i] = i == CDSP_CO0 ? CDSP_BUS_ON : CDSP_XO_ON;
		if (i <= CDSP_NSP && (qcom_rpmh_level_index(&r, ~0u, &c->level[i]) || !c->level[i]))
			return 0;
	}
	return 1;
}

static inline enum cdsp_result cdsp_prepare(struct cdsp *c)
{
	struct adsp *a = &c->a;

	if (!adsp_check_image(a, &a->dtb) || !adsp_check_image(a, &a->main))
		return CDSP_BAD_IMAGE;
	if (!cdsp_rails(c))
		return CDSP_NO_RAILS;
	if (a->tell)
		a->tell(a->ctx, "files are fine, making the shared memory items", 0, 0);
	if (!cdsp_mailbox(c))
		return CDSP_NO_SMEM;
	adsp_simple(a, QCOM_SCM_PAS_IS_SUPPORTED, CDSP_PAS);
	if (a->x0 || a->x1 != 1)
		return CDSP_NO_PAS;
	adsp_simple(a, QCOM_SCM_PAS_IS_SUPPORTED, CDSP_PAS_DTB);
	if (a->x0 || a->x1 != 1)
		return CDSP_NO_PAS;
	if (!adsp_init_image(a, &a->dtb, CDSP_PAS_DTB))
		return CDSP_INIT_DTB;
	if (!adsp_load_image(a, &a->dtb, CDSP_PAS_DTB))
		return CDSP_SETUP_DTB;
	if (!adsp_init_image(a, &a->main, CDSP_PAS))
		return CDSP_INIT;
	return adsp_load_image(a, &a->main, CDSP_PAS) ? CDSP_OK : CDSP_SETUP;
}

/* What only this DSP uses. It votes for itself from "handover" on. */
static inline void cdsp_give_back(struct cdsp *c)
{
	const uint32_t address[2] = { c->address[CDSP_NSP], c->address[CDSP_CO0] }, value[2] = { 0, CDSP_BUS_OFF };

	dsp_vote(&c->a, address, value, 2);
}

static inline enum cdsp_result cdsp_stop(struct cdsp *c, enum cdsp_result r)
{
	int64_t x0 = c->a.x0;
	uint64_t x1 = c->a.x1;

	adsp_simple(&c->a, QCOM_SCM_PAS_SHUTDOWN, CDSP_PAS);
	adsp_simple(&c->a, QCOM_SCM_PAS_SHUTDOWN, CDSP_PAS_DTB);
	cdsp_give_back(c);
	dsp_tell_aop(&c->a, "{class: image, res: load_state, name: cdsp, val: off}");
	c->a.x0 = x0;
	c->a.x1 = x1;
	return r;
}

/* Only after cdsp_prepare() returned CDSP_OK. */
static inline enum cdsp_result cdsp_switch(struct cdsp *c)
{
	struct adsp *a = &c->a;
	uint32_t value = 0, changed = 0, t;
	QcomSmp2p p = { 0 };
	int fresh = !c->stale;

	p.out = dsp_item(a, CDSP_PID, CDSP_ITEM_OUT, QCOM_SMP2P_ITEM_BYTES);
	p.remote_pid = CDSP_PID;
	if (!p.out)
		return CDSP_NO_SMEM;
	adsp_ring(a, CDSP_IPCC_CLIENT, QCOM_IPCC_SIGNAL_SMP2P);
	if (a->tell)
		a->tell(a->ctx, "supply", 0, 0);
	if (!dsp_vote(a, &c->address[CDSP_CO0], &c->level[CDSP_CO0], 2)) {
		cdsp_give_back(c);
		return CDSP_VOTE;
	}
	dsp_tell_aop(a, "{class: image, res: load_state, name: cdsp, val: on}");
	if (!dsp_vote(a, c->address, c->level, 3)) {
		cdsp_give_back(c);
		dsp_tell_aop(a, "{class: image, res: load_state, name: cdsp, val: off}");
		return CDSP_VOTE;
	}

	if (!adsp_simple(a, QCOM_SCM_PAS_AUTH_AND_RESET, CDSP_PAS_DTB))
		return cdsp_stop(c, CDSP_AUTH_DTB);
	if (!adsp_simple(a, QCOM_SCM_PAS_AUTH_AND_RESET, CDSP_PAS))
		return cdsp_stop(c, CDSP_AUTH);

	for (t = 0; t < 600; t++) {
		if (!p.in)
			p.in = dsp_item(a, CDSP_PID, CDSP_ITEM_IN, QCOM_SMP2P_ITEM_BYTES);
		if (p.in) {
			a->sync(a->ctx, p.in, QCOM_SMP2P_ITEM_BYTES);
			fresh |= p.in[4] != c->flags || t >= 100;
		}
		/* the bits of a firmware before this one stay in the item until this one writes it */
		if (p.in && fresh) {
			if (qcom_smp2p_service(&p, "slave-kernel", &value, &changed)) {
				a->sync(a->ctx, p.out, QCOM_SMP2P_ITEM_BYTES);
				adsp_ring(a, CDSP_IPCC_CLIENT, QCOM_IPCC_SIGNAL_SMP2P);
				a->restart_acks += p.ssr_acked;
			}
			a->slave = value;
			a->ready_ms = t * 10;
			if (value & ADSP_FATAL)
				return cdsp_stop(c, CDSP_CRASHED);
			if ((value & ADSP_HANDOVER) && !a->handed_over) {
				a->handed_over = 1;
				cdsp_give_back(c);
			}
			if ((value & ADSP_READY) && (a->handed_over || t >= 180)) {
				if (!a->handed_over)
					cdsp_give_back(c);
				return CDSP_OK;
			}
		}
		a->delay(a->ctx, 10000);
	}
	return cdsp_stop(c, CDSP_SILENT);
}

static inline const char *cdsp_result_text(enum cdsp_result r)
{
	static const char *const t[] = {
		"ok", "firmware file does not fit", "supply not found", "shared memory items cannot be made", "TrustZone does not know the DSP",
		"device tree image refused", "device tree memory refused", "firmware image refused", "firmware memory refused",
		"supply vote not answered", "device tree not authenticated", "firmware not authenticated", "firmware crashed", "firmware silent",
	};
	return t[r];
}
#endif

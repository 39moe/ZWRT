/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __ZX279133_TDM_H
#define __ZX279133_TDM_H

#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/reset.h>
#include <linux/spinlock.h>
#include <sound/pcm.h>

#define ZX_TDM_GROUPS		80
#define ZX_TDM_PERIOD_BYTES	(ZX_TDM_GROUPS * 8)
#define ZX_TDM_STRIDE		(ZX_TDM_PERIOD_BYTES + 32)
#define ZX_TDM_SLOTS		4
#define ZX_TDM_RING_BYTES	(ZX_TDM_STRIDE * ZX_TDM_SLOTS)
#define ZX_TDM_DMA_BYTES	(2 * ZX_TDM_RING_BYTES)

struct zx_tdm_stream {
	struct snd_pcm_substream *substream;
	snd_pcm_uframes_t pos;
	snd_pcm_uframes_t queued;
	unsigned int next;
	unsigned int valid;
};

struct zx_tdm {
	struct regmap *map;
	struct clk *clk;
	struct regmap_field *mode; /* Optional PCM pin routing */
	u32 mode_val;
	struct reset_control_bulk_data resets[3];
	int irq;
	struct mutex power_lock; /* Clock, resets and open count */
	unsigned int users;
	struct notifier_block pll_nb;
	spinlock_t lock; /* DMA state shared by trigger and IRQ */
	struct zx_tdm_stream stream[2];
	u8 *area;
	dma_addr_t dma;
	bool running;
};

/* The caller serializes ring changes with the interrupt handler. */
int zx_tdm_start(struct zx_tdm *tdm, struct snd_pcm_substream *substream);
void zx_tdm_stop(struct zx_tdm *tdm, int dir);
int zx_tdm_service(struct zx_tdm *tdm, unsigned int *elapsed);
int zx_tdm_constraints(struct snd_pcm_runtime *runtime);
int zx_tdm_route(struct zx_tdm *tdm);
int zx_tdm_reset(struct zx_tdm *tdm);
unsigned long zx_tdm_pll_rate(void);

#endif

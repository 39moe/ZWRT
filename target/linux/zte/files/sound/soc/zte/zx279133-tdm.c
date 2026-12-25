// SPDX-License-Identifier: GPL-2.0-only

#include <kunit/static_stub.h>
#include <linux/clk.h>
#include <linux/clk/zx279133-pll.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/unaligned.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#include "zx279133-tdm.h"

#define ZX_TDM_FRAME		0x04
#define ZX_TDM_TIMING		0x08
#define ZX_TDM_TX_FIFO		0x0c
#define ZX_TDM_RX_FIFO		0x10
#define ZX_TDM_IRQ_ENABLE	0x1c
#define ZX_TDM_IRQ_STATUS	0x20
#define ZX_TDM_TX_DONE		BIT(9)
#define ZX_TDM_RX_DONE		BIT(10)
#define ZX_TDM_ERRORS		0x19cc
#define ZX_TDM_IRQS		GENMASK(12, 6)
#define ZX_TDM_MASK(n)		(0x44 + (n) * 4)
#define ZX_TDM_CTRL		0x54
#define ZX_TDM_RUN		GENMASK(2, 0)
#define ZX_TDM_TX_ADDR		0x58
#define ZX_TDM_TX_LEN		0x5c
#define ZX_TDM_TX_CMD		0x60
#define ZX_TDM_RX_ADDR		0x64
#define ZX_TDM_RX_LEN		0x68
#define ZX_TDM_RX_CMD		0x6c
#define ZX_TDM_SUBMIT		BIT(0)
#define ZX_TDM_BUSY		BIT(2)

#define ZX_TDM_BCLK_RATE	2048000
#define ZX_TDM_PCM_FRAME	0x200f83
#define ZX_TDM_PCM_TIMING	0x10001
#define ZX_TDM_PCM_SLOTS	0x000f000f
#define ZX_TDM_FIFO_LEVEL	0x1e

#define ZX_TDM_RATES		(SNDRV_PCM_RATE_8000 | SNDRV_PCM_RATE_16000)
#define ZX_TDM_FORMATS		(SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_A_LAW | \
				 SNDRV_PCM_FMTBIT_MU_LAW)
#define ZX_TDM_MAX_BUFFER	(32 * ZX_TDM_PERIOD_BYTES)

/*
 * Each 8-byte group holds two big-endian samples and, for wideband,
 * a second sample pair. Companded audio uses the first byte of each
 * lane. The last 32 bytes of each DMA slot are outside the transfer.
 */
static void zx_tdm_pack(u8 *dst, const u8 *src, const struct snd_pcm_runtime *rt,
			unsigned int frames)
{
	unsigned int i, ch, step = rt->rate == 16000 ? 4 : 8;

	memset(dst, 0, ZX_TDM_PERIOD_BYTES);
	if (rt->format != SNDRV_PCM_FORMAT_S16_LE) {
		u8 idle = rt->format == SNDRV_PCM_FORMAT_A_LAW ? 0xd5 : 0xff;

		for (i = 0; i < ZX_TDM_GROUPS; i++, dst += 8) {
			dst[0] = i < frames ? *src++ : idle;
			dst[2] = i < frames && rt->channels == 2 ? *src++ : idle;
		}
		return;
	}

	for (i = 0; i < frames; i++, dst += step) {
		for (ch = 0; ch < rt->channels; ch++, src += 2)
			put_unaligned_be16(get_unaligned_le16(src), dst + 2 * ch);
	}
}

static void zx_tdm_unpack(u8 *dst, const u8 *src, const struct snd_pcm_runtime *rt)
{
	unsigned int i, ch, step = rt->rate == 16000 ? 4 : 8;

	for (i = 0; i < rt->period_size; i++, src += step) {
		for (ch = 0; ch < rt->channels; ch++) {
			if (rt->format == SNDRV_PCM_FORMAT_S16_LE) {
				put_unaligned_le16(get_unaligned_be16(src + 2 * ch), dst);
				dst += 2;
			} else {
				*dst++ = src[2 * ch];
			}
		}
	}
}

/*
 * Slots are filled two periods ahead. If the application has not written the
 * next period yet, send silence and leave the position alone, so that data
 * which still arrives in time is not lost. The PCM core stops the stream when
 * the application falls behind. Returns true if the slot holds stream data.
 */
static bool zx_tdm_fill(struct zx_tdm *tdm, u8 *dst)
{
	struct zx_tdm_stream *tx = &tdm->stream[SNDRV_PCM_STREAM_PLAYBACK];
	struct snd_pcm_runtime *rt;
	snd_pcm_sframes_t avail;
	const u8 *src;

	if (!tx->substream) {
		rt = tdm->stream[SNDRV_PCM_STREAM_CAPTURE].substream->runtime;
		zx_tdm_pack(dst, NULL, rt, 0);
		return false;
	}

	rt = tx->substream->runtime;
	avail = READ_ONCE(rt->control->appl_ptr) - tx->queued;
	if (avail < 0)
		avail += rt->boundary;
	if (avail > rt->buffer_size)
		avail = 0;

	/* Only the end of a drained stream may be shorter than a period. */
	if (!avail || (avail < rt->period_size &&
		       READ_ONCE(rt->state) != SNDRV_PCM_STATE_DRAINING)) {
		zx_tdm_pack(dst, NULL, rt, 0);
		return false;
	}

	/* Order buffer reads after the application pointer load. */
	smp_rmb();
	src = rt->dma_area + frames_to_bytes(rt, tx->queued % rt->buffer_size);
	zx_tdm_pack(dst, src, rt, min_t(unsigned long, avail, rt->period_size));
	tx->queued += rt->period_size;
	if (tx->queued == rt->boundary)
		tx->queued = 0;
	return true;
}

static int zx_tdm_submit(struct zx_tdm *tdm, int dir)
{
	struct zx_tdm_stream *s = &tdm->stream[dir];
	bool tx = dir == SNDRV_PCM_STREAM_PLAYBACK;
	unsigned int slot = s->next;
	unsigned int offset = slot * ZX_TDM_STRIDE + (tx ? ZX_TDM_RING_BYTES : 0);
	unsigned int cmd = tx ? ZX_TDM_TX_CMD : ZX_TDM_RX_CMD;
	bool valid = s->substream;
	unsigned int val;
	int ret;

	ret = regmap_read_poll_timeout_atomic(tdm->map, cmd, val,
					      !(val & ZX_TDM_SUBMIT), 1, 100);
	if (ret)
		return ret;

	if (tx)
		valid = zx_tdm_fill(tdm, tdm->area + offset);
	if (valid)
		s->valid |= BIT(slot);

	/* Make the payload visible before submitting its address. */
	dma_wmb();
	regmap_write(tdm->map, tx ? ZX_TDM_TX_ADDR : ZX_TDM_RX_ADDR,
		     lower_32_bits(tdm->dma + offset));
	regmap_write(tdm->map, cmd, val | ZX_TDM_SUBMIT);
	s->next = (slot + 1) % ZX_TDM_SLOTS;
	return 0;
}

static int zx_tdm_prime(struct zx_tdm *tdm)
{
	int ret;

	ret = zx_tdm_submit(tdm, SNDRV_PCM_STREAM_PLAYBACK);
	if (ret)
		return ret;
	return zx_tdm_submit(tdm, SNDRV_PCM_STREAM_CAPTURE);
}

static void zx_tdm_halt(struct zx_tdm *tdm)
{
	unsigned int val;

	regmap_write(tdm->map, ZX_TDM_IRQ_ENABLE, 0);
	regmap_write(tdm->map, ZX_TDM_CTRL, 0);
	/* Let a transfer end if it can. The next start resets the port anyway. */
	regmap_read_poll_timeout_atomic(tdm->map, ZX_TDM_TX_CMD, val,
					!(val & ZX_TDM_BUSY), 1, 100);
	regmap_read_poll_timeout_atomic(tdm->map, ZX_TDM_RX_CMD, val,
					!(val & ZX_TDM_BUSY), 1, 100);
	tdm->running = false;
}

int zx_tdm_start(struct zx_tdm *tdm, struct snd_pcm_substream *substream)
{
	struct zx_tdm_stream *s = &tdm->stream[substream->stream];
	struct regmap *map = tdm->map;
	unsigned int len = ZX_TDM_PERIOD_BYTES / sizeof(u32) - 1;
	int ret;

	if (s->substream)
		return -EBUSY;
	/* The rate can change after prepare. */
	if (zx_tdm_pll_rate() != ZX279133_P1376_STOCK_HZ)
		return -EIO;
	/* The port failed and the other direction has not been stopped yet. */
	if (!tdm->running && tdm->stream[!substream->stream].substream)
		return -EPIPE;
	s->substream = substream;
	s->pos = 0;
	s->queued = 0;
	s->valid = 0;
	if (tdm->running)
		return 0;

	tdm->stream[SNDRV_PCM_STREAM_PLAYBACK].next = 0;
	tdm->stream[SNDRV_PCM_STREAM_CAPTURE].next = 0;
	ret = zx_tdm_reset(tdm);
	if (ret)
		goto fail;
	regmap_write(map, ZX_TDM_CTRL, 0);
	regmap_write(map, ZX_TDM_FRAME, ZX_TDM_PCM_FRAME);
	regmap_write(map, ZX_TDM_TIMING, ZX_TDM_PCM_TIMING);
	regmap_write(map, ZX_TDM_MASK(0), ZX_TDM_PCM_SLOTS);
	regmap_write(map, ZX_TDM_MASK(1), 0);
	regmap_write(map, ZX_TDM_MASK(2), 0);
	regmap_write(map, ZX_TDM_MASK(3), 0);
	regmap_write(map, ZX_TDM_TX_FIFO, 1);
	regmap_write(map, ZX_TDM_RX_FIFO, 1);
	regmap_write(map, ZX_TDM_TX_FIFO, 0);
	regmap_write(map, ZX_TDM_RX_FIFO, 0);
	regmap_write(map, ZX_TDM_TX_FIFO, ZX_TDM_FIFO_LEVEL);
	regmap_write(map, ZX_TDM_RX_FIFO, ZX_TDM_FIFO_LEVEL);
	regmap_write(map, ZX_TDM_TX_LEN, len);
	regmap_write(map, ZX_TDM_RX_LEN, len);

	/* The controller consumes the first pair only after RUN is set. */
	ret = zx_tdm_prime(tdm);
	if (ret)
		goto fail;
	regmap_write(map, ZX_TDM_IRQ_ENABLE, 0);
	regmap_write(map, ZX_TDM_IRQ_STATUS, U32_MAX);
	regmap_write(map, ZX_TDM_IRQ_ENABLE, ZX_TDM_IRQS);
	regmap_write(map, ZX_TDM_CTRL, ZX_TDM_RUN);
	ret = zx_tdm_prime(tdm);
	if (ret)
		goto fail;
	tdm->running = true;
	return 0;

fail:
	zx_tdm_halt(tdm);
	zx_tdm_stop(tdm, substream->stream);
	return ret;
}

void zx_tdm_stop(struct zx_tdm *tdm, int dir)
{
	struct zx_tdm_stream *s = &tdm->stream[dir];

	s->substream = NULL;
	s->valid = 0;
	if (!tdm->stream[!dir].substream && tdm->running)
		zx_tdm_halt(tdm);
}

static int zx_tdm_complete(struct zx_tdm *tdm, int dir, unsigned int *elapsed)
{
	struct zx_tdm_stream *s = &tdm->stream[dir];
	unsigned int slot = (s->next + ZX_TDM_SLOTS - 2) % ZX_TDM_SLOTS;
	struct snd_pcm_runtime *rt;

	/* Ignore silence and slots submitted before this direction joined. */
	if (s->substream && (s->valid & BIT(slot))) {
		rt = s->substream->runtime;
		s->valid &= ~BIT(slot);
		if (dir == SNDRV_PCM_STREAM_CAPTURE) {
			dma_rmb();
			zx_tdm_unpack(rt->dma_area + frames_to_bytes(rt, s->pos),
				      tdm->area + slot * ZX_TDM_STRIDE, rt);
		}
		s->pos += rt->period_size;
		if (s->pos == rt->buffer_size)
			s->pos = 0;
		*elapsed |= BIT(dir);
	}
	return zx_tdm_submit(tdm, dir);
}

int zx_tdm_service(struct zx_tdm *tdm, unsigned int *elapsed)
{
	unsigned int status;
	int ret = 0;

	*elapsed = 0;
	if (!tdm->running)
		return 0;
	regmap_read(tdm->map, ZX_TDM_IRQ_STATUS, &status);
	if (!status)
		return 0;
	regmap_write(tdm->map, ZX_TDM_IRQ_STATUS, status);

	if (status & ZX_TDM_ERRORS)
		ret = -EIO;
	if (!ret && (status & ZX_TDM_TX_DONE))
		ret = zx_tdm_complete(tdm, SNDRV_PCM_STREAM_PLAYBACK, elapsed);
	if (!ret && (status & ZX_TDM_RX_DONE))
		ret = zx_tdm_complete(tdm, SNDRV_PCM_STREAM_CAPTURE, elapsed);
	if (ret) {
		zx_tdm_halt(tdm);
		*elapsed = 0;
		return ret;
	}
	return 1;
}

static irqreturn_t zx_tdm_irq(int irq, void *data)
{
	struct zx_tdm *tdm = data;
	struct snd_pcm_substream *notify[2] = {};
	unsigned int elapsed;
	int dir, ret;

	spin_lock(&tdm->lock);
	ret = zx_tdm_service(tdm, &elapsed);
	for_each_pcm_streams(dir) {
		if (ret < 0 || (elapsed & BIT(dir)))
			notify[dir] = tdm->stream[dir].substream;
	}
	spin_unlock(&tdm->lock);

	/* PCM callbacks can take the stream lock and invoke trigger again. */
	for_each_pcm_streams(dir) {
		if (!notify[dir])
			continue;
		if (ret < 0)
			snd_pcm_stop_xrun(notify[dir]);
		else
			snd_pcm_period_elapsed(notify[dir]);
	}
	return IRQ_RETVAL(ret);
}

static const struct snd_pcm_hardware zx_tdm_hardware = {
	.info = SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_BLOCK_TRANSFER |
		SNDRV_PCM_INFO_BATCH | SNDRV_PCM_INFO_NO_REWINDS,
	.formats = ZX_TDM_FORMATS,
	.rates = ZX_TDM_RATES,
	.rate_min = 8000,
	.rate_max = 16000,
	.channels_min = 1,
	.channels_max = 2,
	.buffer_bytes_max = ZX_TDM_MAX_BUFFER,
	.period_bytes_min = ZX_TDM_GROUPS,
	.period_bytes_max = ZX_TDM_PERIOD_BYTES,
	.periods_min = ZX_TDM_SLOTS,
	.periods_max = 32,
};

static int zx_tdm_rule(struct snd_pcm_hw_params *params, struct snd_pcm_hw_rule *rule)
{
	struct snd_mask *formats = hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT);
	struct snd_interval *rates = hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE);
	struct snd_interval narrow = { .min = 8000, .max = 8000, .integer = 1 };
	struct snd_mask linear = {};

	if (rule->var == SNDRV_PCM_HW_PARAM_RATE) {
		if (snd_mask_test_format(formats, SNDRV_PCM_FORMAT_S16_LE))
			return 0;
		return snd_interval_refine(rates, &narrow);
	}
	if (snd_interval_test(rates, 8000))
		return 0;
	snd_mask_set_format(&linear, SNDRV_PCM_FORMAT_S16_LE);
	return snd_mask_refine(formats, &linear);
}

int zx_tdm_constraints(struct snd_pcm_runtime *runtime)
{
	int ret;

	runtime->hw = zx_tdm_hardware;
	ret = snd_pcm_hw_constraint_integer(runtime, SNDRV_PCM_HW_PARAM_PERIODS);
	if (ret < 0)
		return ret;
	ret = snd_pcm_hw_constraint_single(runtime, SNDRV_PCM_HW_PARAM_PERIOD_TIME, 10000);
	if (ret < 0)
		return ret;
	ret = snd_pcm_hw_rule_add(runtime, 0, SNDRV_PCM_HW_PARAM_FORMAT,
				  zx_tdm_rule, NULL, SNDRV_PCM_HW_PARAM_RATE, -1);
	if (ret < 0)
		return ret;
	return snd_pcm_hw_rule_add(runtime, 0, SNDRV_PCM_HW_PARAM_RATE,
				   zx_tdm_rule, NULL, SNDRV_PCM_HW_PARAM_FORMAT, -1);
}

/* The vendor driver routes the PCM pins after enabling the bit clock. */
int zx_tdm_route(struct zx_tdm *tdm)
{
	if (!tdm->mode)
		return 0;
	return regmap_field_write(tdm->mode, tdm->mode_val);
}

/*
 * A stopped port keeps the buffer that was queued ahead, with SUBMIT still
 * set, and the next start times out. Writing the bit back to 0 has no effect,
 * and a "wclk" and "aclk" reset is not enough. The "apb" reset clears all
 * registers of the port, so do that before every start.
 */
int zx_tdm_reset(struct zx_tdm *tdm)
{
	int ret;

	KUNIT_STATIC_STUB_REDIRECT(zx_tdm_reset, tdm);

	ret = reset_control_bulk_assert(ARRAY_SIZE(tdm->resets), tdm->resets);
	if (ret)
		return ret;
	udelay(50);
	return reset_control_bulk_deassert(ARRAY_SIZE(tdm->resets), tdm->resets);
}

unsigned long zx_tdm_pll_rate(void)
{
	KUNIT_STATIC_STUB_REDIRECT(zx_tdm_pll_rate);

	return zx279133_p1376_rate_get();
}

/*
 * The bit clock is derived from the PLL of the packet processor, and the clock
 * framework does not see when that is overclocked. None of the other PLL rates
 * gives a usable bit clock, so end the streams. They cannot start again before
 * the PLL is back at its normal rate.
 */
static int zx_tdm_pll_notify(struct notifier_block *nb, unsigned long action, void *data)
{
	struct zx_tdm *tdm = container_of(nb, struct zx_tdm, pll_nb);
	struct snd_pcm_substream *substream;
	int dir;

	if (zx_tdm_pll_rate() == ZX279133_P1376_STOCK_HZ)
		return NOTIFY_DONE;

	/* Keeps the streams open. */
	guard(mutex)(&tdm->power_lock);
	for_each_pcm_streams(dir) {
		scoped_guard(spinlock_irqsave, &tdm->lock)
			substream = tdm->stream[dir].substream;
		if (substream)
			snd_pcm_stop_xrun(substream);
	}
	return NOTIFY_OK;
}

static void zx_tdm_pll_unregister(void *data)
{
	struct zx_tdm *tdm = data;

	zx279133_p1376_notifier_unregister(&tdm->pll_nb);
}

static int zx_tdm_power_on(struct zx_tdm *tdm)
{
	unsigned long rate;
	int ret;

	ret = clk_set_rate_exclusive(tdm->clk, ZX_TDM_BCLK_RATE);
	if (ret)
		return ret;

	rate = clk_get_rate(tdm->clk);
	if (rate != ZX_TDM_BCLK_RATE) {
		ret = -EINVAL;
		goto put_rate;
	}
	ret = clk_prepare_enable(tdm->clk);
	if (ret)
		goto put_rate;
	ret = zx_tdm_route(tdm);
	if (ret) {
		clk_disable_unprepare(tdm->clk);
		goto put_rate;
	}
	enable_irq(tdm->irq);
	return 0;

put_rate:
	clk_rate_exclusive_put(tdm->clk);
	return ret;
}

static int zx_tdm_open(struct snd_soc_component *component,
		       struct snd_pcm_substream *substream)
{
	struct zx_tdm *tdm = snd_soc_component_get_drvdata(component);
	int ret;

	ret = zx_tdm_constraints(substream->runtime);
	if (ret < 0)
		return ret;

	guard(mutex)(&tdm->power_lock);
	if (!tdm->users) {
		ret = zx_tdm_power_on(tdm);
		if (ret)
			return ret;
	}
	tdm->users++;
	return 0;
}

static int zx_tdm_close(struct snd_soc_component *component,
			struct snd_pcm_substream *substream)
{
	struct zx_tdm *tdm = snd_soc_component_get_drvdata(component);

	guard(mutex)(&tdm->power_lock);
	scoped_guard(spinlock_irqsave, &tdm->lock)
		zx_tdm_stop(tdm, substream->stream);
	if (--tdm->users) {
		synchronize_irq(tdm->irq);
		return 0;
	}

	disable_irq(tdm->irq);
	reset_control_bulk_assert(ARRAY_SIZE(tdm->resets), tdm->resets);
	clk_disable_unprepare(tdm->clk);
	clk_rate_exclusive_put(tdm->clk);
	return 0;
}

static int zx_tdm_hw_params(struct snd_soc_component *component,
			    struct snd_pcm_substream *substream,
			    struct snd_pcm_hw_params *params)
{
	if (params_period_size(params) != params_rate(params) / 100 ||
	    params_buffer_size(params) % params_period_size(params))
		return -EINVAL;
	if (params_rate(params) == 16000 && params_format(params) != SNDRV_PCM_FORMAT_S16_LE)
		return -EINVAL;
	return 0;
}

static int zx_tdm_prepare(struct snd_soc_component *component,
			  struct snd_pcm_substream *substream)
{
	struct zx_tdm *tdm = snd_soc_component_get_drvdata(component);

	if (zx_tdm_pll_rate() != ZX279133_P1376_STOCK_HZ) {
		dev_err(component->dev, "no PCM clock while the packet processor is overclocked\n");
		return -EIO;
	}

	guard(spinlock_irqsave)(&tdm->lock);
	tdm->stream[substream->stream].pos = 0;
	return 0;
}

static int zx_tdm_trigger(struct snd_soc_component *component,
			  struct snd_pcm_substream *substream, int cmd)
{
	struct zx_tdm *tdm = snd_soc_component_get_drvdata(component);

	guard(spinlock_irqsave)(&tdm->lock);
	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
		return zx_tdm_start(tdm, substream);
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
		zx_tdm_stop(tdm, substream->stream);
		return 0;
	default:
		return -EINVAL;
	}
}

static int zx_tdm_sync_stop(struct snd_soc_component *component,
			    struct snd_pcm_substream *substream)
{
	struct zx_tdm *tdm = snd_soc_component_get_drvdata(component);

	synchronize_irq(tdm->irq);
	return 0;
}

static snd_pcm_uframes_t zx_tdm_pointer(struct snd_soc_component *component,
					struct snd_pcm_substream *substream)
{
	struct zx_tdm *tdm = snd_soc_component_get_drvdata(component);

	guard(spinlock_irqsave)(&tdm->lock);
	return tdm->stream[substream->stream].pos;
}

static int zx_tdm_pcm_new(struct snd_soc_component *component,
			  struct snd_soc_pcm_runtime *rtd)
{
	return snd_pcm_set_managed_buffer_all(rtd->pcm, SNDRV_DMA_TYPE_VMALLOC,
					      NULL, 0, ZX_TDM_MAX_BUFFER);
}

static const struct snd_soc_component_driver zx_tdm_component = {
	.name = "zx279133-tdm",
	.open = zx_tdm_open,
	.close = zx_tdm_close,
	.hw_params = zx_tdm_hw_params,
	.prepare = zx_tdm_prepare,
	.trigger = zx_tdm_trigger,
	.sync_stop = zx_tdm_sync_stop,
	.pointer = zx_tdm_pointer,
	.pcm_new = zx_tdm_pcm_new,
};

static struct snd_soc_dai_driver zx_tdm_dai = {
	.name = "zx279133-pcm",
	.playback = {
		.stream_name = "Playback",
		.channels_min = 1,
		.channels_max = 2,
		.rates = ZX_TDM_RATES,
		.formats = ZX_TDM_FORMATS,
	},
	.capture = {
		.stream_name = "Capture",
		.channels_min = 1,
		.channels_max = 2,
		.rates = ZX_TDM_RATES,
		.formats = ZX_TDM_FORMATS,
	},
	.symmetric_rate = 1,
	.symmetric_sample_bits = 1,
};

static const struct regmap_config zx_tdm_regmap = {
	.reg_bits = 32,
	.val_bits = 32,
	.reg_stride = 4,
	.max_register = ZX_TDM_RX_CMD,
	.fast_io = true,
};

static int zx_tdm_get_route(struct device *dev, struct zx_tdm *tdm)
{
	struct of_phandle_args args;
	struct reg_field field;
	struct regmap *syscon;
	int ret;

	if (!of_property_present(dev->of_node, "zte,pcm-mode-mux"))
		return 0;
	ret = of_parse_phandle_with_fixed_args(dev->of_node, "zte,pcm-mode-mux",
					       3, 0, &args);
	if (ret)
		return dev_err_probe(dev, ret, "invalid PCM mode mux\n");
	syscon = syscon_node_to_regmap(args.np);
	of_node_put(args.np);
	if (IS_ERR(syscon))
		return dev_err_probe(dev, PTR_ERR(syscon), "cannot get PCM mode mux\n");
	if (!args.args[2] || args.args[1] + args.args[2] > 32)
		return dev_err_probe(dev, -EINVAL, "invalid PCM mode field\n");
	ret = of_property_read_u32(dev->of_node, "zte,pcm-mode", &tdm->mode_val);
	if (ret)
		return dev_err_probe(dev, ret, "missing PCM mode value\n");
	if (args.args[2] < 32 && tdm->mode_val >> args.args[2])
		return dev_err_probe(dev, -EINVAL, "PCM mode value exceeds its field\n");

	field = (struct reg_field)REG_FIELD(args.args[0], args.args[1],
					    args.args[1] + args.args[2] - 1);
	tdm->mode = devm_regmap_field_alloc(dev, syscon, field);
	return PTR_ERR_OR_ZERO(tdm->mode);
}

static int zx_tdm_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct resource *res;
	struct clk *pclk;
	struct zx_tdm *tdm;
	void __iomem *base;
	int ret;

	tdm = devm_kzalloc(dev, sizeof(*tdm), GFP_KERNEL);
	if (!tdm)
		return -ENOMEM;
	base = devm_platform_get_and_ioremap_resource(pdev, 0, &res);
	if (IS_ERR(base))
		return PTR_ERR(base);
	if (resource_size(res) < ZX_TDM_RX_CMD + sizeof(u32))
		return -EINVAL;
	tdm->map = devm_regmap_init_mmio(dev, base, &zx_tdm_regmap);
	if (IS_ERR(tdm->map))
		return PTR_ERR(tdm->map);
	/* Registers are not accessible without the bus clock. */
	pclk = devm_clk_get_enabled(dev, "pclk");
	if (IS_ERR(pclk))
		return dev_err_probe(dev, PTR_ERR(pclk), "missing bus clock\n");

	tdm->clk = devm_clk_get(dev, "tdm");
	if (IS_ERR(tdm->clk))
		return dev_err_probe(dev, PTR_ERR(tdm->clk), "missing PCM clock\n");

	ret = zx_tdm_get_route(dev, tdm);
	if (ret)
		return ret;

	tdm->resets[0].id = "wclk";
	tdm->resets[1].id = "aclk";
	tdm->resets[2].id = "apb";
	ret = devm_reset_control_bulk_get_exclusive(dev, ARRAY_SIZE(tdm->resets),
						    tdm->resets);
	if (ret)
		return dev_err_probe(dev, ret, "missing TDM resets\n");

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;
	tdm->area = dmam_alloc_coherent(dev, ZX_TDM_DMA_BYTES, &tdm->dma, GFP_KERNEL);
	if (!tdm->area)
		return -ENOMEM;
	tdm->irq = platform_get_irq(pdev, 0);
	if (tdm->irq < 0)
		return tdm->irq;

	mutex_init(&tdm->power_lock);
	spin_lock_init(&tdm->lock);
	platform_set_drvdata(pdev, tdm);
	tdm->pll_nb.notifier_call = zx_tdm_pll_notify;
	ret = zx279133_p1376_notifier_register(&tdm->pll_nb);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, zx_tdm_pll_unregister, tdm);
	if (ret)
		return ret;
	ret = devm_request_irq(dev, tdm->irq, zx_tdm_irq, IRQF_NO_AUTOEN,
			       dev_name(dev), tdm);
	if (ret)
		return dev_err_probe(dev, ret, "cannot request TDM interrupt\n");
	return devm_snd_soc_register_component(dev, &zx_tdm_component, &zx_tdm_dai, 1);
}

static const struct of_device_id zx_tdm_of_match[] = {
	{ .compatible = "zte,zx279133-tdm" },
	{}
};
MODULE_DEVICE_TABLE(of, zx_tdm_of_match);

static struct platform_driver zx_tdm_driver = {
	.probe = zx_tdm_probe,
	.driver = {
		.name = "zx279133-tdm",
		.of_match_table = zx_tdm_of_match,
	},
};
module_platform_driver(zx_tdm_driver);

MODULE_DESCRIPTION("ZTE ZX279133 telephony PCM controller");
MODULE_LICENSE("GPL");

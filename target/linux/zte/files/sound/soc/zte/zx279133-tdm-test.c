// SPDX-License-Identifier: GPL-2.0-only

#include <kunit/device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/regmap.h>
#include <sound/core.h>
#include <sound/pcm_params.h>

#include "zx279133-tdm.h"

#define TX	SNDRV_PCM_STREAM_PLAYBACK
#define RX	SNDRV_PCM_STREAM_CAPTURE

struct zx_tdm_test {
	struct zx_tdm tdm;
	struct snd_pcm_substream sub[2];
	struct snd_pcm_runtime rt[2];
	struct snd_pcm_mmap_control control[2];
	u32 regs[0x70 / 4];
	u32 addresses[16];
	unsigned int count;
	u32 ack;
	bool active[2];
	bool stuck;
};

/* One buffer is active and one more can wait with SUBMIT set. */
static void zx_tdm_mock_consume(struct zx_tdm_test *m, int dir)
{
	unsigned int cmd = dir == TX ? 0x60 / 4 : 0x6c / 4;

	if (m->stuck || !m->regs[0x54 / 4] || m->active[dir])
		return;
	m->active[dir] = m->regs[cmd] & BIT(0);
	m->regs[cmd] &= ~BIT(0);
}

static int zx_tdm_mock_read(void *data, unsigned int reg, unsigned int *val)
{
	struct zx_tdm_test *m = data;

	*val = m->regs[reg / 4];
	return 0;
}

static int zx_tdm_mock_write(void *data, unsigned int reg, unsigned int val)
{
	struct zx_tdm_test *m = data;
	int dir;

	switch (reg) {
	case 0x20:
		m->ack = val;
		m->regs[reg / 4] &= ~val;
		return 0;
	case 0x58:
	case 0x64:
		if (m->count < ARRAY_SIZE(m->addresses))
			m->addresses[m->count++] = val;
		break;
	case 0x60:
	case 0x6c:
		/* Software cannot clear SUBMIT. */
		val |= m->regs[reg / 4] & BIT(0);
		break;
	}
	m->regs[reg / 4] = val;
	for_each_pcm_streams(dir)
		zx_tdm_mock_consume(m, dir);
	return 0;
}

static int zx_tdm_mock_reset(struct zx_tdm *tdm)
{
	struct zx_tdm_test *m = container_of(tdm, struct zx_tdm_test, tdm);

	if (m->stuck)
		return 0;
	memset(m->regs, 0, sizeof(m->regs));
	memset(m->active, 0, sizeof(m->active));
	return 0;
}

static void zx_tdm_test_format(struct zx_tdm_test *m, snd_pcm_format_t format,
			       unsigned int rate, unsigned int channels)
{
	int dir;

	for_each_pcm_streams(dir) {
		struct snd_pcm_runtime *rt = &m->rt[dir];

		rt->format = format;
		rt->channels = channels;
		rt->frame_bits = snd_pcm_format_width(format) * channels;
		rt->rate = rate;
		rt->period_size = rate / 100;
		rt->buffer_size = rt->period_size * 4;
		rt->boundary = 2 * rt->buffer_size;
		rt->control->appl_ptr = rt->buffer_size;
	}
}

static int zx_tdm_test_init(struct kunit *test)
{
	static const struct regmap_config config = {
		.reg_bits = 32,
		.val_bits = 32,
		.reg_stride = 4,
		.max_register = 0x6c,
		.fast_io = true,
		.reg_read = zx_tdm_mock_read,
		.reg_write = zx_tdm_mock_write,
	};
	struct zx_tdm_test *m;
	int dir;

	m = kunit_kzalloc(test, sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;
	test->priv = m;
	m->tdm.dma = 0x12000000;
	m->tdm.area = kunit_kmalloc(test, ZX_TDM_DMA_BYTES, GFP_KERNEL);
	if (!m->tdm.area)
		return -ENOMEM;
	memset(m->tdm.area, 0xa5, ZX_TDM_DMA_BYTES);
	for_each_pcm_streams(dir) {
		m->sub[dir].stream = dir;
		m->sub[dir].runtime = &m->rt[dir];
		m->rt[dir].control = &m->control[dir];
		m->rt[dir].dma_area = kunit_kzalloc(test, 4 * ZX_TDM_PERIOD_BYTES,
						    GFP_KERNEL);
		if (!m->rt[dir].dma_area)
			return -ENOMEM;
	}
	zx_tdm_test_format(m, SNDRV_PCM_FORMAT_S16_LE, 8000, 2);
	kunit_activate_static_stub(test, zx_tdm_reset, zx_tdm_mock_reset);
	m->tdm.map = regmap_init(NULL, NULL, m, &config);
	return PTR_ERR_OR_ZERO(m->tdm.map);
}

static void zx_tdm_test_exit(struct kunit *test)
{
	struct zx_tdm_test *m = test->priv;

	regmap_exit(m->tdm.map);
}

static int zx_tdm_test_irq(struct zx_tdm_test *m, u32 status, unsigned int *elapsed)
{
	int dir;

	for_each_pcm_streams(dir) {
		if (status & (dir == TX ? BIT(9) : BIT(10)))
			m->active[dir] = false;
		zx_tdm_mock_consume(m, dir);
	}
	m->regs[0x20 / 4] = status;
	return zx_tdm_service(&m->tdm, elapsed);
}

static void zx_tdm_priming_test(struct kunit *test)
{
	static const u32 expected[] = { 0x12000a80, 0x12000000, 0x12000d20, 0x120002a0 };
	struct zx_tdm_test *m = test->priv;
	unsigned int elapsed;

	KUNIT_ASSERT_EQ(test, zx_tdm_start(&m->tdm, &m->sub[TX]), 0);
	KUNIT_EXPECT_EQ(test, m->regs[0x04 / 4], 0x200f83);
	KUNIT_EXPECT_EQ(test, m->regs[0x08 / 4], 0x10001);
	KUNIT_EXPECT_EQ(test, m->regs[0x44 / 4], 0xf000f);
	KUNIT_EXPECT_EQ(test, m->regs[0x54 / 4], 7);
	KUNIT_EXPECT_EQ(test, m->regs[0x5c / 4], 0x9f);
	KUNIT_EXPECT_EQ(test, m->regs[0x68 / 4], 0x9f);
	KUNIT_EXPECT_EQ(test, m->regs[0x1c / 4], 0x1fc0);
	KUNIT_ASSERT_EQ(test, m->count, 4);
	KUNIT_EXPECT_MEMEQ(test, m->addresses, expected, sizeof(expected));
	KUNIT_EXPECT_EQ(test, m->tdm.stream[TX].pos, 0);
	KUNIT_EXPECT_EQ(test, zx_tdm_test_irq(m, 0, &elapsed), 0);
	KUNIT_ASSERT_EQ(test, zx_tdm_test_irq(m, BIT(9), &elapsed), 1);
	KUNIT_EXPECT_EQ(test, elapsed, BIT(TX));
	KUNIT_EXPECT_EQ(test, m->ack, BIT(9));
	KUNIT_EXPECT_EQ(test, m->regs[0x20 / 4], 0);
	KUNIT_EXPECT_EQ(test, m->addresses[4], 0x12000fc0);
	KUNIT_EXPECT_EQ(test, m->tdm.stream[TX].pos, 80);
	KUNIT_EXPECT_EQ(test, m->tdm.stream[RX].next, 2);
	zx_tdm_stop(&m->tdm, TX);
	KUNIT_EXPECT_EQ(test, m->regs[0x54 / 4], 0);
	KUNIT_EXPECT_EQ(test, m->regs[0x1c / 4], 0);
}

static void zx_tdm_layout_test(struct kunit *test)
{
	static const struct {
		snd_pcm_format_t format;
		unsigned int rate;
		unsigned int channels;
		u8 wire[8];
	} cases[] = {
		{ SNDRV_PCM_FORMAT_S16_LE, 8000, 1, { 2, 1 } },
		{ SNDRV_PCM_FORMAT_S16_LE, 8000, 2, { 2, 1, 4, 3 } },
		{ SNDRV_PCM_FORMAT_S16_LE, 16000, 1, { 2, 1, 0, 0, 4, 3 } },
		{ SNDRV_PCM_FORMAT_S16_LE, 16000, 2, { 2, 1, 4, 3, 6, 5, 8, 7 } },
		{ SNDRV_PCM_FORMAT_A_LAW, 8000, 1, { 1, 0, 0xd5 } },
		{ SNDRV_PCM_FORMAT_MU_LAW, 8000, 1, { 1, 0, 0xff } },
		{ SNDRV_PCM_FORMAT_A_LAW, 8000, 2, { 1, 0, 2 } },
		{ SNDRV_PCM_FORMAT_MU_LAW, 8000, 2, { 1, 0, 2 } },
	};
	struct zx_tdm_test *m = test->priv;
	u8 *tx = m->tdm.area + ZX_TDM_RING_BYTES;
	unsigned int i, j, bytes, elapsed;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		zx_tdm_test_format(m, cases[i].format, cases[i].rate, cases[i].channels);
		bytes = frames_to_bytes(&m->rt[TX], m->rt[TX].period_size);
		for (j = 0; j < bytes; j++)
			m->rt[TX].dma_area[j] = j + 1;
		KUNIT_ASSERT_EQ(test, zx_tdm_start(&m->tdm, &m->sub[TX]), 0);
		KUNIT_EXPECT_MEMEQ(test, tx, cases[i].wire, 8);
		for (j = 640; j < 672; j++)
			KUNIT_EXPECT_EQ(test, tx[j], 0xa5);
		zx_tdm_stop(&m->tdm, TX);

		memcpy(m->tdm.area, tx, 640);
		KUNIT_ASSERT_EQ(test, zx_tdm_start(&m->tdm, &m->sub[RX]), 0);
		KUNIT_ASSERT_EQ(test, zx_tdm_test_irq(m, BIT(10), &elapsed), 1);
		KUNIT_EXPECT_EQ(test, elapsed, BIT(RX));
		KUNIT_EXPECT_MEMEQ(test, m->rt[RX].dma_area, m->rt[TX].dma_area, bytes);
		zx_tdm_stop(&m->tdm, RX);
	}
}

static void zx_tdm_duplex_test(struct kunit *test)
{
	struct zx_tdm_test *m = test->priv;
	unsigned int elapsed, i;

	KUNIT_ASSERT_EQ(test, zx_tdm_start(&m->tdm, &m->sub[RX]), 0);
	KUNIT_ASSERT_EQ(test, zx_tdm_start(&m->tdm, &m->sub[TX]), 0);
	KUNIT_EXPECT_EQ(test, m->count, 4);
	for (i = 0; i < 4; i++) {
		KUNIT_ASSERT_EQ(test, zx_tdm_test_irq(m, 0x600, &elapsed), 1);
		KUNIT_EXPECT_EQ(test, elapsed, i < 2 ? BIT(RX) : BIT(RX) | BIT(TX));
	}
	KUNIT_EXPECT_EQ(test, m->tdm.stream[RX].pos, 0);
	KUNIT_EXPECT_EQ(test, m->tdm.stream[TX].pos, 160);
	KUNIT_EXPECT_EQ(test, m->addresses[8], 0x12000a80);
	KUNIT_EXPECT_EQ(test, m->addresses[9], 0x12000000);
	zx_tdm_stop(&m->tdm, RX);
	KUNIT_EXPECT_TRUE(test, m->tdm.running);
	KUNIT_ASSERT_EQ(test, zx_tdm_start(&m->tdm, &m->sub[RX]), 0);
	KUNIT_ASSERT_EQ(test, zx_tdm_test_irq(m, 0x600, &elapsed), 1);
	KUNIT_EXPECT_EQ(test, elapsed, BIT(TX));
	zx_tdm_stop(&m->tdm, TX);
	KUNIT_EXPECT_TRUE(test, m->tdm.running);
	KUNIT_ASSERT_EQ(test, zx_tdm_test_irq(m, 0x600, &elapsed), 1);
	KUNIT_EXPECT_EQ(test, elapsed, 0);
	KUNIT_ASSERT_EQ(test, zx_tdm_test_irq(m, 0x600, &elapsed), 1);
	KUNIT_EXPECT_EQ(test, elapsed, BIT(RX));
	zx_tdm_stop(&m->tdm, RX);
	KUNIT_EXPECT_FALSE(test, m->tdm.running);
}

static void zx_tdm_fault_test(struct kunit *test)
{
	struct zx_tdm_test *m = test->priv;
	unsigned int elapsed;

	KUNIT_ASSERT_EQ(test, zx_tdm_start(&m->tdm, &m->sub[RX]), 0);
	KUNIT_EXPECT_EQ(test, zx_tdm_test_irq(m, 0x640, &elapsed), -EIO);
	KUNIT_EXPECT_EQ(test, m->ack, 0x640);
	KUNIT_EXPECT_EQ(test, elapsed, 0);
	KUNIT_EXPECT_EQ(test, m->regs[0x54 / 4], 0);
	KUNIT_EXPECT_EQ(test, m->count, 4);
	KUNIT_EXPECT_EQ(test, zx_tdm_start(&m->tdm, &m->sub[TX]), -EPIPE);
	zx_tdm_stop(&m->tdm, RX);
	KUNIT_EXPECT_EQ(test, zx_tdm_start(&m->tdm, &m->sub[TX]), 0);
}

static void zx_tdm_restart_test(struct kunit *test)
{
	struct zx_tdm_test *m = test->priv;
	unsigned int elapsed, i;

	/* Neither stream is prepared again in between. */
	for (i = 0; i < 3; i++) {
		int dir = i % 2 ? RX : TX;

		m->count = 0;
		KUNIT_ASSERT_EQ(test, zx_tdm_start(&m->tdm, &m->sub[dir]), 0);
		KUNIT_EXPECT_EQ(test, m->count, 4);
		KUNIT_ASSERT_EQ(test, zx_tdm_test_irq(m, 0x600, &elapsed), 1);
		KUNIT_EXPECT_EQ(test, elapsed, BIT(dir));
		zx_tdm_stop(&m->tdm, dir);
		KUNIT_EXPECT_EQ(test, m->regs[0x60 / 4], BIT(0));
		KUNIT_EXPECT_EQ(test, m->regs[0x6c / 4], BIT(0));
	}
}

static unsigned long zx_tdm_mock_pll_rate(void)
{
	return 1500000000;
}

static void zx_tdm_overclock_test(struct kunit *test)
{
	struct zx_tdm_test *m = test->priv;

	KUNIT_ASSERT_EQ(test, zx_tdm_start(&m->tdm, &m->sub[RX]), 0);
	kunit_activate_static_stub(test, zx_tdm_pll_rate, zx_tdm_mock_pll_rate);
	KUNIT_EXPECT_EQ(test, zx_tdm_start(&m->tdm, &m->sub[TX]), -EIO);
	KUNIT_EXPECT_PTR_EQ(test, m->tdm.stream[TX].substream, NULL);
	zx_tdm_stop(&m->tdm, RX);
	KUNIT_EXPECT_EQ(test, m->regs[0x54 / 4], 0);
	KUNIT_EXPECT_EQ(test, zx_tdm_start(&m->tdm, &m->sub[RX]), -EIO);
	KUNIT_EXPECT_EQ(test, m->regs[0x54 / 4], 0);

	kunit_deactivate_static_stub(test, zx_tdm_pll_rate);
	KUNIT_EXPECT_EQ(test, zx_tdm_start(&m->tdm, &m->sub[RX]), 0);
}

static void zx_tdm_timeout_test(struct kunit *test)
{
	struct zx_tdm_test *m = test->priv;
	unsigned int elapsed;

	m->stuck = true;
	m->regs[0x6c / 4] = BIT(0);
	KUNIT_EXPECT_EQ(test, zx_tdm_start(&m->tdm, &m->sub[TX]), -ETIMEDOUT);
	KUNIT_EXPECT_PTR_EQ(test, m->tdm.stream[TX].substream, NULL);
	KUNIT_EXPECT_EQ(test, m->tdm.stream[TX].valid, 0);
	KUNIT_EXPECT_EQ(test, m->tdm.stream[RX].valid, 0);
	KUNIT_EXPECT_FALSE(test, m->tdm.running);

	m->stuck = false;
	KUNIT_ASSERT_EQ(test, zx_tdm_start(&m->tdm, &m->sub[RX]), 0);
	KUNIT_ASSERT_EQ(test, zx_tdm_test_irq(m, BIT(9), &elapsed), 1);
	KUNIT_EXPECT_EQ(test, elapsed, 0);
	m->stuck = true;
	m->regs[0x60 / 4] = BIT(0);
	KUNIT_EXPECT_EQ(test, zx_tdm_test_irq(m, BIT(9), &elapsed), -ETIMEDOUT);
	KUNIT_EXPECT_FALSE(test, m->tdm.running);
}

/* One period queued at start, the next ones written while it plays */
static void zx_tdm_late_test(struct kunit *test)
{
	struct zx_tdm_test *m = test->priv;
	u8 *tx = m->tdm.area + ZX_TDM_RING_BYTES;
	unsigned int elapsed;

	memset(m->rt[TX].dma_area, 0x56, 320);
	memset(m->rt[TX].dma_area + 320, 0x67, 320);
	m->control[TX].appl_ptr = 80;
	KUNIT_ASSERT_EQ(test, zx_tdm_start(&m->tdm, &m->sub[TX]), 0);
	KUNIT_EXPECT_EQ(test, tx[0], 0x56);
	KUNIT_EXPECT_EQ(test, tx[ZX_TDM_STRIDE], 0);

	/* A part of a period waits for the rest */
	m->control[TX].appl_ptr = 120;
	KUNIT_ASSERT_EQ(test, zx_tdm_test_irq(m, BIT(9), &elapsed), 1);
	KUNIT_EXPECT_EQ(test, elapsed, BIT(TX));
	KUNIT_EXPECT_EQ(test, m->tdm.stream[TX].pos, 80);
	KUNIT_EXPECT_EQ(test, tx[2 * ZX_TDM_STRIDE], 0);

	/* Silence is not reported, and the second period is sent in full */
	m->control[TX].appl_ptr = 160;
	KUNIT_ASSERT_EQ(test, zx_tdm_test_irq(m, BIT(9), &elapsed), 1);
	KUNIT_EXPECT_EQ(test, elapsed, 0);
	KUNIT_EXPECT_EQ(test, m->tdm.stream[TX].pos, 80);
	KUNIT_EXPECT_EQ(test, tx[3 * ZX_TDM_STRIDE], 0x67);
	KUNIT_EXPECT_EQ(test, tx[3 * ZX_TDM_STRIDE + 632], 0x67);
	KUNIT_ASSERT_EQ(test, zx_tdm_test_irq(m, BIT(9), &elapsed), 1);
	KUNIT_EXPECT_EQ(test, elapsed, 0);
	KUNIT_ASSERT_EQ(test, zx_tdm_test_irq(m, BIT(9), &elapsed), 1);
	KUNIT_EXPECT_EQ(test, elapsed, BIT(TX));
	KUNIT_EXPECT_EQ(test, m->tdm.stream[TX].pos, 160);
	KUNIT_EXPECT_TRUE(test, m->tdm.running);
}

static void zx_tdm_drain_test(struct kunit *test)
{
	struct zx_tdm_test *m = test->priv;
	u8 *tx = m->tdm.area + ZX_TDM_RING_BYTES;
	unsigned int elapsed;

	memset(m->rt[TX].dma_area, 0x56, 640);
	m->control[TX].appl_ptr = 1;
	m->rt[TX].state = SNDRV_PCM_STATE_DRAINING;
	KUNIT_ASSERT_EQ(test, zx_tdm_start(&m->tdm, &m->sub[TX]), 0);
	KUNIT_EXPECT_EQ(test, tx[0], 0x56);
	KUNIT_EXPECT_EQ(test, tx[8], 0);
	KUNIT_ASSERT_EQ(test, zx_tdm_test_irq(m, BIT(9), &elapsed), 1);
	KUNIT_EXPECT_EQ(test, elapsed, BIT(TX));
	KUNIT_EXPECT_EQ(test, m->tdm.stream[TX].pos, 80);
	KUNIT_ASSERT_EQ(test, zx_tdm_test_irq(m, BIT(9), &elapsed), 1);
	KUNIT_EXPECT_EQ(test, elapsed, 0);
}

static int zx_tdm_test_open(struct snd_pcm_substream *substream)
{
	return zx_tdm_constraints(substream->runtime);
}

static int zx_tdm_test_close(struct snd_pcm_substream *substream)
{
	return 0;
}

static int zx_tdm_refine(struct snd_pcm_substream *substream, unsigned int rate,
			 snd_pcm_format_t format, unsigned int frames)
{
	struct snd_pcm_hw_params params;
	struct snd_interval *value;

	_snd_pcm_hw_params_any(&params);
	value = hw_param_interval(&params, SNDRV_PCM_HW_PARAM_RATE);
	value->min = rate;
	value->max = rate;
	value = hw_param_interval(&params, SNDRV_PCM_HW_PARAM_PERIOD_SIZE);
	value->min = frames;
	value->max = frames;
	snd_mask_refine_set(hw_param_mask(&params, SNDRV_PCM_HW_PARAM_FORMAT),
			    (__force unsigned int)format);
	return snd_pcm_hw_refine(substream, &params);
}

static void zx_tdm_alsa_test(struct kunit *test)
{
	static const struct snd_pcm_ops ops = {
		.open = zx_tdm_test_open,
		.close = zx_tdm_test_close,
		.ioctl = snd_pcm_lib_ioctl,
	};
	struct snd_pcm_substream *substream;
	struct snd_card *card;
	struct snd_pcm *pcm;
	struct device *dev;
	struct file file = {};

	dev = kunit_device_register(test, "zx-tdm-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_EQ(test, snd_devm_card_new(dev, -1, NULL, THIS_MODULE, 0, &card), 0);
	KUNIT_ASSERT_EQ(test, snd_pcm_new(card, "zx-tdm", 0, 1, 0, &pcm), 0);
	snd_pcm_set_ops(pcm, TX, &ops);
	KUNIT_ASSERT_EQ(test, snd_pcm_open_substream(pcm, TX, &file, &substream), 0);
	KUNIT_EXPECT_EQ(test, zx_tdm_refine(substream, 8000, SNDRV_PCM_FORMAT_A_LAW, 80), 0);
	KUNIT_EXPECT_EQ(test, zx_tdm_refine(substream, 8000, SNDRV_PCM_FORMAT_MU_LAW, 80), 0);
	KUNIT_EXPECT_EQ(test, zx_tdm_refine(substream, 8000, SNDRV_PCM_FORMAT_S16_LE, 80), 0);
	KUNIT_EXPECT_EQ(test, zx_tdm_refine(substream, 16000, SNDRV_PCM_FORMAT_S16_LE, 160), 0);
	KUNIT_EXPECT_LT(test, zx_tdm_refine(substream, 16000, SNDRV_PCM_FORMAT_A_LAW, 160), 0);
	KUNIT_EXPECT_LT(test, zx_tdm_refine(substream, 8000, SNDRV_PCM_FORMAT_S16_LE, 160), 0);
	KUNIT_EXPECT_LT(test, zx_tdm_refine(substream, 48000, SNDRV_PCM_FORMAT_S16_LE, 480), 0);
	snd_pcm_release_substream(substream);
}

static void zx_tdm_route_test(struct kunit *test)
{
	struct zx_tdm_test *m = test->priv;
	struct reg_field field = REG_FIELD(0x48, 4, 6);

	m->regs[0x48 / 4] = 0xffffff8f;
	KUNIT_EXPECT_EQ(test, zx_tdm_route(&m->tdm), 0);
	KUNIT_EXPECT_EQ(test, m->regs[0x48 / 4], 0xffffff8f);

	m->tdm.mode = regmap_field_alloc(m->tdm.map, field);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, m->tdm.mode);
	m->tdm.mode_val = 5;
	KUNIT_EXPECT_EQ(test, zx_tdm_route(&m->tdm), 0);
	KUNIT_EXPECT_EQ(test, m->regs[0x48 / 4], 0xffffffdf);
	regmap_field_free(m->tdm.mode);
}

static struct kunit_case zx_tdm_cases[] = {
	KUNIT_CASE(zx_tdm_priming_test),
	KUNIT_CASE(zx_tdm_layout_test),
	KUNIT_CASE(zx_tdm_duplex_test),
	KUNIT_CASE(zx_tdm_fault_test),
	KUNIT_CASE(zx_tdm_restart_test),
	KUNIT_CASE(zx_tdm_overclock_test),
	KUNIT_CASE(zx_tdm_timeout_test),
	KUNIT_CASE(zx_tdm_late_test),
	KUNIT_CASE(zx_tdm_drain_test),
	KUNIT_CASE(zx_tdm_alsa_test),
	KUNIT_CASE(zx_tdm_route_test),
	{}
};

static struct kunit_suite zx_tdm_suite = {
	.name = "zx279133-tdm",
	.init = zx_tdm_test_init,
	.exit = zx_tdm_test_exit,
	.test_cases = zx_tdm_cases,
};

kunit_test_suite(zx_tdm_suite);

MODULE_LICENSE("GPL");

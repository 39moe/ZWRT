/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Host test: temperature compensation and static registers of the UX3326.
 * Runs ux3326.c against a model of the chip, with its own clock:
 *   cc -std=gnu11 -Wall -Wextra -I../src test_ux3326.c
 */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

static int sim_ioctl(int fd, unsigned long cmd, ...);
static int sim_clock(int id, struct timespec *ts);
static int sim_nanosleep(const struct timespec *t, struct timespec *left);

#define UX3326_CAL_DIR "test_ux3326.dir"
#define ioctl sim_ioctl
#define clock_gettime sim_clock
#define nanosleep sim_nanosleep
#include "../src/ux3326.c"

static struct fttr_ctx ctx;
static struct ux3326_ctx *const b = &ctx.bosa;
static uint8_t regs[256];
static int64_t now_ms = 1000000;
static unsigned int writes, fail_reg, drop_reg, drops;

static int sim_clock(int id, struct timespec *ts)
{
	(void)id;
	ts->tv_sec = now_ms / 1000;
	ts->tv_nsec = now_ms % 1000 * 1000000;
	return 0;
}

static int sim_nanosleep(const struct timespec *t, struct timespec *left)
{
	(void)left;
	now_ms += t->tv_sec * 1000 + t->tv_nsec / 1000000;
	return 0;
}

static int sim_ioctl(int fd, unsigned long cmd, ...)
{
	struct i2c_rdwr_ioctl_data *d;
	va_list ap;

	(void)fd;
	assert(cmd == I2C_RDWR);
	va_start(ap, cmd);
	d = va_arg(ap, struct i2c_rdwr_ioctl_data *);
	va_end(ap);
	if (d->nmsgs == 2) {
		d->msgs[1].buf[0] = regs[d->msgs[0].buf[0]];
		return 2;
	}
	assert(d->msgs[0].len == 2);
	if (d->msgs[0].buf[0] == fail_reg) {
		errno = EIO;
		return -1;
	}
	writes++;
	if (d->msgs[0].buf[0] == drop_reg && drops) {
		drops--;
		return 1;
	}
	regs[d->msgs[0].buf[0]] = d->msgs[0].buf[1];
	return 1;
}

/* The other files */
int zx201_reg_read(struct fttr_ctx *c, uint32_t r, uint32_t *v) { (void)c; (void)r; (void)v; return -1; }
int zx201_reg_write(struct fttr_ctx *c, uint32_t r, uint32_t v) { (void)c; (void)r; (void)v; return -1; }
int ux3326s_init(struct fttr_ctx *c, const char *p) { (void)c; (void)p; return -1; }
void ux3326s_poll(struct fttr_ctx *c) { (void)c; }
void ux3326s_sample_ddm(struct ux3326_ctx *c) { (void)c; }
void ux3326s_diag_dump(struct ux3326_ctx *c) { (void)c; }
const char *ux3326s_cal_problem(const struct ux3326_ctx *c) { (void)c; return NULL; }

static void put16(unsigned int off, unsigned int v)
{
	b->cal_buf[off] = (uint8_t)v;
	b->cal_buf[off + 1U] = (uint8_t)(v >> 8);
}

static unsigned int reg10(uint8_t r)
{
	return (unsigned int)regs[r] << 2 | regs[r + 1U];
}

static unsigned int mod_at(unsigned int i) { return 170U + i * 2U; }
static unsigned int apd_at(unsigned int i) { return 300U + i; }

/* Tables as the known units have them: modulation and APD in use */
static void base(void)
{
	memset(&ctx, 0, sizeof(ctx));
	memset(regs, 0, sizeof(regs));
	ctx.periph_fd = -1;
	b->i2c_fd = 5;
	b->chip = FTTR_BOB_UX3326;
	b->last_lut_idx = -1;
	fail_reg = drop_reg = 0x100U;
	for (uint8_t r = 0; r < 0x28U; r++)
		b->cal_buf[r] = (uint8_t)(r + 0x40U);
	b->cal_buf[0x04] = b->cal_buf[0x05] = 0;
	b->cal_buf[0x06] = 220U >> 2;
	b->cal_buf[0x07] = 220U & 3U;
	b->cal_buf[0x1e] = 360U >> 2;
	b->cal_buf[0x1f] = 360U & 3U;
	b->cal_buf[0x08] = 200U >> 2;
	b->cal_buf[0x09] = 200U & 3U;
	for (unsigned int i = 0; i < 84U; i++) {
		put16(0x0e0U + 2U * i, mod_at(i));
		put16(0x188U + 2U * i, apd_at(i));
		put16(0x230U + 2U * i, 130U);
	}
	b->cal_buf[0x539] = b->cal_buf[0x53b] = 1;
	ux3326_put_le_double(&b->cal_buf[0x4d8], 1.0);
	ux3326_put_le_double(&b->cal_buf[0x4e8], 1.0);
	ux3326_put_le_double(&b->cal_buf[0x4f0], -32768.0);
	ux3326_put_le_double(&b->cal_buf[0x4f8], 1.0);
	ux3326_put_le_double(&b->cal_buf[0x508], 1.0);
	b->cal_loaded = true;
}

static void set_temp(double t)
{
	const unsigned int raw = (unsigned int)(t * 256.0 + 32768.0);

	regs[0x2e] = (uint8_t)(raw >> 8);
	regs[0x2f] = (uint8_t)raw;
}

static unsigned int poll(int ms)
{
	const unsigned int w = writes;

	now_ms += ms;
	ux3326_poll_ddm_and_lut(&ctx);
	return writes - w;
}

static void test_index(void)
{
	static const int t[][2] = {
		{ -100, 0 }, { -39, 0 }, { -38, 1 }, { -37, 1 }, { -36, 2 }, { 0, 20 },
		{ 25, 32 }, { 26, 33 }, { 125, 82 }, { 126, 83 }, { 127, 83 }, { 200, 83 }
	};

	for (unsigned int i = 0; i < sizeof(t) / sizeof(t[0]); i++)
		assert(ux3326_lut_index(t[i][0]) == t[i][1]);
}

static void test_compensation(void)
{
	base();
	ux3326_lut_setup(b);
	assert(b->lut_mask == 0x6U);
	/* Nothing before the static block is in place */
	set_temp(40.0);
	assert(!poll(5000));
	assert(!ux3326_program_static_init(b) && reg10(0x06) == 220U);
	assert(poll(0) == 4U && b->last_lut_idx == 40);
	assert(reg10(0x06) == mod_at(40) && reg10(0x1e) == apd_at(40));
	assert(reg10(0x08) == 200U && !reg10(0x04));	/* tables not enabled */
	/* The same entry: no write. Another one: not before 5 s are over */
	set_temp(41.9);
	assert(!poll(5000));
	set_temp(60.0);
	assert(poll(0) == 4U && reg10(0x06) == mod_at(50));
	set_temp(62.0);
	assert(!poll(2000) && !poll(2000) && poll(2000) == 4U);
	assert(reg10(0x06) == mod_at(51) && reg10(0x1e) == apd_at(51));
	/* Negative temperatures are cut towards zero, as in stock */
	set_temp(-9.5);
	assert(poll(5000) == 4U && b->last_lut_idx == ((-9 + 38) >> 1) + 1);

	/* No trustworthy reading: nothing changes */
	regs[0x2e] = regs[0x2f] = 0xff;
	assert(!poll(5000));
	regs[0x2e] = regs[0x2f] = 0;
	assert(!poll(5000));
	set_temp(20.0);
	ux3326_put_le_double(&b->cal_buf[0x4e8], (double)NAN);
	assert(!poll(5000));
	ux3326_put_le_double(&b->cal_buf[0x4e8], 3.0);
	assert(!poll(5000));
	ux3326_put_le_double(&b->cal_buf[0x4e8], 1.0);

	/* A failed write is made up for, all tables */
	fail_reg = 0x1e;
	assert(poll(5000) == 2U && b->last_lut_idx == -1);
	fail_reg = 0x100U;
	assert(poll(1000) == 4U && reg10(0x1e) == apd_at(30) && b->last_lut_idx == 30);
}

/* A restart of the daemon and the periodic check leave the values alone;
 * a chip that lost its registers gets all of them back
 */
static void test_static_block(void)
{
	base();
	ux3326_lut_setup(b);
	assert(!ux3326_program_static_init(b));
	set_temp(40.0);
	poll(0);
	assert(ux3326_init_block_matches(b, false) && !ux3326_init_block_matches(b, true));
	for (int i = 0; i < 40; i++)
		assert(!poll(2000));
	regs[0x10]++;
	assert(!ux3326_init_block_matches(b, false));
	memset(regs, 0, 0x28U);
	for (int i = 0; i < 16; i++)
		poll(2000);
	assert(ux3326_init_block_matches(b, false) && reg10(0x06) == mod_at(40));

	/* A write that got lost is seen and made again, once */
	base();
	drop_reg = 0x10;
	drops = 1;
	writes = 0;
	assert(!ux3326_program_static_init(b) && writes == 80U);
	assert(ux3326_init_block_matches(b, true));
	writes = 0;
	assert(!ux3326_program_static_init(b) && writes == 40U);

	/* The APC table in use: 0x08 no longer says anything about a reset */
	base();
	b->cal_buf[0x53a] = 1;
	ux3326_lut_setup(b);
	assert(b->lut_mask == 0xeU && !ux3326_program_static_init(b));
	set_temp(40.0);
	assert(poll(0) == 6U && reg10(0x08) == 130U);
	for (int i = 0; i < 40; i++)
		assert(!poll(2000));
}

static void test_bad_tables(void)
{
	static const struct { unsigned int off, val; } bad[] = {
		{ 0x0e0, 0 }, { 0x0e0 + 2 * 83, 0xffff }, { 0x0e0 + 2 * 40, 0x3ff },
		{ 0x0e0 + 2 * 40, 109 }, { 0x0e0 + 2 * 83, 358 }, { 0x0e0 + 2 * 40, 300 },
	};

	for (unsigned int i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		base();
		put16(bad[i].off, bad[i].val);
		ux3326_lut_setup(b);
		assert(b->lut_mask == 0x4U);
		assert(!ux3326_program_static_init(b));
		/* The laser keeps the factory's fixed value, the APD table runs */
		for (int t = -40; t < 127; t += 3) {
			set_temp(t);
			poll(5000);
			assert(reg10(0x06) == 220U);
		}
		assert(reg10(0x1e) == apd_at(82));	/* 125 C */
	}
	/* Enabled without a fixed value to compare with */
	base();
	b->cal_buf[0x538] = 1;
	for (unsigned int i = 0; i < 84U; i++)
		put16(0x38U + 2U * i, 100U);
	ux3326_lut_setup(b);
	assert(b->lut_mask == 0x6U);
	/* No flags (also the INI file), or the other chip */
	base();
	b->cal_buf[0x539] = b->cal_buf[0x53b] = 0;
	ux3326_lut_setup(b);
	assert(!b->lut_mask && !ux3326_program_static_init(b));
	set_temp(80.0);
	assert(!poll(5000));
	base();
	b->chip = FTTR_BOB_UX3326S;
	ux3326_lut_setup(b);
	assert(!b->lut_mask);
}

int main(void)
{
	test_index();
	test_compensation();
	test_static_block();
	test_bad_tables();
	printf("ux3326: passed\n");
	return 0;
}

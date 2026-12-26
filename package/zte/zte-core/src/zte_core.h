/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ZTE_CORE_H
#define ZTE_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/ioctl.h>

#ifdef __linux__
#include <linux/types.h>
#else
typedef uint8_t  __u8;
typedef uint16_t __u16;
typedef uint32_t __u32;
typedef uint64_t __u64;
typedef int32_t  __s32;
#endif

#include <zte/zte_npu_v2_uapi.h>

/* Dynamic bounds-checked string/JSON builder */
struct zc_buf {
	char *data;
	size_t len;
	size_t cap;
	bool oom;
};

void zc_buf_init(struct zc_buf *b, size_t init_cap);
void zc_buf_free(struct zc_buf *b);
void zc_buf_clear(struct zc_buf *b);
void zc_buf_puts(struct zc_buf *b, const char *s);
void zc_buf_putn(struct zc_buf *b, const char *s, size_t n);
void zc_buf_json_str(struct zc_buf *b, const char *s);
void zc_buf_printf(struct zc_buf *b, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));

/* Integrity & timing utility helpers */
void zc_secure_zero(void *ptr, size_t len);
uint32_t zc_crc32_ieee_update(uint32_t state, const uint8_t *buf, size_t len);
uint32_t zc_crc32_ieee(const uint8_t *buf, size_t len);
uint64_t zc_mono_ns(void);

/* /dev/zte-npu-v2 device & mockable ioctl wrapper */
typedef int (*zc_npu_ioctl_fn)(unsigned long req, void *arg);
void zc_set_npu_ioctl_mock(zc_npu_ioctl_fn fn);
void zc_set_root_prefix(const char *prefix);
const char *zc_root_prefix(void);
const char *zc_rel_path(const char *abs_path, char *buf, size_t buf_sz);

int zc_npu_ctl_open(bool writable);
void zc_npu_ctl_close(int fd);
int zc_npu_ctl_ioctl(int fd, unsigned long req, void *arg);
int zc_npu_ctl_call(unsigned long req, void *arg, bool writable);
int zc_npu_sqm_cmd(const char *cmd_text, size_t cmd_len);

/* Lightweight zero-fork UCI configuration parser */
struct zc_uci_opt {
	char *key;
	char *val;
	bool is_list;
	struct zc_uci_opt *next;
};

struct zc_uci_sec {
	char *type;
	char *name;
	struct zc_uci_opt *opts;
	struct zc_uci_sec *next;
};

struct zc_uci_doc {
	struct zc_uci_sec *secs;
};

int zc_uci_load(const char *path, struct zc_uci_doc *doc);
void zc_uci_free(struct zc_uci_doc *doc);
const struct zc_uci_sec *zc_uci_find_named(const struct zc_uci_doc *doc,
					   const char *type, const char *name);
const char *zc_uci_get(const struct zc_uci_sec *sec, const char *key,
		       const char *defval);
bool zc_uci_get_bool(const struct zc_uci_sec *sec, const char *key, bool defval);
uint32_t zc_uci_get_u32(const struct zc_uci_sec *sec, const char *key,
			uint32_t defval);

/* Subprocess helpers (zero temp files) */
int zc_exec_pipe_stdin(char *const argv[], const char *input, size_t input_len);
int zc_exec_capture(char *const argv[], struct zc_buf *out);
int zc_uci_run_batch(const char * const *cmds, size_t count);

/* Shared WAN physical port discovery & standalone utility entry points */
int zte_client_limits_main(int argc, char **argv);
int zx279133_wan_ports_main(int argc, char **argv);
void zc_collect_wan_phys_ports(struct zte_npu_wan_ports_req *req_out);
bool zc_is_usb_wan_ifname(const char *ifname);

#endif /* ZTE_CORE_H */

/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * audit_persist.c - optional JSONL audit history on persistent storage (P2)
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "audit_persist.h"

#define PERSIST_FILE_PREFIX "audit-"
#define PERSIST_FILE_SUFFIX ".jsonl"
#define PERSIST_CLEANUP_NS (60ULL * 1000000000ULL)
#define PERSIST_SYNC_NS (30ULL * 1000000000ULL)

struct outbuf {
	char *data;
	size_t len;
	size_t cap;
};

static int outbuf_append(struct outbuf *o, const char *s, size_t n)
{
	if (o->len + n + 1 > o->cap) {
		size_t cap = o->cap ? o->cap : 4096;
		char *p;

		while (cap < o->len + n + 1)
			cap *= 2;
		p = realloc(o->data, cap);
		if (!p)
			return -1;
		o->data = p;
		o->cap = cap;
	}
	memcpy(o->data + o->len, s, n);
	o->len += n;
	o->data[o->len] = '\0';
	return 0;
}

void zam_persist_date_tag(uint64_t wall_ns, char *buf, size_t len)
{
	time_t t = (time_t)(wall_ns / 1000000000ULL + 8ULL * 3600ULL);
	struct tm tm;

	if (!buf || len < 9)
		return;
	if (!gmtime_r(&t, &tm) || tm.tm_year + 1900 < 1970) {
		snprintf(buf, len, "00000000");
		return;
	}
	snprintf(buf, len, "%04d%02d%02d", tm.tm_year + 1900, tm.tm_mon + 1,
		 tm.tm_mday);
}

/*
 * Create every missing component of `path` with mode 0700 (like mkdir -p),
 * ignoring EEXIST and tightening the permissions afterwards.  /etc itself is
 * normally present; /etc/zte-audit may not exist on a fresh install and a
 * single mkdir("/etc/zte-audit/history") would fail with ENOENT (W29 bug).
 */
static int mkdir_p(const char *path, mode_t mode)
{
	char tmp[256];
	struct stat st;
	size_t len;
	char *q;

	if (!path || !*path) {
		errno = EINVAL;
		return -1;
	}
	len = strlen(path);
	if (len >= sizeof(tmp)) {
		errno = ENAMETOOLONG;
		return -1;
	}
	memcpy(tmp, path, len + 1);
	while (len > 1 && tmp[len - 1] == '/')
		tmp[--len] = '\0';
	for (q = tmp + 1;; q++) {
		char saved = *q;

		if (saved != '/' && saved != '\0')
			continue;
		*q = '\0';
		if (mkdir(tmp, mode) == 0) {
			/* Never widen/narrow a pre-existing parent such as /etc.
			 * Only directories this helper created get the requested
			 * mode; /etc itself is always skipped explicitly. */
			if (strcmp(tmp, "/etc") != 0)
				(void)chmod(tmp, mode);
		} else if (errno != EEXIST) {
			return -1;
		} else if (stat(tmp, &st) != 0 || !S_ISDIR(st.st_mode)) {
			errno = ENOTDIR;
			return -1;
		} else if (!saved) {
			/* Target directory: enforce the intended mode. */
			(void)chmod(tmp, mode);
		}
		*q = saved;
		if (!saved)
			break;
	}
	return 0;
}

static int ensure_dir(struct zam_persist *p)
{
	return mkdir_p(p->dir, 0700);
}

static void set_error(struct zam_persist *p, const char *what)
{
	int err = errno;

	p->errors++;
	snprintf(p->last_error, sizeof(p->last_error), "%s: errno=%d (%s)",
		 what, err, strerror(err));
}

static int flush_group(struct zam_persist *p, const char *tag,
		       const struct outbuf *o, uint32_t recs,
		       uint64_t now_wall_ns)
{
	char path[256];
	struct stat st;
	ssize_t off = 0;
	int fd;
	uint64_t old_size;

	if (!o->len)
		return 0;
	snprintf(path, sizeof(path), "%s/" PERSIST_FILE_PREFIX "%s"
		 PERSIST_FILE_SUFFIX, p->dir, tag);
	fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
	if (fd < 0) {
		set_error(p, "open history file");
		return -1;
	}
	(void)fchmod(fd, 0600);
	if (fstat(fd, &st) != 0) {
		set_error(p, "stat history file");
		close(fd);
		return -1;
	}
	old_size = (uint64_t)st.st_size;
	/* Hard capacity cap: never let one day's file grow past max_mb. */
	if ((uint64_t)st.st_size + o->len > (uint64_t)p->max_mb * 1024ULL * 1024ULL) {
		close(fd);
		p->dropped += recs;
		p->errors++;
		snprintf(p->last_error, sizeof(p->last_error),
			 "history capacity reached (%u MiB)", p->max_mb);
		return -1;
	}
	while ((size_t)off < o->len) {
		ssize_t n = write(fd, o->data + off, o->len - (size_t)off);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			set_error(p, "write history file");
			close(fd);
			return -1;
		}
		off += n;
	}
	/* Coalesce fdatasync to <= 1 per 30 s: SPI-NAND page write
	 * amplification matters more than losing a few seconds of audit history
	 * on a power cut. */
	{
		struct timespec ts;
		uint64_t mono = 0;

		if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
			mono = (uint64_t)ts.tv_sec * 1000000000ULL +
			       (uint64_t)ts.tv_nsec;
		if (!p->last_sync_ns || mono - p->last_sync_ns >= PERSIST_SYNC_NS) {
			if (fdatasync(fd) != 0) {
				set_error(p, "fdatasync history file");
				close(fd);
				return -1;
			}
			p->last_sync_ns = mono;
		}
	}
	close(fd);
	p->records += recs;
	p->bytes += o->len;
	/* A previously absent/empty file has just been created with this batch. */
	if (old_size == 0)
		p->files++;
	p->last_write_ns = now_wall_ns;
	p->last_error[0] = '\0';
	return (int)recs;
}

static int is_history_name(const char *name, char tag[9])
{
	size_t n = strlen(name);

	if (n != strlen(PERSIST_FILE_PREFIX) + 8 +
			 strlen(PERSIST_FILE_SUFFIX))
		return 0;
	if (strncmp(name, PERSIST_FILE_PREFIX, strlen(PERSIST_FILE_PREFIX)))
		return 0;
	if (strcmp(name + strlen(PERSIST_FILE_PREFIX) + 8,
		   PERSIST_FILE_SUFFIX))
		return 0;
	memcpy(tag, name + strlen(PERSIST_FILE_PREFIX), 8);
	tag[8] = '\0';
	for (size_t i = 0; i < 8; i++)
		if (tag[i] < '0' || tag[i] > '9')
			return 0;
	return 1;
}

int zam_persist_cleanup(struct zam_persist *p, uint64_t now_wall_ns)
{
	char cutoff[16];
	struct {
		char tag[9];
		uint64_t size;
	} files[64];
	uint32_t nfiles = 0;
	uint64_t total = 0;
	DIR *d;
	struct dirent *de;
	int rc = 0;

	if (!p || !p->enabled)
		return 0;
	/* Keep today + (retain_days - 1) previous UTC+8 days. */
	zam_persist_date_tag(now_wall_ns -
				     (uint64_t)(p->retain_days - 1) * 86400000000000ULL,
			     cutoff, sizeof(cutoff));
	d = opendir(p->dir);
	if (!d) {
		set_error(p, "opendir history");
		return -1;
	}
	while ((de = readdir(d)) != NULL) {
		char tag[9];
		char path[512];
		struct stat st;

		if (!is_history_name(de->d_name, tag))
			continue;
		if (strcmp(tag, cutoff) < 0) {
			snprintf(path, sizeof(path), "%s/%s", p->dir,
				 de->d_name);
			if (unlink(path) != 0 && errno != ENOENT) {
				set_error(p, "unlink history file");
				rc = -1;
				continue;
			}
			continue;
		}
		if (nfiles >= sizeof(files) / sizeof(files[0]))
			continue;
		snprintf(path, sizeof(path), "%s/%s", p->dir, de->d_name);
		if (stat(path, &st) == 0) {
			memcpy(files[nfiles].tag, tag, 9);
			files[nfiles].size = (uint64_t)st.st_size;
			total += (uint64_t)st.st_size;
			nfiles++;
		}
	}
	closedir(d);
	/* Oldest first: drop files until the directory fits max_mb (keep the
	 * newest/today file even if it alone exceeds the cap). */
	for (uint32_t i = 0; i < nfiles && total > (uint64_t)p->max_mb * 1024ULL * 1024ULL; i++) {
		uint32_t oldest = i;

		for (uint32_t j = i + 1; j < nfiles; j++)
			if (strcmp(files[j].tag, files[oldest].tag) < 0)
				oldest = j;
		if (oldest != i) {
			char tag[9];
			uint64_t size = files[i].size;

			memcpy(tag, files[i].tag, sizeof(tag));
			memcpy(files[i].tag, files[oldest].tag,
			       sizeof(files[i].tag));
			files[i].size = files[oldest].size;
			memcpy(files[oldest].tag, tag, sizeof(files[oldest].tag));
			files[oldest].size = size;
		}
		{
			char path[512];

			snprintf(path, sizeof(path), "%s/" PERSIST_FILE_PREFIX
				 "%.8s" PERSIST_FILE_SUFFIX, p->dir,
				 files[i].tag);
			if (unlink(path) != 0 && errno != ENOENT) {
				set_error(p, "unlink history file (capacity)");
				rc = -1;
				continue;
			}
			total -= files[i].size;
		}
	}
	p->files = 0;
	p->bytes = 0;
	d = opendir(p->dir);
	if (d) {
		while ((de = readdir(d)) != NULL) {
			char tag[9];
			char path[512];
			struct stat st;

			if (!is_history_name(de->d_name, tag))
				continue;
			snprintf(path, sizeof(path), "%s/%s", p->dir,
				 de->d_name);
			if (stat(path, &st) == 0) {
				p->files++;
				p->bytes += (uint64_t)st.st_size;
			}
		}
		closedir(d);
	}
	p->last_cleanup_ns = now_wall_ns;
	return rc;
}

/* Count newline-terminated history lines across the retained files.  Called
 * only when persistence is (re)configured/starting, so status.records reflects
 * the history already on flash instead of reporting 0 after every daemon
 * restart. */
static uint64_t count_history_lines(const char *dir)
{
	struct dirent *de;
	uint64_t lines = 0;
	DIR *d;

	if (!dir || !(d = opendir(dir)))
		return 0;
	while ((de = readdir(d)) != NULL) {
		char tag[9];
		char path[512];
		char buf[4096];
		ssize_t n;
		int fd;

		if (!is_history_name(de->d_name, tag))
			continue;
		snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
		fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			continue;
		while ((n = read(fd, buf, sizeof(buf))) > 0) {
			ssize_t i;

			for (i = 0; i < n; i++)
				if (buf[i] == '\n')
					lines++;
		}
		close(fd);
	}
	closedir(d);
	return lines;
}

int zam_persist_configure(struct zam_persist *p, int enabled, int retain_days,
			  int max_mb)
{
	if (!p)
		return -1;
	pthread_mutex_lock(&p->lock);
	p->enabled = !!enabled;
	if (retain_days >= ZAM_RETAIN_DAYS_MIN &&
	    retain_days <= ZAM_RETAIN_DAYS_MAX)
		p->retain_days = (uint32_t)retain_days;
	if (max_mb >= ZAM_MAX_MB_MIN && max_mb <= ZAM_MAX_MB_MAX)
		p->max_mb = (uint32_t)max_mb;
	if (!p->enabled) {
		pthread_mutex_unlock(&p->lock);
		return 0;
	}
	if (ensure_dir(p) != 0) {
		set_error(p, "mkdir history dir");
		p->enabled = 0;
		pthread_mutex_unlock(&p->lock);
		return -1;
	}
	/* Directory is usable now: drop a stale error from an earlier attempt so
	 * status.persist reports enabled=true / last_error="". */
	p->last_error[0] = '\0';
	/* Refresh files/bytes from the existing history directory immediately
	 * (status is polled within seconds after a daemon restart; waiting for the
	 * 60 s cleanup tick would report files=0/bytes=0 in the meantime).  This
	 * also enforces retention on startup. */
	(void)zam_persist_cleanup(p, zam_real_ns_now());
	p->records = count_history_lines(p->dir);
	pthread_mutex_unlock(&p->lock);
	return 0;
}

int zam_persist_write_updates(struct zam_persist *p,
			      const struct zam_persist_update *ups, uint32_t n,
			      uint64_t now_wall_ns)
{
	struct outbuf o = { 0 };
	char tag[16];
	char tbuf[32];
	int r;

	if (!p || !ups || !n)
		return 0;
	pthread_mutex_lock(&p->lock);
	if (!p->enabled) {
		pthread_mutex_unlock(&p->lock);
		return 0;
	}
	if (ensure_dir(p) != 0) {
		set_error(p, "mkdir history dir");
		pthread_mutex_unlock(&p->lock);
		return -1;
	}
	zam_persist_date_tag(now_wall_ns, tag, sizeof(tag));
	zam_format_time(now_wall_ns, tbuf, sizeof(tbuf));
	for (uint32_t i = 0; i < n; i++) {
		char line[256];
		int len = snprintf(line, sizeof(line),
				   "{\"seq\":%u,\"bytes\":%llu,\"pkts\":%llu,"
				   "\"action\":\"update\","
				   "\"run\":%llu,"
				   "\"time\":\"%s\"}\n",
				   ups[i].seq, (unsigned long long)ups[i].bytes,
				   (unsigned long long)ups[i].pkts,
				   (unsigned long long)p->run_id, tbuf);

		if (len <= 0 || (size_t)len >= sizeof(line) ||
		    outbuf_append(&o, line, (size_t)len) != 0) {
			p->dropped++;
			continue;
		}
	}
	r = flush_group(p, tag, &o, n, now_wall_ns);
	free(o.data);
	pthread_mutex_unlock(&p->lock);
	return r;
}

int zam_persist_write(struct zam_persist *p, const struct zam_rec *recs,
		      uint32_t n, const struct zam_enrich *e,
		      const struct zam_cfg *cfg, uint64_t now_wall_ns)
{
	struct outbuf o = { 0 };
	char cur_tag[16] = "";
	uint32_t group_recs = 0;
	uint32_t written = 0;
	uint64_t now_mono_ns = 0; /* only for cleanup throttling */
	int ret = 0;

	if (!p)
		return -1;
	{
		struct timespec ts;

		if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
			now_mono_ns = (uint64_t)ts.tv_sec * 1000000000ULL +
				      (uint64_t)ts.tv_nsec;
	}
	pthread_mutex_lock(&p->lock);
	if (!p->enabled || !n) {
		pthread_mutex_unlock(&p->lock);
		return 0;
	}
	if (ensure_dir(p) != 0) {
		set_error(p, "mkdir history dir");
		pthread_mutex_unlock(&p->lock);
		return -1;
	}
	for (uint32_t i = 0; i < n; i++) {
		char tag[16];
		char *line;

		zam_persist_date_tag(recs[i].wall_ns, tag, sizeof(tag));
		if (cur_tag[0] && strcmp(tag, cur_tag)) {
			int r = flush_group(p, cur_tag, &o, group_recs,
					    now_wall_ns);

			if (r < 0)
				ret = -1;
			else
				written += (uint32_t)r;
			o.len = 0;
			group_recs = 0;
		}
		snprintf(cur_tag, sizeof(cur_tag), "%s", tag);
		line = zam_json_record_line(&recs[i], e, cfg);
		if (!line) {
			p->dropped++;
			continue;
		}
		{
			size_t llen = strlen(line);
			char *wrapped;
			int wlen;

			if (llen && line[llen - 1] == '}') {
				wrapped = malloc(llen + 64);
				wlen = wrapped ? snprintf(wrapped, llen + 64,
					"%.*s,\"run\":%llu}",
					(int)(llen - 1), line,
					(unsigned long long)p->run_id) : -1;
			} else {
				wrapped = NULL;
				wlen = -1;
			}
			free(line);
			if (!wrapped || wlen <= 0 ||
			    outbuf_append(&o, wrapped, (size_t)wlen) != 0 ||
			    outbuf_append(&o, "\n", 1) != 0) {
				free(wrapped);
				p->dropped++;
				ret = -1;
				break;
			}
			free(wrapped);
		}
		group_recs++;
	}
	if (cur_tag[0] && group_recs && ret == 0) {
		int r = flush_group(p, cur_tag, &o, group_recs, now_wall_ns);

		if (r < 0)
			ret = -1;
		else
			written += (uint32_t)r;
	}
	free(o.data);
	if (now_mono_ns && ((now_mono_ns - p->last_cleanup_mono_ns >
			     PERSIST_CLEANUP_NS) || p->last_cleanup_mono_ns == 0))
		(void)zam_persist_cleanup(p, now_wall_ns);
	if (now_mono_ns)
		p->last_cleanup_mono_ns = now_mono_ns;
	pthread_mutex_unlock(&p->lock);
	if (ret < 0) {
		pthread_mutex_lock(&p->lock);
		p->dropped += n - written;
		pthread_mutex_unlock(&p->lock);
		return -1;
	}
	return (int)written;
}

void zam_persist_status(struct zam_persist *p, struct zam_persist_status *out)
{
	if (!out)
		return;
	memset(out, 0, sizeof(*out));
	if (!p)
		return;
	pthread_mutex_lock(&p->lock);
	out->enabled = p->enabled;
	out->retain_days = p->retain_days;
	out->max_mb = p->max_mb;
	out->records = p->records;
	out->files = p->files;
	out->bytes = p->bytes;
	out->dropped = p->dropped;
	out->errors = p->errors;
	out->last_write_ns = p->last_write_ns;
	snprintf(out->last_error, sizeof(out->last_error), "%s", p->last_error);
	snprintf(out->dir, sizeof(out->dir), "%s", p->dir);
	pthread_mutex_unlock(&p->lock);
}

void zam_persist_init(struct zam_persist *p, const char *dir)
{
	if (!p)
		return;
	memset(p, 0, sizeof(*p));
	pthread_mutex_init(&p->lock, NULL);
	snprintf(p->dir, sizeof(p->dir), "%s",
		 dir && *dir ? dir : ZAM_PERSIST_DIR_DEFAULT);
	p->retain_days = ZAM_DEFAULT_RETAIN_DAYS;
	p->max_mb = ZAM_DEFAULT_MAX_MB;
	/* History records are per ring generation (seq restarts on daemon/ring
	 * restart); a run id keeps those generations distinguishable without
	 * changing the audit record ABI/API. */
	p->run_id = (uint64_t)zam_real_ns_now();
}

void zam_persist_destroy(struct zam_persist *p)
{
	if (!p)
		return;
	pthread_mutex_destroy(&p->lock);
}

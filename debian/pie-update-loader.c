/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * usage: pie-update-loader [-q]
 *
 * Updates an existing loader on the disk the root is on. It reads
 * /usr/lib/u-boot/boards for the file whose compatible lists hw.target,
 * and passes over the files of other boards.
 * It checks the loader and its FIT. For rockchip it skips only vendor
 * storage at sectors 7168 to 7679, which must hold 0xff in the file.
 * For sunxi it checks the new SPL, skips a card with a loader at sector
 * 16 and preserves the bytes after the file in its last sector.
 * It does nothing on other boards, when the root is on no disk slice,
 * when the layout has no room for the loader or when it is up to date.
 * It accepts no GPT or PIE's GPT with the requested entry, if any.
 * It never writes the GPT or another partition.
 * It writes the loader, flushes the disk, and reads the bytes back.
 * It exits 1 if the write, the flush or the read-back fails, or the
 * bytes differ. From the write on, it ignores the hangup, interrupt,
 * broken pipe, quit, terminate and stop signals. It logs each failure, and
 * each write, to the system log too. With -q it prints nothing when it writes
 * nothing and nothing fails. On a ZFS root it holds /var/run/pie-zfsroot.lock,
 * the lock of pie-boot and softreboot, until it exits. It exits 1 and writes
 * nothing while another command holds that lock, or while the pool records
 * a protected trial: pie-boot cancel ends one.
 */
#include <sys/types.h>
#include <sys/disk.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <syslog.h>
#include <unistd.h>

#define BOARDS "/usr/lib/u-boot/boards"
#define PARTITION "/usr/libexec/pie-boot-partition"
#define CONTROLLER_LOCK "/var/run/pie-zfsroot.lock"
#define SECTOR 512
#define FIRST 32768
#define VENDOR 7168
#define VENDOR_END 7680
#define SPL_MAX (48 * 1024)
#define SPL_PAD (32 * 1024)
#define EGON_STAMP 0x5f0a6c39
#define GPT_BLOCKS 33
#define ENTRIES (128 * 128)
#define NOLOG (-1)

struct board {
	char loader[1024];
	unsigned int sector, first, last;
	int sunxi;
	unsigned char type[16], guid[16], name[72];
};

static const int held[] = { SIGHUP, SIGINT, SIGPIPE, SIGQUIT, SIGTERM, SIGTSTP };

static const unsigned char disk_guid[16] = {
	0xa7, 0x35, 0xca, 0x9a, 0x48, 0x0f, 0xbf, 0x51, 0x85, 0xe1, 0xce, 0x97, 0xd9, 0x28, 0x32, 0x84,
};

static void
say(FILE *f, int level, const char *fmt, va_list ap)
{
	va_list copy;

	va_copy(copy, ap);
	if (level != NOLOG)
		vsyslog(level, fmt, copy);
	va_end(copy);
	fputs("pie-update-loader: ", f);
	vfprintf(f, fmt, ap);
	fputc('\n', f);
	fflush(f);
}

static void
note(int level, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	say(stdout, level, fmt, ap);
	va_end(ap);
}

static int quiet;
static int controller_lock = -1;

static _Noreturn void
skip(const char *fmt, ...)
{
	va_list ap;

	if (!quiet) {
		va_start(ap, fmt);
		say(stderr, NOLOG, fmt, ap);
		va_end(ap);
	}
	exit(0);
}

static _Noreturn void
die(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	say(stderr, LOG_ERR, fmt, ap);
	va_end(ap);
	exit(1);
}

static void
persistent_root(void)
{
	char args[4096], *save = NULL, *word, pool[256], command[512], line[1024];
	struct statfs fs;
	size_t size = sizeof(args), length;
	FILE *pipe;
	const char *staged = getenv("DPKG_ROOT");

	if (staged != NULL && staged[0] != '\0')
		skip("a package root is staged; nothing written");
	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 || size == 0 || size > sizeof(args))
		skip("cannot confirm the boot mode; nothing written");
	args[size - 1] = '\0';
	for (word = strtok_r(args, " \t\r\n", &save); word != NULL; word = strtok_r(NULL, " \t\r\n", &save))
		if (strcmp(word, "pie_trial=1") == 0)
			skip("a protected trial is running; nothing written");
	if (statfs("/", &fs) != 0)
		skip("cannot identify the root; nothing written");
	if (strcmp(fs.f_fstypename, "zfs") != 0)
		return;
	length = strcspn(fs.f_mntfromname, "/");
	if (length == 0 || length >= sizeof(pool) || fs.f_mntfromname[length] != '/')
		skip("cannot identify the root pool; nothing written");
	memcpy(pool, fs.f_mntfromname, length);
	pool[length] = '\0';
	for (size_t i = 0; i != length; ++i)
		if (!((pool[i] >= 'A' && pool[i] <= 'Z') || (pool[i] >= 'a' && pool[i] <= 'z') ||
		    (pool[i] >= '0' && pool[i] <= '9') || strchr("_.:-", pool[i]) != NULL))
			skip("the root pool name is not supported; nothing written");
	if (setenv("PATH", "/usr/sbin:/usr/bin:/sbin:/bin", 1) != 0)
		die("cannot set the command path");
	controller_lock = open(CONTROLLER_LOCK, O_RDONLY | O_CREAT | O_EXLOCK | O_NONBLOCK | O_CLOEXEC, 0644);
	if (controller_lock < 0 && (errno == EWOULDBLOCK || errno == EAGAIN))
		die("another root or trial command holds %s; nothing written", CONTROLLER_LOCK);
	if (controller_lock < 0)
		die("cannot lock %s: %s; nothing written", CONTROLLER_LOCK, strerror(errno));
	snprintf(command, sizeof(command),
	    "zpool get -H -o property,value bootfs,pie:trialroot,pie:trialrecoverysnapshot %s", pool);
	pipe = popen(command, "r");
	if (pipe == NULL)
		skip("cannot query persistent bootfs; nothing written");
	int bootfs = 0, trial = 0, lines = 0, bad = 0;
	while (fgets(line, sizeof(line), pipe) != NULL) {
		line[strcspn(line, "\r\n")] = '\0';
		char *value = strchr(line, '\t');
		lines++;
		if (value == NULL) {
			bad = 1;
			continue;
		}
		*value++ = '\0';
		if (strcmp(line, "bootfs") == 0)
			bootfs = strcmp(value, fs.f_mntfromname) == 0;
		else if (strcmp(value, "-") != 0 && value[0] != '\0')
			trial = 1;
	}
	int status = pclose(pipe);
	if (status != 0 || lines != 3 || bad)
		die("cannot read the pool's trial state; nothing written");
	if (trial)
		die("a protected trial is armed or kept; pie-boot cancel ends it; nothing written");
	if (!bootfs)
		skip("the running root is not confirmed as persistent bootfs; nothing written");
}

static uint32_t
le32(const unsigned char *p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t
le64(const unsigned char *p)
{
	return le32(p) | (uint64_t)le32(p + 4) << 32;
}

static uint32_t
crc32(const unsigned char *p, size_t n)
{
	uint32_t c = 0xffffffff;
	int k;

	while (n--) {
		c ^= *p++;
		for (k = 0; k < 8; k++)
			c = (c >> 1) ^ (0xedb88320 & -(c & 1));
	}
	return ~c;
}

struct region {
	size_t offset, length;
};

static int
pie_gpt(const unsigned char *h, uint64_t count, uint64_t root, const struct board *b,
    const struct region *regions, size_t n)
{
	const unsigned char *e = h + SECTOR;
	unsigned char check[92];
	uint64_t alt = le64(h + 32);
	static const unsigned char none[16];
	int found = 0;

	memcpy(check, h, sizeof(check));
	memset(check + 16, 0, 4);
	if (le32(h + 8) != 0x10000 || le32(h + 12) != 92 || crc32(check, 92) != le32(h + 16) ||
	    le32(h + 20) != 0 || le64(h + 24) != 1 || alt < FIRST || alt >= count ||
	    le64(h + 40) != 34 || le64(h + 48) != alt - 33 || memcmp(h + 56, disk_guid, 16) != 0 ||
	    le64(h + 72) != 2 || le32(h + 80) != 128 || le32(h + 84) != 128 ||
	    crc32(e, ENTRIES) != le32(h + 88))
		return 0;
	for (size_t i = 92; i < SECTOR; i++)
		if (h[i] != 0)
			return 0;
	for (const unsigned char *p = e; p < e + ENTRIES; p += 128) {
		if (memcmp(p, none, 16) == 0)
			continue;
		uint64_t first = le64(p + 32), end = le64(p + 40);
		if (first < 34 || end < first || end > alt - 33 || end >= root)
			return 0;
		for (const unsigned char *q = e; q < p; q += 128)
			if (memcmp(q, none, 16) != 0 && le64(q + 32) <= end && le64(q + 40) >= first)
				return 0;
		if (b->first && !memcmp(p + 16, b->guid, 16)) {
			if (found || first != b->first || end != b->last || le64(p + 48) ||
			    memcmp(p, b->type, 16) || memcmp(p + 56, b->name, sizeof(b->name)))
				return 0;
			found = 1;
			continue;
		}
		for (size_t i = 0; i < n; i++) {
			size_t off = b->sector * SECTOR + regions[i].offset;
			if (end >= off / SECTOR && first < (off + regions[i].length) / SECTOR)
				return 0;
		}
	}
	return !b->first || found;
}

static const char *
read_at(int fd, unsigned char *buf, size_t len, off_t off)
{
	static char why[64];
	size_t done = 0;

	while (done < len) {
		ssize_t n = pread(fd, buf + done, len - done, off + done);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0)
			return strerror(errno);
		if (n == 0) {
			snprintf(why, sizeof(why), "it ends before byte %lld", (long long)(off + done));
			return why;
		}
		done += n;
	}
	return NULL;
}

static struct stat
trusted(int fd, const char *path, int directory)
{
	struct stat st;

	if (fd < 0 || fstat(fd, &st) != 0)
		die("cannot open %s: %s", path, strerror(errno));
	if (!(directory ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode)) ||
	    st.st_uid != 0 || (st.st_mode & 022) != 0)
		die("unsafe type, owner or permissions on %s", path);
	return st;
}

static unsigned int
sector_number(const char *s)
{
	char *end;
	errno = 0;
	unsigned long n = strtoul(s, &end, 10);
	if (!isdigit((unsigned char)*s) || *end || errno || n < GPT_BLOCKS + 1 || n >= FIRST)
		die("invalid sector: %s", s);
	return n;
}

static void
parse_guid(const char *s, unsigned char *guid)
{
	static const unsigned char order[] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15 };
	static const unsigned char zero[16];
	const char *p = s;

	if (strlen(s) != 36)
		die("invalid GUID: %s", s);
	for (size_t i = 0; i < 16; i++) {
		if ((i == 4 || i == 6 || i == 8 || i == 10) && *p++ != '-')
			die("invalid GUID: %s", s);
		if (!isxdigit((unsigned char)p[0]) || !isxdigit((unsigned char)p[1]))
			die("invalid GUID: %s", s);
		char pair[] = { p[0], p[1], 0 };
		guid[order[i]] = strtoul(pair, NULL, 16);
		p += 2;
	}
	if (memcmp(guid, zero, 16) == 0)
		die("zero GUID");
}

static void
parse_partition(char *value, struct board *b)
{
	static const unsigned char common[15] = { 0x42, 0x45, 0x49, 0x50, 0x4f, 0x4f, 0x00, 0x40, 0x80 };
	char *part[5], *save = NULL;

	for (size_t i = 0; i < 5; i++) {
		part[i] = strtok_r(i ? NULL : value, " \t", &save);
		if (!part[i])
			die("incomplete loader partition");
	}
	if (strtok_r(NULL, " \t", &save) || strlen(part[0]) > 36 ||
	    !isalnum((unsigned char)part[0][0]) || strcasecmp(part[0], "misc") == 0)
		die("invalid loader partition");
	for (size_t i = 0; part[0][i]; i++) {
		unsigned char c = part[0][i];
		if (!isalnum(c) && c != '-' && c != '_')
			die("invalid partition name: %s", part[0]);
		b->name[2 * i] = c;
	}
	b->first = sector_number(part[1]);
	b->last = sector_number(part[2]);
	if (b->last < b->first)
		die("reversed loader partition");
	parse_guid(part[3], b->type);
	parse_guid(part[4], b->guid);
	if (memcmp(b->guid, common, sizeof(common)) == 0 && memchr("\x01\x0a\x0b", b->guid[15], 3))
		die("the GUID of a partition of every card: %s", part[4]);
}

static int
safe_path(const char *p)
{
	if (!isalnum((unsigned char)*p))
		return 0;
	for (; *p; p++) {
		if (*p == '/' && isalnum((unsigned char)p[1]))
			continue;
		if (!isalnum((unsigned char)*p) && !strchr("._+-", *p))
			return 0;
	}
	return 1;
}

static int
read_board(int dir, const char *name, const char *target, struct board *b)
{
	enum { COMPATIBLE, LOADER, FORMAT, SECTOR_KEY, BOOT, GPT, KEYS };
	static const char *keys[KEYS] = { "compatible", "loader", "format", "sector", "boot", "gpt" };
	char buf[4097], none[] = "", *fields[KEYS] = { NULL }, *lines = buf, *line, *save = NULL, *word;
	int match = 0, bad = 0;

	if ((!islower((unsigned char)*name) && !isdigit((unsigned char)*name)) ||
	    name[strspn(name, "abcdefghijklmnopqrstuvwxyz0123456789_-")] || !strcmp(name, "misc"))
		return 0;
	int fd = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
	struct stat st;
	if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != 0 || (st.st_mode & 022) != 0 ||
	    st.st_size <= 0 || st.st_size >= (off_t)sizeof(buf) || read_at(fd, (unsigned char *)buf, st.st_size, 0)) {
		note(LOG_WARNING, "passed over board file %s: unreadable, or not root's alone", name);
		if (fd >= 0)
			close(fd);
		return 0;
	}
	close(fd);
	for (off_t i = 0; i < st.st_size; i++)
		if (buf[i] != '\n' && buf[i] != '\t' && (buf[i] < ' ' || buf[i] > '~'))
			bad = 1;
	buf[st.st_size] = 0;
	while ((line = strsep(&lines, "\n")) != NULL) {
		if (!*line || *line == '#')
			continue;
		char *key = strsep(&line, "=");
		int i;
		for (i = 0; i < KEYS && strcmp(keys[i], key); i++)
			;
		if (i == KEYS || fields[i] || !line || !line[strspn(line, " \t")])
			bad = 1;
		else
			fields[i] = line;
	}
	for (word = strtok_r(fields[COMPATIBLE] ? fields[COMPATIBLE] : none, " \t", &save); word;
	    word = strtok_r(NULL, " \t", &save)) {
		if (!isalnum((unsigned char)*word) ||
		    word[strspn(word, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789,._+-")])
			bad = 1;
		if (strcmp(word, target) == 0)
			match++;
	}
	if (!match) {
		if (bad)
			note(LOG_WARNING, "passed over damaged board file %s", name);
		return 0;
	}
	for (int i = 0; i < GPT; i++)
		if (!fields[i])
			bad = 1;
	if (bad || match > 1)
		die("invalid, missing or repeated field in board file %s", name);
	for (word = strtok_r(fields[BOOT], " \t", &save); word; word = strtok_r(NULL, " \t", &save))
		if (!safe_path(word))
			die("invalid boot path in %s", name);
	if (*fields[LOADER] != '/' || !safe_path(fields[LOADER] + 1) || strlen(fields[LOADER]) >= sizeof(b->loader))
		die("invalid loader path in %s", name);
	strcpy(b->loader, fields[LOADER]);
	b->sunxi = strcmp(fields[FORMAT], "sunxi") == 0;
	if (!b->sunxi && strcmp(fields[FORMAT], "rockchip"))
		die("unknown format in %s", name);
	b->sector = sector_number(fields[SECTOR_KEY]);
	if (fields[GPT])
		parse_partition(fields[GPT], b);
	if (b->sector >= VENDOR || (!b->sunxi && b->first < VENDOR_END))
		die("invalid loader start or FIT partition in %s", name);
	return match;
}

static struct board
find_board(const char *target)
{
	struct board found = { 0 };
	int fd = open(BOARDS, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
	if (fd < 0 && errno == ENOENT)
		skip("no board files installed; nothing written");
	trusted(fd, BOARDS, 1);
	DIR *dir = fdopendir(fd);
	if (!dir)
		die("cannot open %s: %s", BOARDS, strerror(errno));
	for (;;) {
		errno = 0;
		struct dirent *e = readdir(dir);
		if (!e) {
			if (errno)
				die("cannot read %s: %s", BOARDS, strerror(errno));
			break;
		}
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
			continue;
		struct board b = { 0 };
		if (read_board(fd, e->d_name, target, &b)) {
			if (found.sector)
				die("two board files for %s", target);
			found = b;
		}
	}
	closedir(dir);
	if (!found.sector)
		skip("%s is not a board this loader is for; nothing written", target);
	return found;
}

static int
write_at(int fd, const unsigned char *buf, size_t len, off_t off)
{
	size_t done = 0;

	while (done < len) {
		ssize_t n = pwrite(fd, buf + done, len - done, off + done);
		if (n < 0 && errno == EINTR)
			continue;
		if (n == 0)
			errno = EIO;
		if (n <= 0)
			return -1;
		done += n;
	}
	return 0;
}

static int
egon_header(const unsigned char *p)
{
	return memcmp(p + 4, "eGON.BT0", 8) == 0;
}

static int
valid_spl(const unsigned char *p, size_t size)
{
	uint32_t length = le32(p + 16), sum = 0;

	if (!egon_header(p) || length < SECTOR || length % SECTOR != 0 || length > size ||
	    length > SPL_MAX)
		return 0;
	for (size_t k = 0; k < length; k += 4)
		sum += k == 12 ? EGON_STAMP : le32(p + k);
	return sum == le32(p + 12);
}

static int
has_fit(const unsigned char *data, size_t size, size_t off)
{
	if (off > size || size - off < 40 || memcmp(data + off, "\xd0\x0d\xfe\xed", 4) != 0)
		return 0;
	const unsigned char *p = data + off + 4;
	uint32_t length = (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
	return length >= 40 && length <= size - off;
}

static int
same(const unsigned char *a, const unsigned char *b, const struct region *regions, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		size_t off = regions[i].offset;
		if (memcmp(a + off, b + off, regions[i].length) != 0)
			return 0;
	}
	return 1;
}

static void *
alloc(size_t len)
{
	void *p;

	if (posix_memalign(&p, 4096, len) != 0)
		die("out of memory");
	return p;
}

static unsigned char *
read_loader(const struct board *b, size_t *size, size_t *padded, struct region *regions, size_t *n)
{
	int fd = open(b->loader, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
	struct stat st = trusted(fd, b->loader, 0);
	unsigned int limit = b->sunxi ? VENDOR : b->last + 1;

	if (st.st_size < SECTOR || st.st_size > (off_t)(limit - b->sector) * SECTOR ||
	    (!b->sunxi && st.st_size % SECTOR))
		die("invalid loader size for %s", b->loader);
	*size = st.st_size;
	*padded = (*size + SECTOR - 1) / SECTOR * SECTOR;
	unsigned char *file = alloc(*padded);
	const char *why = read_at(fd, file, *size, 0);
	if (why)
		die("cannot read %s: %s", b->loader, why);
	close(fd);
	if (b->sunxi) {
		size_t fit = le32(file + 16);
		if (fit < SPL_PAD)
			fit = SPL_PAD;
		if (!valid_spl(file, *size) || !has_fit(file, *size, fit))
			die("%s has no valid SPL and FIT", b->loader);
		regions[0] = (struct region){ 0, *padded };
		*n = 1;
	} else {
		size_t vendor = (VENDOR - b->sector) * SECTOR;
		size_t resume = (VENDOR_END - b->sector) * SECTOR;
		if (memcmp(file, "RKNS", 4) || !has_fit(file, *size, (b->first - b->sector) * SECTOR))
			die("%s has no Rockchip boot header and FIT", b->loader);
		for (size_t k = vendor; k < resume; k++)
			if (file[k] != 0xff)
				die("%s has data in Rockchip vendor storage", b->loader);
		regions[0] = (struct region){ 0, vendor };
		regions[1] = (struct region){ resume, *size - resume };
		*n = 2;
	}
	return file;
}

int
main(int argc, char **argv)
{
	char target[256], line[256], disk[64], *end;
	const char *why;
	size_t len = sizeof(target) - 1, size, padded, n;
	struct region regions[2];
	unsigned char *file, *card, mbr[SECTOR], gpt[GPT_BLOCKS * SECTOR];
	unsigned int i;
	uint64_t count;
	uint32_t bs;
	FILE *p;
	int fd;

	openlog("pie-update-loader", LOG_PID, LOG_USER);
	if (argc == 2 && strcmp(argv[1], "-q") == 0)
		quiet = 1;
	else if (argc != 1) {
		fputs("usage: pie-update-loader [-q]\n", stderr);
		return 2;
	}

	memset(target, 0, sizeof(target));
	if (sysctlbyname("hw.target", target, &len, NULL, 0) != 0)
		skip("cannot read hw.target: %s; nothing written", strerror(errno));
	struct board board = find_board(target);
	unsigned int start = board.sector * SECTOR;

	persistent_root();
	p = popen(PARTITION, "r");
	if (p == NULL)
		die("cannot run %s: %s", PARTITION, strerror(errno));
	if (fgets(line, sizeof(line), p) == NULL)
		line[0] = '\0';
	if (pclose(p) != 0 || strncmp(line, "/dev/disk", 9) || !isdigit((unsigned char)line[9]))
		skip("the root is on no disk slice; nothing written");
	errno = 0;
	unsigned long unit = strtoul(line + 9, &end, 10);
	if (errno || unit > UINT_MAX || strcmp(end, "s1\n"))
		skip("the root is on no disk slice; nothing written");
	snprintf(disk, sizeof(disk), "/dev/rdisk%lu", unit);

	file = read_loader(&board, &size, &padded, regions, &n);
	fd = open(disk, O_RDWR | O_SHLOCK);
	if (fd < 0)
		die("cannot open %s: %s", disk, strerror(errno));

	if (ioctl(fd, DKIOCGETBLOCKSIZE, &bs) != 0 || ioctl(fd, DKIOCGETBLOCKCOUNT, &count) != 0)
		die("cannot read the size of %s: %s", disk, strerror(errno));
	if (bs != SECTOR || count < FIRST)
		skip("%s has no suitable loader area; nothing written", disk);
	if ((why = read_at(fd, mbr, SECTOR, 0)) != NULL)
		die("cannot read %s: %s", disk, why);
	if (mbr[510] != 0x55 || mbr[511] != 0xaa)
		skip("%s has no MBR partition table; nothing written", disk);
	for (i = 0; i < 4; i++) {
		const unsigned char *e = mbr + 446 + 16 * i;
		if (e[4] == 0)
			continue;
		if (e[4] == 0xee)
			skip("%s has a GPT; nothing written", disk);
		if (le32(e + 8) < FIRST)
			skip("partition %u of %s starts at sector %u, inside the loader area; nothing written",
			    i + 1, disk, le32(e + 8));
	}
	if ((why = read_at(fd, gpt, sizeof(gpt), SECTOR)) != NULL)
		die("cannot read %s: %s", disk, why);
	if (memcmp(gpt, "EFI PART", 8) == 0) {
		const unsigned char *root = mbr + 446 + 16;
		uint64_t first = le32(root + 8), blocks = le32(root + 12);
		if (!root[4] || !blocks || first + blocks > count || !pie_gpt(gpt, count, first, &board, regions, n))
			skip("%s has no suitable PIE GPT for this loader; nothing written", disk);
	}

	if (board.sunxi && egon_header(gpt + (16 - 1) * SECTOR))
		skip("%s holds a loader at sector 16; nothing written", disk);
	card = alloc(padded);
	if ((why = read_at(fd, card, padded, start)) != NULL)
		die("cannot read %s: %s", disk, why);
	if (board.sunxi) {
		if (!egon_header(card))
			skip("%s holds no eGON.BT0 header at sector %u; nothing written", disk, board.sector);
		memcpy(file + size, card + size, padded - size);
	} else {
		if (memcmp(card, "RKNS", 4) != 0)
			skip("%s holds no Rockchip loader at sector %u; nothing written", disk, board.sector);
	}
	if (same(card, file, regions, n)) {
		if (!quiet)
			note(NOLOG, "the loader on %s is up to date", disk);
		return 0;
	}

	for (i = 0; i < sizeof(held) / sizeof(held[0]); i++)
		signal(held[i], SIG_IGN);
	for (i = 0; i < n; i++) {
		size_t off = regions[i].offset;
		if (write_at(fd, file + off, regions[i].length, start + off) != 0)
			die("writing %s failed: %s. The card may not boot", disk, strerror(errno));
	}
	while (ioctl(fd, DKIOCSYNCHRONIZECACHE) != 0)
		if (errno != EINTR)
			die("flushing %s failed: %s. The card may not boot", disk, strerror(errno));
	sync();

	if ((why = read_at(fd, card, padded, start)) != NULL)
		die("reading back %s failed: %s. The card may not boot", disk, why);
	if (!same(card, file, regions, n))
		die("the loader read back from %s differs from %s. The card may not boot",
		    disk, board.loader);
	close(fd);
	note(LOG_NOTICE, "wrote %s to sector %u of %s", board.loader, board.sector, disk);
	return 0;
}

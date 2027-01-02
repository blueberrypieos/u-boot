/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * usage: pie-update-loader [-q]
 *
 * Updates an existing loader on the disk the root is on. On RK3566 boards
 * it writes u-boot-rockchip.bin at sector 64. It never compares or writes
 * sectors 512 to 7167, reserved for the RG40XX H, or sectors 7168 to 7679,
 * reserved for Rockchip vendor storage. The file must hold 0xff in both
 * ranges and end before sector 24576.
 * On the RG40XX H it writes u-boot-sunxi-with-spl.bin at sector 512 only
 * if it finds an eGON.BT0 header there and none at sector 16. It checks
 * the length and checksum of the new SPL and can replace a damaged SPL.
 * It preserves the rest of the last sector.
 * It does nothing on other boards, when the root is on no disk slice,
 * when the layout has no room for the loader or when the loader is up
 * to date. Sectors 1 to 33 must hold no GPT, or PIE's GPT:
 * the partition uboot, at sectors 16384 to 24575, with PIE's GUIDs, and up to
 * two kernel partitions for a Chromebook at sectors 24576 to 163839. The
 * RG353V's eMMC loader loads U-Boot from a card only through it. On a disk
 * with any other GPT it does nothing. It never writes the GPT.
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
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

#define RK_LOADER "/usr/lib/u-boot/anbernic-rgxx3-rk3566/u-boot-rockchip.bin"
#define H700_LOADER "/usr/lib/u-boot/anbernic_rg35xx_h700/u-boot-sunxi-with-spl.bin"
#define PARTITION "/usr/libexec/pie-boot-partition"
#define CONTROLLER_LOCK "/var/run/pie-zfsroot.lock"
#define SECTOR 512
#define RK_START (64 * SECTOR)
#define H700_START (512 * SECTOR)
#define H700_OFFSET (H700_START - RK_START)
#define END (24576 * SECTOR)
#define AREA (32768 * SECTOR)
#define VENDOR (7168 * SECTOR - RK_START)
#define VENDOR_END (7680 * SECTOR - RK_START)
#define H700_LIMIT (VENDOR - H700_OFFSET)
#define H700_SPL_MAX (48 * 1024)
#define H700_FIT_MIN (32 * 1024)
#define EGON_STAMP 0x5f0a6c39
#define GPT_BLOCKS 33
#define ENTRIES (128 * 128)
#define NOLOG (-1)

static const char *boards[] = {
	"anbernic,rg353p", "anbernic,rg353ps", "anbernic,rg353v", "anbernic,rg353vs",
	"anbernic,rg503", "anbernic,rg-arc-d", "anbernic,rg-arc-s",
	"powkiddy,rgb10max3", "powkiddy,rgb30", "powkiddy,rk2023",
};

static const int held[] = { SIGHUP, SIGINT, SIGPIPE, SIGQUIT, SIGTERM, SIGTSTP };

static const unsigned char disk_guid[16] = {
	0xa7, 0x35, 0xca, 0x9a, 0x48, 0x0f, 0xbf, 0x51, 0x85, 0xe1, 0xce, 0x97, 0xd9, 0x28, 0x32, 0x84,
};
static const unsigned char uboot_type[16] = {
	0x00, 0x00, 0x0b, 0xa6, 0x00, 0x00, 0x7e, 0x4c, 0x80, 0x00, 0x01, 0x5e, 0x00, 0x00, 0x4d, 0xb7,
};
static const unsigned char uboot_guid[16] = {
	0x55, 0x0b, 0x0d, 0x7d, 0x81, 0x3a, 0xa3, 0x51, 0x8d, 0x9a, 0xf5, 0x87, 0x9d, 0xce, 0xd4, 0xce,
};
static const unsigned char chromeos_kernel[16] = {
	0x5d, 0x2a, 0x3a, 0xfe, 0x32, 0x4f, 0xa7, 0x41, 0xb7, 0x25, 0xac, 0xcc, 0x32, 0x85, 0xa3, 0x09,
};
static const unsigned char uboot_name[10] = { 'u', 0, 'b', 0, 'o', 0, 'o', 0, 't', 0 };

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

static int
pie_gpt(const unsigned char *h, uint64_t count)
{
	const unsigned char *e = h + SECTOR;
	unsigned char check[92];
	uint64_t alt = le64(h + 32);
	size_t i, used;

	memcpy(check, h, sizeof(check));
	memset(check + 16, 0, 4);
	if (le32(h + 8) != 0x10000 || le32(h + 12) != 92 || crc32(check, 92) != le32(h + 16) ||
	    le32(h + 20) != 0 || le64(h + 24) != 1 || alt < AREA / SECTOR || alt >= count ||
	    le64(h + 40) != 34 || le64(h + 48) != alt - 33 || memcmp(h + 56, disk_guid, 16) != 0 ||
	    le64(h + 72) != 2 || le32(h + 80) != 128 || le32(h + 84) != 128 ||
	    crc32(e, ENTRIES) != le32(h + 88))
		return 0;
	for (i = 92; i < SECTOR; i++)
		if (h[i] != 0)
			return 0;
	if (memcmp(e, uboot_type, 16) != 0 || memcmp(e + 16, uboot_guid, 16) != 0 ||
	    le64(e + 32) != 16384 || le64(e + 40) != END / SECTOR - 1 || le64(e + 48) != 0 ||
	    memcmp(e + 56, uboot_name, sizeof(uboot_name)) != 0)
		return 0;
	for (used = 128; used < 384 && memcmp(e + used, chromeos_kernel, 16) == 0; used += 128)
		if (le64(e + used + 32) < END / SECTOR || le64(e + used + 40) < le64(e + used + 32) ||
		    le64(e + used + 40) > 163839)
			return 0;
	for (i = 56 + sizeof(uboot_name); i < ENTRIES; i++)
		if (e[i] != 0 && (i < 128 || i >= used))
			return 0;
	return 1;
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
	    length > H700_SPL_MAX)
		return 0;
	for (size_t k = 0; k < length; k += 4)
		sum += k == 12 ? EGON_STAMP : le32(p + k);
	return sum == le32(p + 12);
}

static int
has_fit(const unsigned char *p, size_t size)
{
	size_t off = le32(p + 16);
	uint32_t length;

	if (off < H700_FIT_MIN)
		off = H700_FIT_MIN;
	if (size < off + 40 || memcmp(p + off, "\xd0\x0d\xfe\xed", 4) != 0)
		return 0;
	p += off + 4;
	length = (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
	return length >= 40 && length <= size - off;
}

struct region {
	size_t offset, length;
};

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

int
main(int argc, char **argv)
{
	char target[256], line[256], disk[64], tail;
	const char *why, *loader, *readme;
	size_t len = sizeof(target) - 1, size, padded;
	struct region regions[2];
	size_t n = 1;
	unsigned char *file, *card, mbr[SECTOR], gpt[GPT_BLOCKS * SECTOR];
	unsigned int unit, i, start;
	uint64_t count;
	struct stat st;
	FILE *p;
	int fd, h700;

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
	h700 = strcmp(target, "anbernic,rg40xx-h") == 0;
	if (h700) {
		loader = H700_LOADER;
		readme = "/usr/share/doc/u-boot-h700/README";
		start = H700_START;
	} else {
		for (i = 0; i < sizeof(boards) / sizeof(boards[0]); i++)
			if (strcmp(target, boards[i]) == 0)
				break;
		if (i == sizeof(boards) / sizeof(boards[0]))
			skip("%s is not a board this loader is for; nothing written", target);
		loader = RK_LOADER;
		readme = "/usr/share/doc/u-boot-rk3566/README";
		start = RK_START;
	}

	persistent_root();
	p = popen(PARTITION, "r");
	if (p == NULL)
		die("cannot run %s: %s", PARTITION, strerror(errno));
	if (fgets(line, sizeof(line), p) == NULL)
		line[0] = '\0';
	if (pclose(p) != 0 || sscanf(line, "/dev/disk%us1%c", &unit, &tail) != 2 || tail != '\n')
		skip("the root is on no disk slice; nothing written");
	snprintf(disk, sizeof(disk), "/dev/rdisk%u", unit);

	fd = open(loader, O_RDONLY);
	if (h700 && fd < 0 && errno == ENOENT)
		skip("%s is not installed; nothing written", loader);
	if (fd < 0 || fstat(fd, &st) != 0)
		die("cannot open %s: %s", loader, strerror(errno));
	size = st.st_size;
	if (h700) {
		if (size < SECTOR || size > H700_LIMIT)
			die("%s is %zu bytes, outside the limits for sectors 512 to 7167", loader, size);
	} else if (size < SECTOR || size % SECTOR != 0 || size > END - RK_START) {
		die("%s is %zu bytes, not whole sectors that end before sector 24576", loader, size);
	}
	padded = (size + SECTOR - 1) / SECTOR * SECTOR;
	file = alloc(padded);
	if ((why = read_at(fd, file, size, 0)) != NULL)
		die("cannot read %s: %s", loader, why);
	close(fd);
	if (h700) {
		if (!valid_spl(file, size) || !has_fit(file, size))
			die("%s has no valid H700 SPL and U-Boot image", loader);
	} else {
		if (memcmp(file, "RKNS", 4) != 0)
			die("%s has no Rockchip boot header", loader);
		for (size_t k = H700_OFFSET; k < size && k < VENDOR_END; k++)
			if (file[k] != 0xff)
				die("%s has data in sector %zu, reserved for %s", loader, (RK_START + k) / SECTOR,
				    k < VENDOR ? "the H700 loader" : "Rockchip vendor storage");
	}

	fd = open(disk, O_RDWR | O_SHLOCK);
	if (fd < 0)
		die("cannot open %s: %s", disk, strerror(errno));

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
		if (le32(e + 8) < AREA / SECTOR)
			skip("partition %u of %s starts at sector %u, inside the loader area; nothing written",
			    i + 1, disk, le32(e + 8));
	}
	if ((why = read_at(fd, gpt, sizeof(gpt), SECTOR)) != NULL)
		die("cannot read %s: %s", disk, why);
	if (memcmp(gpt, "EFI PART", 8) == 0) {
		if (ioctl(fd, DKIOCGETBLOCKCOUNT, &count) != 0)
			die("cannot read the size of %s: %s", disk, strerror(errno));
		if (!pie_gpt(gpt, count))
			skip("%s holds a GPT other than PIE's; nothing written", disk);
	}

	if (h700 && egon_header(gpt + (16 - 1) * SECTOR))
		skip("%s holds a loader at sector 16; nothing written", disk);
	card = alloc(padded);
	if ((why = read_at(fd, card, padded, start)) != NULL)
		die("cannot read %s: %s", disk, why);
	regions[0] = (struct region){ 0, padded };
	if (h700) {
		if (!egon_header(card))
			skip("%s holds no eGON.BT0 header at sector 512; nothing written", disk);
		memcpy(file + size, card + size, padded - size);
	} else {
		if (memcmp(card, "RKNS", 4) != 0)
			skip("%s holds no Rockchip loader at sector 64; nothing written", disk);
		if (size > H700_OFFSET)
			regions[0].length = H700_OFFSET;
		if (size > VENDOR_END)
			regions[n++] = (struct region){ VENDOR_END, size - VENDOR_END };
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
			die("writing %s failed: %s. The card may not boot: see %s", disk, strerror(errno), readme);
	}
	while (ioctl(fd, DKIOCSYNCHRONIZECACHE) != 0)
		if (errno != EINTR)
			die("flushing %s failed: %s. The card may not boot: see %s", disk, strerror(errno), readme);
	sync();

	if ((why = read_at(fd, card, padded, start)) != NULL)
		die("reading back %s failed: %s. The card may not boot: see %s", disk, why, readme);
	if (!same(card, file, regions, n))
		die("the loader read back from %s differs from %s. The card may not boot: see %s",
		    disk, loader, readme);
	close(fd);
	note(LOG_NOTICE, "wrote %s to sector %u of %s", loader, start / SECTOR, disk);
	return 0;
}

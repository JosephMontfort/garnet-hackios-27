/*
 * hakios-dsu-direct.c — Zero-dependency, freestanding static ARM64 helper for
 * HackiOS Garnet's secondary non-DM direct-FIEMAP DSU installer pathway.
 *
 * When Android's /data is mounted directly on a raw block device (e.g.
 * /dev/block/sda34) instead of device-mapper (/dev/block/dm-*), AOSP gsid
 * refuses to install with:
 *   "Cannot map image: /data must be mounted on top of device-mapper."
 *
 * This helper provides a strictly read-only-on-block-devices installer:
 *   - NEVER writes to any raw block device (opens userdata O_RDONLY only).
 *   - Verifies /data is F2FS with working F2FS_IOC_SET_PIN_FILE=1.
 *   - Verifies ZERO fscrypt / file encryption on /data/gsi/dsu and every file.
 *   - Pins each file BEFORE fallocate/write and verifies pin_file==1 after.
 *   - Writes sequential full data (no holes/sparse/UNWRITTEN extents) + fsync.
 *   - Validates every FIEMAP extent (no dirty flags, 4096-aligned, monotonic,
 *     contiguous, in-bounds, <= 4096 extents).
 *   - Reads back raw userdata blocks (O_RDONLY) and memcmps against file bytes
 *     to prove blocks are plaintext on flash before committing lp_metadata.
 *   - Writes AOSP liblp 10.0 lp_metadata to /metadata/hakios/lp_metadata
 *     (outside /metadata/gsi/dsu/ so gsid run-startup-tasks never touches or
 *     deletes it on Android reboot). Zero-fills any previous lp_metadata regular
 *     file on ext4 before unlinking so dsu_find() never sees conflicting copies.
 *   - On any error, unlinks ONLY newly created temp files inside /data/gsi/dsu
 *     or /metadata/hakios.
 *
 * Commands:
 *   hakios-dsu-direct install --system <path> --userdata-mb <0|64..16384>
 *                             [--keep-userdata] [--userdata-dev <path>]
 *                             [--data-dir <dir>] [--meta-dir <dir>]
 *   hakios-dsu-direct status  [--data-dir <dir>] [--meta-dir <dir>]
 *   hakios-dsu-direct wipe    [--data-dir <dir>] [--meta-dir <dir>]
 *   hakios-dsu-direct probe   --dir <dir> [--blk <dev>] [--allow-dm]
 *
 * Build (freestanding static ARM64, identical on Termux & Ubuntu CI clang):
 *   clang -O2 -Wall -Wextra -Werror -ffreestanding -fno-builtin \
 *     -fno-stack-protector -nostdlib -static -fuse-ld=lld -Wl,-e,_start \
 *     -Wl,--build-id=none dualboot-module/src/hakios-dsu-direct.c \
 *     -o dualboot-module/bin/hakios-dsu-direct
 *
 * Host test build (uses system libc for unit tests):
 *   clang -O2 -Wall -Wextra -Werror -DDIRECT_HOST_TEST \
 *     dualboot-module/src/hakios-dsu-direct.c -o /tmp/hakios-dsu-direct-test
 */

#ifdef DIRECT_HOST_TEST
#include <errno.h>
#include <fcntl.h>
#include <linux/f2fs.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <linux/fscrypt.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <unistd.h>
#ifndef O_DIRECT
#define O_DIRECT 040000
#endif
#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0100000
#endif
#ifndef F2FS_SUPER_MAGIC
#define F2FS_SUPER_MAGIC 0xF2F52010u
#endif
#ifndef EXT4_SUPER_MAGIC
#define EXT4_SUPER_MAGIC 0xEF53u
#endif
#else

/* ---- Minimal freestanding types & ARM64 Linux ABI ---- */
typedef unsigned char uint8_t;
typedef unsigned short uint16_t;
typedef unsigned int uint32_t;
typedef unsigned long uint64_t;
typedef signed char int8_t;
typedef int int32_t;
typedef long int64_t;
typedef unsigned long size_t;
typedef long ssize_t;
typedef long off_t;

#define NULL ((void *)0)
#define UINT64_MAX (~0UL)

/* asm-generic / aarch64 syscall numbers */
#define SYS_ioctl      29
#define SYS_mkdirat    34
#define SYS_unlinkat   35
#define SYS_renameat   38
#define SYS_fstatfs    44
#define SYS_ftruncate  46
#define SYS_fallocate  47
#define SYS_fchmod     52
#define SYS_openat     56
#define SYS_close      57
#define SYS_lseek      62
#define SYS_read       63
#define SYS_write      64
#define SYS_pread64    67
#define SYS_pwrite64   68
#define SYS_readlinkat 78
#define SYS_newfstatat 79
#define SYS_fstat      80
#define SYS_sync       81
#define SYS_fsync      82
#define SYS_exit_group 94

#define AT_FDCWD (-100)
#define AT_SYMLINK_NOFOLLOW 0x100

#define O_RDONLY    0x00000
#define O_WRONLY    0x00001
#define O_RDWR      0x00002
#define O_CREAT     0x00040
#define O_EXCL      0x00080
#define O_TRUNC     0x00200
#define O_NOFOLLOW  0x08000
#define O_DIRECTORY 0x04000
#define O_DIRECT    0x10000
#define O_CLOEXEC   0x80000

#define SEEK_SET 0
#define SEEK_END 2

#define S_IFMT  0170000u
#define S_IFDIR 0040000u
#define S_IFBLK 0060000u
#define S_IFREG 0100000u
#define S_ISREG(m) (((m) & S_IFMT) == S_IFREG)
#define S_ISDIR(m) (((m) & S_IFMT) == S_IFDIR)
#define S_ISBLK(m) (((m) & S_IFMT) == S_IFBLK)

#define ENOENT     2
#define EEXIST     17
#define EINVAL     22
#define ENOTTY     25
#define ENODATA    61
#define EOPNOTSUPP 95
#define EINTR      4

#define F2FS_SUPER_MAGIC 0xF2F52010u
#define EXT4_SUPER_MAGIC 0xEF53u

#define F2FS_IOC_SET_PIN_FILE         0x4004f50dUL
#define F2FS_IOC_GET_PIN_FILE         0x8004f50eUL
#define FS_IOC_FIEMAP                 0xc020660bUL
#define FS_IOC_GETFLAGS               0x80086601UL
#define FS_IOC_GET_ENCRYPTION_POLICY    0x400c6615UL
#define FS_IOC_GET_ENCRYPTION_POLICY_EX 0xc0096616UL
#define FS_ENCRYPT_FL                 0x00000800UL
#define BLKGETSIZE64                  0x80081272UL

#define FIEMAP_FLAG_SYNC              0x00000001u
#define FIEMAP_EXTENT_LAST            0x00000001u
#define FIEMAP_EXTENT_UNKNOWN         0x00000002u
#define FIEMAP_EXTENT_DELALLOC        0x00000004u
#define FIEMAP_EXTENT_ENCODED         0x00000008u
#define FIEMAP_EXTENT_DATA_ENCRYPTED  0x00000080u
#define FIEMAP_EXTENT_NOT_ALIGNED     0x00000100u
#define FIEMAP_EXTENT_DATA_INLINE     0x00000200u
#define FIEMAP_EXTENT_DATA_TAIL       0x00000400u
#define FIEMAP_EXTENT_UNWRITTEN       0x00000800u
#define FIEMAP_EXTENT_MERGED          0x00001000u
#define FIEMAP_EXTENT_SHARED          0x00002000u

/* Linux aarch64 struct stat (128 bytes) */
struct linux_stat {
	uint64_t st_dev;
	uint64_t st_ino;
	uint32_t st_mode;
	uint32_t st_nlink;
	uint32_t st_uid;
	uint32_t st_gid;
	uint64_t st_rdev;
	uint64_t __pad1;
	int64_t  st_size;
	int32_t  st_blksize;
	int32_t  __pad2;
	int64_t  st_blocks;
	int64_t  st_atime_sec;
	int64_t  st_atime_nsec;
	int64_t  st_mtime_sec;
	int64_t  st_mtime_nsec;
	int64_t  st_ctime_sec;
	int64_t  st_ctime_nsec;
	uint32_t __unused[2];
};

/* Linux aarch64 struct statfs (120 bytes) */
struct linux_statfs {
	uint64_t f_type;
	uint64_t f_bsize;
	uint64_t f_blocks;
	uint64_t f_bfree;
	uint64_t f_bavail;
	uint64_t f_files;
	uint64_t f_ffree;
	uint64_t f_fsid;
	uint64_t f_namelen;
	uint64_t f_frsize;
	uint64_t f_flags;
	uint64_t f_spare[4];
};

struct fiemap_extent {
	uint64_t fe_logical;
	uint64_t fe_physical;
	uint64_t fe_length;
	uint64_t fe_reserved64[2];
	uint32_t fe_flags;
	uint32_t fe_reserved[3];
};

struct fiemap {
	uint64_t fm_start;
	uint64_t fm_length;
	uint32_t fm_flags;
	uint32_t fm_mapped_extents;
	uint32_t fm_extent_count;
	uint32_t fm_reserved;
	struct fiemap_extent fm_extents[0];
};

/* ---- ARM64 raw syscall wrappers ---- */
static inline long sc6(long n, long a0, long a1, long a2, long a3, long a4, long a5)
{
	register long x8 __asm__("x8") = n;
	register long x0 __asm__("x0") = a0;
	register long x1 __asm__("x1") = a1;
	register long x2 __asm__("x2") = a2;
	register long x3 __asm__("x3") = a3;
	register long x4 __asm__("x4") = a4;
	register long x5 __asm__("x5") = a5;
	__asm__ volatile("svc #0"
	    : "+r"(x0)
	    : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
	    : "memory", "cc");
	return x0;
}

static inline long sys_openat(int dirfd, const char *path, int flags, uint32_t mode)
{
	return sc6(SYS_openat, dirfd, (long)path, flags, mode, 0, 0);
}
static inline long sys_close(int fd) { return sc6(SYS_close, fd, 0, 0, 0, 0, 0); }
static inline long sys_read(int fd, void *buf, size_t n) { return sc6(SYS_read, fd, (long)buf, (long)n, 0, 0, 0); }
static inline long sys_write(int fd, const void *buf, size_t n) { return sc6(SYS_write, fd, (long)buf, (long)n, 0, 0, 0); }
static inline long sys_pread64(int fd, void *buf, size_t n, uint64_t off) { return sc6(SYS_pread64, fd, (long)buf, (long)n, (long)off, 0, 0); }
static inline long sys_pwrite64(int fd, const void *buf, size_t n, uint64_t off) { return sc6(SYS_pwrite64, fd, (long)buf, (long)n, (long)off, 0, 0); }
static inline long sys_fstat(int fd, struct linux_stat *st) { return sc6(SYS_fstat, fd, (long)st, 0, 0, 0, 0); }
static inline long sys_newfstatat(int dirfd, const char *p, struct linux_stat *st, int fl) { return sc6(SYS_newfstatat, dirfd, (long)p, (long)st, fl, 0, 0); }
static inline long sys_fstatfs(int fd, struct linux_statfs *sf) { return sc6(SYS_fstatfs, fd, (long)sf, 0, 0, 0, 0); }
static inline long sys_ioctl(int fd, unsigned long req, void *arg) { return sc6(SYS_ioctl, fd, (long)req, (long)arg, 0, 0, 0); }
static inline long sys_fallocate(int fd, int mode, int64_t off, int64_t len) { return sc6(SYS_fallocate, fd, mode, off, len, 0, 0); }
static inline long sys_fchmod(int fd, uint32_t mode) { return sc6(SYS_fchmod, fd, mode, 0, 0, 0, 0); }
static inline long sys_fsync(int fd) { return sc6(SYS_fsync, fd, 0, 0, 0, 0, 0); }
static inline long sys_sync(void) { return sc6(SYS_sync, 0, 0, 0, 0, 0, 0); }
static inline long sys_mkdirat(int dirfd, const char *p, uint32_t mode) { return sc6(SYS_mkdirat, dirfd, (long)p, mode, 0, 0, 0); }
static inline long sys_unlinkat(int dirfd, const char *p, int flags) { return sc6(SYS_unlinkat, dirfd, (long)p, flags, 0, 0, 0); }
static inline long sys_renameat(int od, const char *op, int nd, const char *np) { return sc6(SYS_renameat, od, (long)op, nd, (long)np, 0, 0); }
static inline __attribute__((noreturn)) void sys_exit(int code)
{
	sc6(SYS_exit_group, code, 0, 0, 0, 0, 0);
	__builtin_unreachable();
}

/* ---- Minimal freestanding string/memory helpers ---- */
static void *my_memset(void *dst, int c, size_t n)
{
	uint8_t *d = (uint8_t *)dst;
	while (n--) *d++ = (uint8_t)c;
	return dst;
}
static void *my_memcpy(void *dst, const void *src, size_t n)
{
	uint8_t *d = (uint8_t *)dst;
	const uint8_t *s = (const uint8_t *)src;
	while (n--) *d++ = *s++;
	return dst;
}
static int my_memcmp(const void *a, const void *b, size_t n)
{
	const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
	for (size_t i = 0; i < n; i++) {
		if (x[i] != y[i]) return (int)x[i] - (int)y[i];
	}
	return 0;
}
static size_t my_strlen(const char *s)
{
	size_t n = 0;
	while (s[n]) n++;
	return n;
}
static int my_strcmp(const char *a, const char *b)
{
	while (*a && *a == *b) { a++; b++; }
	return (int)(uint8_t)*a - (int)(uint8_t)*b;
}
static int my_strncmp(const char *a, const char *b, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		if (a[i] != b[i] || a[i] == 0) return (int)(uint8_t)a[i] - (int)(uint8_t)b[i];
	}
	return 0;
}
/* Provide symbols clang -O2 may emit even under -fno-builtin */
void *memset(void *d, int c, size_t n) { return my_memset(d, c, n); }
void *memcpy(void *d, const void *s, size_t n) { return my_memcpy(d, s, n); }
int memcmp(const void *a, const void *b, size_t n) { return my_memcmp(a, b, n); }

#endif /* !DIRECT_HOST_TEST */

/* In host-test mode, wrap libc calls into negative-errno convention matching raw syscalls. */
#ifdef DIRECT_HOST_TEST
#define my_memset memset
#define my_memcpy memcpy
#define my_memcmp memcmp
#define my_strlen strlen
#define my_strcmp strcmp
#define my_strncmp strncmp
#define linux_stat stat
#define linux_statfs statfs

static inline long sys_openat(int dirfd, const char *p, int fl, uint32_t m) { long r = openat(dirfd, p, fl, m); return r < 0 ? -errno : r; }
static inline long sys_close(int fd) { long r = close(fd); return r < 0 ? -errno : r; }
static inline long sys_read(int fd, void *b, size_t n) { long r = read(fd, b, n); return r < 0 ? -errno : r; }
static inline long sys_write(int fd, const void *b, size_t n) { long r = write(fd, b, n); return r < 0 ? -errno : r; }
static inline long sys_pread64(int fd, void *b, size_t n, uint64_t o) { long r = pread(fd, b, n, (off_t)o); return r < 0 ? -errno : r; }
static inline long sys_pwrite64(int fd, const void *b, size_t n, uint64_t o) { long r = pwrite(fd, b, n, (off_t)o); return r < 0 ? -errno : r; }
static inline long sys_fstat(int fd, struct stat *st) { long r = fstat(fd, st); return r < 0 ? -errno : r; }
static inline long sys_newfstatat(int dfd, const char *p, struct stat *st, int fl) { long r = fstatat(dfd, p, st, fl); return r < 0 ? -errno : r; }
static inline long sys_fstatfs(int fd, struct statfs *sf) { long r = fstatfs(fd, sf); return r < 0 ? -errno : r; }
static inline long sys_ioctl(int fd, unsigned long req, void *arg) { long r = ioctl(fd, req, arg); return r < 0 ? -errno : r; }
static inline long sys_fallocate(int fd, int mode, int64_t off, int64_t len) {
#ifdef SYS_fallocate
	long r = syscall(SYS_fallocate, fd, mode, off, len);
	return r < 0 ? -errno : r;
#else
	(void)mode;
	long r = ftruncate(fd, (off_t)(off + len));
	return r < 0 ? -errno : r;
#endif
}
static inline long sys_fchmod(int fd, uint32_t m) { long r = fchmod(fd, m); return r < 0 ? -errno : r; }
static inline long sys_fsync(int fd) { long r = fsync(fd); return r < 0 ? -errno : r; }
static inline long sys_sync(void) { sync(); return 0; }
static inline long sys_mkdirat(int dfd, const char *p, uint32_t m) { long r = mkdirat(dfd, p, m); return r < 0 ? -errno : r; }
static inline long sys_unlinkat(int dfd, const char *p, int fl) { long r = unlinkat(dfd, p, fl); return r < 0 ? -errno : r; }
static inline long sys_renameat(int od, const char *op, int nd, const char *np) { long r = renameat(od, op, nd, np); return r < 0 ? -errno : r; }
#endif

/* ---- Tiny unbuffered output helpers ---- */
static void write_all_fd(int fd, const char *s, size_t n)
{
	while (n > 0) {
		long r = sys_write(fd, s, n);
		if (r <= 0) {
			if (r == -EINTR) continue;
			break;
		}
		s += r;
		n -= (size_t)r;
	}
}
static void out_str(int fd, const char *s) { write_all_fd(fd, s, my_strlen(s)); }
static void out_u64(int fd, uint64_t v)
{
	char b[24];
	int i = 0;
	if (v == 0) { write_all_fd(fd, "0", 1); return; }
	while (v > 0) { b[i++] = (char)('0' + (v % 10)); v /= 10; }
	while (i > 0) { i--; write_all_fd(fd, &b[i], 1); }
}
static void out_i64(int fd, int64_t v)
{
	if (v < 0) { write_all_fd(fd, "-", 1); out_u64(fd, (uint64_t)(-(v + 1)) + 1ULL); }
	else out_u64(fd, (uint64_t)v);
}
static void out_hex(int fd, uint64_t v)
{
	static const char hex[] = "0123456789abcdef";
	char b[16];
	int i = 0;
	write_all_fd(fd, "0x", 2);
	if (v == 0) { write_all_fd(fd, "0", 1); return; }
	while (v > 0) { b[i++] = hex[v & 0xf]; v >>= 4; }
	while (i > 0) { i--; write_all_fd(fd, &b[i], 1); }
}
#define LOG(msg) do { out_str(1, msg); } while (0)
#define ERR(msg) do { out_str(2, "ERROR: " msg); } while (0)

static int parse_u64(const char *s, uint64_t *out)
{
	uint64_t v = 0;
	if (!s || !*s) return -1;
	for (; *s; s++) {
		if (*s < '0' || *s > '9') return -1;
		uint64_t d = (uint64_t)(*s - '0');
		if (v > (UINT64_MAX - d) / 10) return -1;
		v = v * 10 + d;
	}
	*out = v;
	return 0;
}

static int join_path(char *dst, size_t cap, const char *dir, const char *name)
{
	size_t dl = my_strlen(dir), nl = my_strlen(name);
	int need_slash = (dl > 0 && dir[dl - 1] != '/');
	if (dl + (size_t)need_slash + nl + 1 > cap) return -1;
	my_memcpy(dst, dir, dl);
	if (need_slash) dst[dl++] = '/';
	my_memcpy(dst + dl, name, nl);
	dst[dl + nl] = 0;
	return 0;
}

static int pread_full(int fd, void *buf, size_t n, uint64_t off)
{
	uint8_t *p = (uint8_t *)buf;
	size_t got = 0;
	while (got < n) {
		long r = sys_pread64(fd, p + got, n - got, off + got);
		if (r == -EINTR) continue;
		if (r <= 0) return r < 0 ? (int)r : -EINVAL;
		got += (size_t)r;
	}
	return 0;
}

static int pwrite_full(int fd, const void *buf, size_t n, uint64_t off)
{
	const uint8_t *p = (const uint8_t *)buf;
	size_t put = 0;
	while (put < n) {
		long r = sys_pwrite64(fd, p + put, n - put, off + put);
		if (r == -EINTR) continue;
		if (r <= 0) return r < 0 ? (int)r : -EINVAL;
		put += (size_t)r;
	}
	return 0;
}

/* ---- FIPS 180-4 SHA-256 (verified against NIST vectors & live lp_metadata) ---- */
static const uint32_t sha256_k[64] = {
	0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
	0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
	0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
	0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
	0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
	0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
	0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
	0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static inline uint32_t ror32(uint32_t x, unsigned n) { return (x >> n) | (x << (32u - n)); }

static void sha256_block(uint32_t h[8], const uint8_t blk[64])
{
	uint32_t w[64], a, b, c, d, e, f, g, hh;
	for (int i = 0; i < 16; i++) {
		w[i] = ((uint32_t)blk[i * 4] << 24) | ((uint32_t)blk[i * 4 + 1] << 16) |
		       ((uint32_t)blk[i * 4 + 2] << 8) | (uint32_t)blk[i * 4 + 3];
	}
	for (int i = 16; i < 64; i++) {
		uint32_t s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
		uint32_t s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);
		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	a = h[0]; b = h[1]; c = h[2]; d = h[3];
	e = h[4]; f = h[5]; g = h[6]; hh = h[7];
	for (int i = 0; i < 64; i++) {
		uint32_t S1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
		uint32_t ch = (e & f) ^ ((~e) & g);
		uint32_t t1 = hh + S1 + ch + sha256_k[i] + w[i];
		uint32_t S0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
		uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
		uint32_t t2 = S0 + maj;
		hh = g; g = f; f = e; e = d + t1;
		d = c; c = b; b = a; a = t1 + t2;
	}
	h[0] += a; h[1] += b; h[2] += c; h[3] += d;
	h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

static void sha256(const uint8_t *data, size_t len, uint8_t out[32])
{
	uint32_t h[8] = {
		0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
		0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
	};
	uint8_t blk[64];
	size_t off = 0;
	while (len - off >= 64) {
		sha256_block(h, data + off);
		off += 64;
	}
	my_memset(blk, 0, sizeof(blk));
	size_t rem = len - off;
	if (rem > 0) my_memcpy(blk, data + off, rem);
	blk[rem] = 0x80;
	if (rem >= 56) {
		sha256_block(h, blk);
		my_memset(blk, 0, sizeof(blk));
	}
	uint64_t bits = (uint64_t)len * 8ULL;
	for (int i = 0; i < 8; i++) blk[63 - i] = (uint8_t)(bits >> (i * 8));
	sha256_block(h, blk);
	for (int i = 0; i < 8; i++) {
		out[i * 4]     = (uint8_t)(h[i] >> 24);
		out[i * 4 + 1] = (uint8_t)(h[i] >> 16);
		out[i * 4 + 2] = (uint8_t)(h[i] >> 8);
		out[i * 4 + 3] = (uint8_t)h[i];
	}
}

/* ---- Constants matching AOSP liblp 10.0 & HackiOS dsu_extents.c ---- */
#define DSU_MAX_EXTENTS     4096u
#define LP_GEOMETRY_MAGIC   0x616c4467u
#define LP_HEADER_MAGIC     0x414c5030u
#define LP_GEOM_BUF_SIZE    4096u
#define LP_GEOM_STRUCT_SIZE 52u
#define LP_HEADER_SIZE      128u
#define LP_META_MAX_SIZE    262144u
#define LP_PART_SIZE        52u
#define LP_EXT_SIZE         24u
#define LP_GROUP_SIZE       48u
#define LP_BDEV_SIZE        64u
#define LP_ATTR_READONLY    0x1u
#define LP_TARGET_LINEAR    0u

#define DEFAULT_DATA_DIR    "/data/gsi/dsu"
#define DEFAULT_META_DIR    "/metadata/hakios"
#define DEFAULT_UD_DEV      "/dev/block/by-name/userdata"
#define SYS_IMG_NAME        "system_gsi.img.0000"
#define SYS_TMP_NAME        "system_gsi.img.new"
#define UD_IMG_NAME         "userdata_gsi.img.0000"
#define UD_TMP_NAME         "userdata_gsi.img.new"
#define META_NAME           "lp_metadata"
#define META_TMP_NAME       "lp_metadata.new"

#define HEADROOM_BYTES      (1024ULL * 1024ULL * 1024ULL) /* 1 GiB */
#define META_MIN_FREE       (512ULL * 1024ULL)            /* 512 KiB */
#define IO_CHUNK_BYTES      (4ULL * 1024ULL * 1024ULL)    /* 4 MiB */

#define FORBIDDEN_FIEMAP_FLAGS ( \
	FIEMAP_EXTENT_UNKNOWN | FIEMAP_EXTENT_DELALLOC | FIEMAP_EXTENT_ENCODED | \
	FIEMAP_EXTENT_DATA_ENCRYPTED | FIEMAP_EXTENT_NOT_ALIGNED | \
	FIEMAP_EXTENT_DATA_INLINE | FIEMAP_EXTENT_DATA_TAIL | \
	FIEMAP_EXTENT_UNWRITTEN | FIEMAP_EXTENT_SHARED )

struct dsu_ext_rec {
	uint64_t phys_byte;
	uint64_t len_byte;
	uint64_t log_byte;
};

/* Static BSS buffers (zero heap allocator needed!) */
static struct dsu_ext_rec g_sys_ext[DSU_MAX_EXTENTS];
static uint32_t g_sys_next;
static struct dsu_ext_rec g_ud_ext[DSU_MAX_EXTENTS];
static uint32_t g_ud_next;
static uint8_t g_io_buf[IO_CHUNK_BYTES] __attribute__((aligned(4096)));
static uint8_t g_blk_buf[4096] __attribute__((aligned(4096)));
static uint8_t g_file_buf[4096] __attribute__((aligned(4096)));
static uint8_t g_meta_buf[LP_META_MAX_SIZE];
#define FIEMAP_BATCH 256u
static uint8_t g_fiemap_buf[sizeof(struct fiemap) + FIEMAP_BATCH * sizeof(struct fiemap_extent)];

/* Little-endian serialization helpers */
static inline void put_u16le(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
}
static inline void put_u32le(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static inline void put_u64le(uint8_t *p, uint64_t v)
{
	for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (i * 8));
}
static inline uint32_t get_u32le(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ---- Build & self-verify AOSP liblp 10.0 metadata image ---- */
static int build_lp_metadata(
    uint8_t *buf, size_t cap, size_t *out_len,
    uint64_t userdata_bytes,
    const struct dsu_ext_rec *sys_ext, uint32_t sys_n,
    const struct dsu_ext_rec *ud_ext, uint32_t ud_n)
{
	uint32_t pn = ud_n > 0 ? 2u : 1u;
	uint32_t en = ud_n + sys_n;
	if (sys_n == 0 || sys_n > DSU_MAX_EXTENTS || ud_n > DSU_MAX_EXTENTS) return -1;
	uint32_t po = 0;
	uint32_t eo = pn * LP_PART_SIZE;
	uint32_t go = eo + en * LP_EXT_SIZE;
	uint32_t bo = go + LP_GROUP_SIZE;
	uint32_t tsize = bo + LP_BDEV_SIZE;
	size_t total = LP_GEOM_BUF_SIZE + LP_HEADER_SIZE + tsize;
	if (total > cap || total > LP_META_MAX_SIZE) return -1;

	my_memset(buf, 0, total);

	/* LpMetadataGeometry (offset 0, 4096 B padded, struct_size=52) */
	put_u32le(buf + 0, LP_GEOMETRY_MAGIC);
	put_u32le(buf + 4, LP_GEOM_STRUCT_SIZE);
	put_u32le(buf + 40, LP_META_MAX_SIZE);
	put_u32le(buf + 44, 1u);     /* metadata_slot_count = 1 */
	put_u32le(buf + 48, 4096u);  /* logical_block_size = 4096 */
	uint8_t cs[32];
	sha256(buf, LP_GEOM_STRUCT_SIZE, cs);
	my_memcpy(buf + 8, cs, 32);

	/* Tables (starts at 4096 + 128) */
	uint8_t *t = buf + LP_GEOM_BUF_SIZE + LP_HEADER_SIZE;
	uint32_t p_idx = 0, e_idx = 0;

	/* Partition order matches live AOSP gsid: userdata_gsi (if any), then system_gsi */
	if (ud_n > 0) {
		uint8_t *p = t + po + (size_t)p_idx * LP_PART_SIZE;
		my_memcpy(p, "userdata_gsi", 12);
		put_u32le(p + 36, 0u);     /* attrs = 0 (read-write) */
		put_u32le(p + 40, e_idx);
		put_u32le(p + 44, ud_n);
		put_u32le(p + 48, 0u);     /* group_index = 0 */
		for (uint32_t i = 0; i < ud_n; i++) {
			uint8_t *ex = t + eo + (size_t)(e_idx + i) * LP_EXT_SIZE;
			if ((ud_ext[i].len_byte % 4096) || (ud_ext[i].phys_byte % 4096)) return -1;
			put_u64le(ex + 0, ud_ext[i].len_byte / 512ULL);
			put_u32le(ex + 8, LP_TARGET_LINEAR);
			put_u64le(ex + 12, ud_ext[i].phys_byte / 512ULL);
			put_u32le(ex + 20, 0u);
		}
		p_idx++;
		e_idx += ud_n;
	}
	{
		uint8_t *p = t + po + (size_t)p_idx * LP_PART_SIZE;
		my_memcpy(p, "system_gsi", 10);
		put_u32le(p + 36, LP_ATTR_READONLY);
		put_u32le(p + 40, e_idx);
		put_u32le(p + 44, sys_n);
		put_u32le(p + 48, 0u);
		for (uint32_t i = 0; i < sys_n; i++) {
			uint8_t *ex = t + eo + (size_t)(e_idx + i) * LP_EXT_SIZE;
			if ((sys_ext[i].len_byte % 4096) || (sys_ext[i].phys_byte % 4096)) return -1;
			put_u64le(ex + 0, sys_ext[i].len_byte / 512ULL);
			put_u32le(ex + 8, LP_TARGET_LINEAR);
			put_u64le(ex + 12, sys_ext[i].phys_byte / 512ULL);
			put_u32le(ex + 20, 0u);
		}
	}

	/* Group[0]: "default" */
	my_memcpy(t + go, "default", 7);

	/* BlockDevice[0]: "userdata" (matches live gsid 10.0) */
	uint8_t *bd = t + bo;
	put_u64le(bd + 0, 2048ULL);         /* first_logical_sector */
	put_u32le(bd + 8, 524288u);         /* alignment */
	put_u32le(bd + 12, 0u);             /* alignment_offset */
	put_u64le(bd + 16, userdata_bytes); /* size */
	my_memcpy(bd + 24, "userdata", 8);
	put_u32le(bd + 60, 0u);             /* flags */

	/* LpMetadataHeader (offset 4096, size=128) */
	uint8_t *h = buf + LP_GEOM_BUF_SIZE;
	put_u32le(h + 0, LP_HEADER_MAGIC);
	put_u16le(h + 4, 10u);              /* major_version = 10 */
	put_u16le(h + 6, 0u);               /* minor_version = 0 */
	put_u32le(h + 8, LP_HEADER_SIZE);
	put_u32le(h + 44, tsize);
	sha256(t, tsize, cs);
	my_memcpy(h + 48, cs, 32);
	put_u32le(h + 80, po);  put_u32le(h + 84, pn);  put_u32le(h + 88, LP_PART_SIZE);
	put_u32le(h + 92, eo);  put_u32le(h + 96, en);  put_u32le(h + 100, LP_EXT_SIZE);
	put_u32le(h + 104, go); put_u32le(h + 108, 1u); put_u32le(h + 112, LP_GROUP_SIZE);
	put_u32le(h + 116, bo); put_u32le(h + 120, 1u); put_u32le(h + 124, LP_BDEV_SIZE);
	sha256(h, LP_HEADER_SIZE, cs);
	my_memcpy(h + 12, cs, 32);

	*out_len = total;
	return 0;
}

static int verify_lp_metadata_buf(const uint8_t *buf, size_t len)
{
	if (len < LP_GEOM_BUF_SIZE + LP_HEADER_SIZE) return -1;
	if (get_u32le(buf) != LP_GEOMETRY_MAGIC) return -1;
	uint32_t gsz = get_u32le(buf + 4);
	if (gsz != LP_GEOM_STRUCT_SIZE) return -1;
	uint8_t tmp[LP_HEADER_SIZE], cs[32];
	my_memcpy(tmp, buf, LP_GEOM_STRUCT_SIZE);
	my_memset(tmp + 8, 0, 32);
	sha256(tmp, LP_GEOM_STRUCT_SIZE, cs);
	if (my_memcmp(cs, buf + 8, 32) != 0) return -1;

	const uint8_t *h = buf + LP_GEOM_BUF_SIZE;
	if (get_u32le(h) != LP_HEADER_MAGIC) return -1;
	uint32_t hsz = get_u32le(h + 8);
	uint32_t tsize = get_u32le(h + 44);
	if (hsz != LP_HEADER_SIZE || LP_GEOM_BUF_SIZE + hsz + tsize != len) return -1;
	my_memcpy(tmp, h, hsz);
	my_memset(tmp + 12, 0, 32);
	sha256(tmp, hsz, cs);
	if (my_memcmp(cs, h + 12, 32) != 0) return -1;
	sha256(h + hsz, tsize, cs);
	if (my_memcmp(cs, h + 48, 32) != 0) return -1;
	return 0;
}

static void print_ext_diag(const struct fiemap_extent *fe, uint64_t expected_total, uint64_t cur)
{
	out_str(2, "  ext: log=");
	out_u64(2, fe->fe_logical);
	out_str(2, " phys=");
	out_hex(2, fe->fe_physical);
	out_str(2, " len=");
	out_u64(2, fe->fe_length);
	out_str(2, " flags=");
	out_hex(2, fe->fe_flags);
	out_str(2, " expected=");
	out_u64(2, cur);
	out_str(2, " file_size=");
	out_u64(2, expected_total);
	out_str(2, "\n");
}

/* F2FS SET_PIN_FILE rounds final fallocate'd extent up to a 2 MiB segment boundary past i_size. */
#define F2FS_SEG_BYTES (2ULL * 1024ULL * 1024ULL)

/* ---- Pure extent validator (unit-testable directly with synthetic fiemap extents) ---- */
static int validate_extent_list(
    const struct fiemap_extent *exts, uint32_t count,
    uint64_t expected_total, uint64_t max_blk_bytes,
    uint64_t *io_logical, struct dsu_ext_rec *out, uint32_t *io_out_n, int *out_saw_last)
{
	uint64_t cur = *io_logical;
	uint32_t n = *io_out_n;
	for (uint32_t i = 0; i < count; i++) {
		const struct fiemap_extent *fe = &exts[i];
		if (fe->fe_flags & FORBIDDEN_FIEMAP_FLAGS) {
			out_str(2, "ERROR: forbidden FIEMAP extent flag ");
			out_hex(2, fe->fe_flags);
			out_str(2, "\n");
			print_ext_diag(fe, expected_total, cur);
			return -1;
		}
		if (fe->fe_length == 0 || (fe->fe_physical % 4096ULL) != 0 || (fe->fe_length % 4096ULL) != 0) {
			ERR("unaligned or empty extent\n");
			print_ext_diag(fe, expected_total, cur);
			return -1;
		}
		if (fe->fe_logical != cur) {
			ERR("non-contiguous/gap extent\n");
			print_ext_diag(fe, expected_total, cur);
			return -1;
		}
		if (cur >= expected_total) {
			ERR("FIEMAP extent starts at or past file size\n");
			print_ext_diag(fe, expected_total, cur);
			return -1;
		}
		uint64_t use_len = fe->fe_length;
		if (use_len > expected_total - cur) {
			uint64_t tail_room = expected_total - cur;
			uint64_t overrun = use_len - tail_room;
			if ((fe->fe_flags & FIEMAP_EXTENT_LAST) &&
			    (tail_room % 4096ULL) == 0 &&
			    overrun <= F2FS_SEG_BYTES) {
				out_str(1, "FIEMAP: clipped F2FS tail segment rounding (+");
				out_u64(1, overrun);
				out_str(1, " B) on final extent to exact file size ");
				out_u64(1, expected_total);
				out_str(1, "\n");
				use_len = tail_room;
			} else {
				ERR("FIEMAP extent extends past file size\n");
				print_ext_diag(fe, expected_total, cur);
				return -1;
			}
		}
		if (use_len > max_blk_bytes || fe->fe_physical > max_blk_bytes - use_len) {
			ERR("FIEMAP extent exceeds userdata block device size\n");
			print_ext_diag(fe, expected_total, cur);
			return -1;
		}
		/* Coalesce physically adjacent extents to keep table compact */
		if (n > 0 && out[n - 1].phys_byte + out[n - 1].len_byte == fe->fe_physical &&
		    out[n - 1].log_byte + out[n - 1].len_byte == fe->fe_logical) {
			out[n - 1].len_byte += use_len;
		} else {
			if (n >= DSU_MAX_EXTENTS) {
				out_str(2, "ERROR: file has more than ");
				out_u64(2, DSU_MAX_EXTENTS);
				out_str(2, " extents (fragmented /data)\n");
				print_ext_diag(fe, expected_total, cur);
				return -1;
			}
			out[n].phys_byte = fe->fe_physical;
			out[n].len_byte = use_len;
			out[n].log_byte = fe->fe_logical;
			n++;
		}
		cur += use_len;
		if (fe->fe_flags & FIEMAP_EXTENT_LAST) {
			*out_saw_last = 1;
			break;
		}
	}
	*io_logical = cur;
	*io_out_n = n;
	return 0;
}

/* ---- Pre-flight safety gates ---- */
static int check_no_fscrypt(int fd, const char *label)
{
	unsigned long flags = 0;
	long r = sys_ioctl(fd, FS_IOC_GETFLAGS, &flags);
	if (r == 0 && (flags & FS_ENCRYPT_FL)) {
		out_str(2, "ERROR: FS_ENCRYPT_FL is set on ");
		out_str(2, label);
		out_str(2, " (encrypted blocks cannot be read by loader.efi)\n");
		return -1;
	}
	/* v1 policy query: succeeding means an encryption policy EXISTS -> abort! */
	uint8_t pol[16];
	my_memset(pol, 0, sizeof(pol));
	r = sys_ioctl(fd, FS_IOC_GET_ENCRYPTION_POLICY, pol);
	if (r == 0) {
		out_str(2, "ERROR: fscrypt v1 policy present on ");
		out_str(2, label);
		out_str(2, " (refusing encrypted storage)\n");
		return -1;
	}
	if (r != -ENODATA && r != -ENOENT && r != -ENOTTY && r != -EOPNOTSUPP && r != -EINVAL) {
		out_str(2, "ERROR: unexpected FS_IOC_GET_ENCRYPTION_POLICY rc=");
		out_i64(2, r);
		out_str(2, " on ");
		out_str(2, label);
		out_str(2, "\n");
		return -1;
	}
	/* v1/v2 extended policy query: buffer = u64 policy_size + 248 bytes */
	uint8_t ex_buf[256];
	my_memset(ex_buf, 0, sizeof(ex_buf));
	put_u64le(ex_buf, sizeof(ex_buf) - 8);
	r = sys_ioctl(fd, FS_IOC_GET_ENCRYPTION_POLICY_EX, ex_buf);
	if (r == 0) {
		out_str(2, "ERROR: fscrypt policy (EX) present on ");
		out_str(2, label);
		out_str(2, " (refusing encrypted storage)\n");
		return -1;
	}
	if (r != -ENODATA && r != -ENOENT && r != -ENOTTY && r != -EOPNOTSUPP) {
		out_str(2, "ERROR: unexpected FS_IOC_GET_ENCRYPTION_POLICY_EX rc=");
		out_i64(2, r);
		out_str(2, " on ");
		out_str(2, label);
		out_str(2, "\n");
		return -1;
	}
	return 0;
}

/* Linux F2FS_IOC_GET_PIN_FILE returns i_gc_failures[GC_FAILURE_PIN] (0 when freshly pinned),
 * NOT boolean 1. Verify pinning support via SET_PIN_FILE(1) == 0 plus GET_PIN_FILE == 0. */
static int check_pin_enabled(int fd, const char *label)
{
	uint32_t gc_fails = 0xFFFFFFFFu;
	long r = sys_ioctl(fd, F2FS_IOC_GET_PIN_FILE, &gc_fails);
	if (r != 0 || gc_fails == 0xFFFFFFFFu) {
		out_str(2, "ERROR: F2FS_IOC_GET_PIN_FILE failed on ");
		out_str(2, label);
		out_str(2, " (rc=");
		out_i64(2, r);
		out_str(2, ")\n");
		return -1;
	}
	return 0;
}

static int set_and_verify_pin(int fd, const char *label)
{
	uint32_t pin = 1u;
	long r = sys_ioctl(fd, F2FS_IOC_SET_PIN_FILE, &pin);
	if (r != 0) {
		out_str(2, "ERROR: F2FS_IOC_SET_PIN_FILE failed on ");
		out_str(2, label);
		out_str(2, " (rc=");
		out_i64(2, r);
		out_str(2, ")\n");
		return -1;
	}
	return check_pin_enabled(fd, label);
}

static int collect_fiemap(int fd, uint64_t total_bytes, uint64_t max_blk_bytes,
    struct dsu_ext_rec *out, uint32_t *out_n, const char *label)
{
	uint64_t logical = 0;
	uint32_t n = 0;
	int saw_last = 0;
	uint32_t iters = 0;

	while (!saw_last && logical < total_bytes) {
		if (++iters > DSU_MAX_EXTENTS + 16u) {
			ERR("FIEMAP loop exceeded safety limit\n");
			return -1;
		}
		my_memset(g_fiemap_buf, 0, sizeof(g_fiemap_buf));
		struct fiemap *fm = (struct fiemap *)g_fiemap_buf;
		fm->fm_start = logical;
		fm->fm_length = total_bytes - logical;
		fm->fm_flags = FIEMAP_FLAG_SYNC;
		fm->fm_extent_count = FIEMAP_BATCH;
		long r = sys_ioctl(fd, FS_IOC_FIEMAP, fm);
		if (r != 0) {
			out_str(2, "ERROR: FS_IOC_FIEMAP failed on ");
			out_str(2, label);
			out_str(2, " (rc=");
			out_i64(2, r);
			out_str(2, ")\n");
			return -1;
		}
		if (fm->fm_mapped_extents == 0) {
			ERR("FIEMAP returned 0 extents before EOF\n");
			return -1;
		}
		if (validate_extent_list(fm->fm_extents, fm->fm_mapped_extents,
		    total_bytes, max_blk_bytes, &logical, out, &n, &saw_last) != 0) {
			return -1;
		}
	}
	if (logical != total_bytes) {
		out_str(2, "ERROR: FIEMAP covered ");
		out_u64(2, logical);
		out_str(2, " bytes, expected ");
		out_u64(2, total_bytes);
		out_str(2, "\n");
		return -1;
	}
	*out_n = n;
	return 0;
}

static int find_extent_phys(const struct dsu_ext_rec *exts, uint32_t n, uint64_t log_off, uint64_t *phys_out)
{
	for (uint32_t i = 0; i < n; i++) {
		if (log_off >= exts[i].log_byte && log_off - exts[i].log_byte < exts[i].len_byte) {
			uint64_t delta = log_off - exts[i].log_byte;
			if (exts[i].len_byte - delta < 4096ULL) return -1;
			*phys_out = exts[i].phys_byte + delta;
			return 0;
		}
	}
	return -1;
}

/* Read-only plaintext proof: compare raw block device bytes against source file bytes. */
static int verify_raw_plaintext(int blk_fd, int file_fd, uint64_t total_bytes,
    const struct dsu_ext_rec *exts, uint32_t nexts, int expect_zero, const char *label)
{
	if (total_bytes < 4096ULL || nexts == 0) return -1;
	uint64_t samples[12];
	uint32_t ns = 0;
	samples[ns++] = 0ULL;
	if (total_bytes >= 8192ULL) {
		samples[ns++] = ((total_bytes / 2ULL) / 4096ULL) * 4096ULL;
		samples[ns++] = total_bytes - 4096ULL;
	}
	/* Sample up to 8 distinct extents spread across the image */
	uint32_t step = nexts > 8u ? (nexts / 8u) : 1u;
	for (uint32_t i = 0; i < nexts && ns < 12u; i += step) {
		uint64_t off = exts[i].log_byte;
		int dup = 0;
		for (uint32_t j = 0; j < ns; j++) if (samples[j] == off) dup = 1;
		if (!dup) samples[ns++] = off;
	}
	if (nexts > 1u && ns < 12u) {
		uint64_t off = exts[nexts - 1u].log_byte;
		int dup = 0;
		for (uint32_t j = 0; j < ns; j++) if (samples[j] == off) dup = 1;
		if (!dup) samples[ns++] = off;
	}
	for (uint32_t i = 0; i < ns; i++) {
		uint64_t phys = 0;
		if (find_extent_phys(exts, nexts, samples[i], &phys) != 0) {
			ERR("Internal error mapping sample offset to physical sector\n");
			return -1;
		}
		if (pread_full(blk_fd, g_blk_buf, 4096, phys) != 0) {
			out_str(2, "ERROR: raw block read failed at phys=");
			out_hex(2, phys);
			out_str(2, " (");
			out_str(2, label);
			out_str(2, ")\n");
			return -1;
		}
		if (expect_zero) {
			for (size_t k = 0; k < 4096; k++) {
				if (g_blk_buf[k] != 0) {
					out_str(2, "ERROR: raw block plaintext check failed (non-zero byte in zeroed ");
					out_str(2, label);
					out_str(2, " at offset=");
					out_u64(2, samples[i] + k);
					out_str(2, " phys=");
					out_hex(2, phys);
					out_str(2, ")\n");
					return -1;
				}
			}
		} else {
			if (pread_full(file_fd, g_file_buf, 4096, samples[i]) != 0) {
				ERR("file read failed during plaintext verification\n");
				return -1;
			}
			if (my_memcmp(g_blk_buf, g_file_buf, 4096) != 0) {
				out_str(2, "ERROR: PLAINTEXT MISMATCH on ");
				out_str(2, label);
				out_str(2, " at logical=");
				out_u64(2, samples[i]);
				out_str(2, " phys=");
				out_hex(2, phys);
				out_str(2, " (raw UFS bytes differ from file bytes; encryption or cache mismatch!)\n");
				return -1;
			}
		}
	}
	return 0;
}

/* Stream /proc/mounts line-by-line (Android mount tables exceed 20 KiB) for exact mountpoint. */
static int find_mount_source(const char *target, char *src_out, size_t cap)
{
	int fd = (int)sys_openat(AT_FDCWD, "/proc/mounts", O_RDONLY | O_CLOEXEC, 0);
	if (fd < 0) return -1;
	char rbuf[4096];
	char line[2048];
	size_t lpos = 0;
	int found = 0;

	for (;;) {
		long r = sys_read(fd, rbuf, sizeof(rbuf));
		if (r <= 0) {
			if (r == -EINTR) continue;
			break;
		}
		for (long i = 0; i < r && !found; i++) {
			char c = rbuf[i];
			if (c == '\n') {
				line[lpos] = 0;
				char *p = line;
				char *src = p;
				while (*p && *p != ' ') p++;
				if (*p) {
					*p++ = 0;
					char *mnt = p;
					while (*p && *p != ' ') p++;
					if (*p) *p = 0;
					if (my_strcmp(mnt, target) == 0) {
						size_t sl = my_strlen(src);
						if (sl + 1 <= cap) {
							my_memcpy(src_out, src, sl + 1);
							found = 1;
						}
					}
				}
				lpos = 0;
			} else if (lpos + 1 < sizeof(line)) {
				line[lpos++] = c;
			}
		}
		if (found) break;
	}
	sys_close(fd);
	return found ? 0 : -1;
}

static int is_dm_or_virtual_dev(const char *dev)
{
	if (my_strncmp(dev, "/dev/block/dm-", 14) == 0) return 1;
	if (my_strncmp(dev, "/dev/dm-", 8) == 0) return 1;
	if (my_strncmp(dev, "/dev/block/loop", 15) == 0) return 1;
	if (my_strncmp(dev, "/dev/block/", 11) != 0) return 1;
	return 0;
}

static int ensure_dir(const char *path, uint32_t mode)
{
	long r = sys_mkdirat(AT_FDCWD, path, mode);
	if (r == 0 || r == -EEXIST) return 0;
	return (int)r;
}

/* Zero-overwrite an existing regular file on ext4/non-CoW before unlinking so
 * dsu_find() never sees a leftover 4 KiB LP_GEOMETRY_MAGIC copy in free space. */
static void zero_and_unlink(int dirfd, const char *name, uint64_t fs_type)
{
	struct linux_stat st;
	if (sys_newfstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode)) {
		return;
	}
	if (fs_type == EXT4_SUPER_MAGIC && st.st_size > 0) {
		int fd = (int)sys_openat(dirfd, name, O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0);
		if (fd >= 0) {
			uint64_t left = (uint64_t)st.st_size;
			uint64_t off = 0;
			my_memset(g_blk_buf, 0, sizeof(g_blk_buf));
			while (left > 0) {
				size_t take = left > sizeof(g_blk_buf) ? sizeof(g_blk_buf) : (size_t)left;
				if (pwrite_full(fd, g_blk_buf, take, off) != 0) break;
				off += take;
				left -= take;
			}
			sys_fsync(fd);
			sys_close(fd);
		}
	}
	sys_unlinkat(dirfd, name, 0);
}

static int write_file_from_source(int dirfd, const char *tmp_name, int src_fd,
    uint64_t total_bytes, int zero_fill, uint64_t max_blk_bytes,
    struct dsu_ext_rec *exts, uint32_t *out_nexts, int *out_fd)
{
	sys_unlinkat(dirfd, tmp_name, 0);
	int fd = (int)sys_openat(dirfd, tmp_name, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0) {
		out_str(2, "ERROR: cannot create ");
		out_str(2, tmp_name);
		out_str(2, " (rc=");
		out_i64(2, fd);
		out_str(2, ")\n");
		return -1;
	}
	if (check_no_fscrypt(fd, tmp_name) != 0) goto fail;
	if (set_and_verify_pin(fd, tmp_name) != 0) goto fail;

	long fr = sys_fallocate(fd, 0, 0, (int64_t)total_bytes);
	if (fr != 0) {
		out_str(2, "ERROR: fallocate failed for ");
		out_str(2, tmp_name);
		out_str(2, " size=");
		out_u64(2, total_bytes);
		out_str(2, " (rc=");
		out_i64(2, fr);
		out_str(2, ")\n");
		goto fail;
	}

	if (zero_fill) {
		my_memset(g_io_buf, 0, sizeof(g_io_buf));
	}
	uint64_t off = 0;
	uint64_t next_pct = 10;
	while (off < total_bytes) {
		size_t take = (total_bytes - off) > IO_CHUNK_BYTES ? IO_CHUNK_BYTES : (size_t)(total_bytes - off);
		if (!zero_fill) {
			if (pread_full(src_fd, g_io_buf, take, off) != 0) {
				ERR("failed reading source system.apfs\n");
				goto fail;
			}
		}
		if (pwrite_full(fd, g_io_buf, take, off) != 0) {
			out_str(2, "ERROR: failed writing ");
			out_str(2, tmp_name);
			out_str(2, " at offset=");
			out_u64(2, off);
			out_str(2, "\n");
			goto fail;
		}
		off += take;
		if (!zero_fill && total_bytes > 0) {
			uint64_t pct = (off * 100ULL) / total_bytes;
			if (pct >= next_pct || off == total_bytes) {
				out_str(1, "Progress: ");
				out_u64(1, pct);
				out_str(1, "%\n");
				next_pct = pct + 10;
			}
		}
	}
	if (sys_fsync(fd) != 0) {
		ERR("fsync failed\n");
		goto fail;
	}
	if (check_pin_enabled(fd, tmp_name) != 0) goto fail;
	if (collect_fiemap(fd, total_bytes, max_blk_bytes, exts, out_nexts, tmp_name) != 0) goto fail;
	*out_fd = fd;
	return 0;
fail:
	sys_close(fd);
	sys_unlinkat(dirfd, tmp_name, 0);
	return -1;
}

static int open_blk_readonly(const char *blk_path, uint64_t *out_bytes, uint64_t *out_rdev)
{
	int fd = (int)sys_openat(AT_FDCWD, blk_path, O_RDONLY | O_DIRECT | O_CLOEXEC, 0);
	if (fd < 0) {
		fd = (int)sys_openat(AT_FDCWD, blk_path, O_RDONLY | O_CLOEXEC, 0);
	}
	if (fd < 0) {
		out_str(2, "ERROR: cannot open block device read-only: ");
		out_str(2, blk_path);
		out_str(2, " (rc=");
		out_i64(2, fd);
		out_str(2, ")\n");
		return -1;
	}
	struct linux_stat st;
	if (sys_fstat(fd, &st) != 0 || !S_ISBLK(st.st_mode)) {
		out_str(2, "ERROR: not a block device: ");
		out_str(2, blk_path);
		out_str(2, "\n");
		sys_close(fd);
		return -1;
	}
	uint64_t sz = 0;
	if (sys_ioctl(fd, BLKGETSIZE64, &sz) != 0 || sz == 0) {
		ERR("BLKGETSIZE64 failed\n");
		sys_close(fd);
		return -1;
	}
	*out_bytes = sz;
	if (out_rdev) *out_rdev = (uint64_t)st.st_rdev;
	return fd;
}

/* ---- Commands ---- */
static int cmd_status(const char *data_dir, const char *meta_dir)
{
	char sys_p[256], ud_p[256], meta_p[256];
	if (join_path(sys_p, sizeof(sys_p), data_dir, SYS_IMG_NAME) != 0 ||
	    join_path(ud_p, sizeof(ud_p), data_dir, UD_IMG_NAME) != 0 ||
	    join_path(meta_p, sizeof(meta_p), meta_dir, META_NAME) != 0) {
		return 1;
	}
	struct linux_stat sm, ss, su;
	int have_meta = (sys_newfstatat(AT_FDCWD, meta_p, &sm, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(sm.st_mode) && sm.st_size >= 4224);
	int have_sys  = (sys_newfstatat(AT_FDCWD, sys_p, &ss, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(ss.st_mode) && ss.st_size > 0);
	int have_ud   = (sys_newfstatat(AT_FDCWD, ud_p, &su, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(su.st_mode) && su.st_size > 0);
	if (have_meta && have_sys) {
		out_str(1, "mode=direct\nstatus=installed\nsystem_bytes=");
		out_u64(1, (uint64_t)ss.st_size);
		out_str(1, "\nuserdata_bytes=");
		out_u64(1, have_ud ? (uint64_t)su.st_size : 0ULL);
		out_str(1, "\nlp_metadata_bytes=");
		out_u64(1, (uint64_t)sm.st_size);
		out_str(1, "\n");
		return 0;
	}
	out_str(1, "mode=none\nstatus=normal\n");
	return 0;
}

static int cmd_wipe(const char *data_dir, const char *meta_dir)
{
	int mdfd = (int)sys_openat(AT_FDCWD, meta_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
	if (mdfd >= 0) {
		struct linux_statfs sf;
		uint64_t fst = 0;
		if (sys_fstatfs(mdfd, &sf) == 0) fst = (uint64_t)sf.f_type;
		zero_and_unlink(mdfd, META_TMP_NAME, fst);
		zero_and_unlink(mdfd, META_NAME, fst);
		sys_fsync(mdfd);
		sys_close(mdfd);
	}
	int ddfd = (int)sys_openat(AT_FDCWD, data_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
	if (ddfd >= 0) {
		sys_unlinkat(ddfd, SYS_TMP_NAME, 0);
		sys_unlinkat(ddfd, SYS_IMG_NAME, 0);
		sys_unlinkat(ddfd, UD_TMP_NAME, 0);
		sys_unlinkat(ddfd, UD_IMG_NAME, 0);
		sys_fsync(ddfd);
		sys_close(ddfd);
	}
	sys_sync();
	LOG("Direct-mode DSU files wiped (Android data untouched).\n");
	return 0;
}

static int cmd_install(const char *sys_src, uint64_t ud_mb, int keep_ud,
    const char *ud_dev, const char *data_dir, const char *meta_dir, int allow_dm)
{
	if (!sys_src || !*sys_src) { ERR("missing --system <path>\n"); return 1; }
	if (ud_mb != 0 && (ud_mb < 64 || ud_mb > 16384)) {
		ERR("--userdata-mb must be 0 or 64..16384\n");
		return 1;
	}
	uint64_t ud_bytes = ud_mb * 1024ULL * 1024ULL;

	/* Gate 1: Confirm /data mount source is raw non-DM block device matching userdata (by st_rdev) */
	char mnt_src[256];
	if (!allow_dm) {
		if (find_mount_source("/data", mnt_src, sizeof(mnt_src)) != 0) {
			ERR("cannot determine /data mount source from /proc/mounts\n");
			return 1;
		}
		if (is_dm_or_virtual_dev(mnt_src)) {
			out_str(2, "ERROR: /data is mounted on ");
			out_str(2, mnt_src);
			out_str(2, " (device-mapper/virtual). Use primary gsi_tool instead.\n");
			return 1;
		}
		struct linux_stat ud_st, mnt_st;
		if (sys_newfstatat(AT_FDCWD, ud_dev, &ud_st, 0) != 0 || !S_ISBLK(ud_st.st_mode)) {
			out_str(2, "ERROR: cannot stat userdata block device: ");
			out_str(2, ud_dev);
			out_str(2, "\n");
			return 1;
		}
		if (sys_newfstatat(AT_FDCWD, mnt_src, &mnt_st, 0) != 0 || !S_ISBLK(mnt_st.st_mode)) {
			out_str(2, "ERROR: cannot stat /data mount source block device: ");
			out_str(2, mnt_src);
			out_str(2, "\n");
			return 1;
		}
		if (ud_st.st_rdev != mnt_st.st_rdev) {
			out_str(2, "ERROR: /data mount source (");
			out_str(2, mnt_src);
			out_str(2, ") device id != userdata target (");
			out_str(2, ud_dev);
			out_str(2, ")\n");
			return 1;
		}
		out_str(1, "Verified raw non-DM /data device: ");
		out_str(1, mnt_src);
		out_str(1, " (matches ");
		out_str(1, ud_dev);
		out_str(1, ")\n");
	}

	/* Gate 2: Open userdata block device STRICTLY O_RDONLY */
	uint64_t blk_bytes = 0, blk_rdev = 0;
	int blk_fd = open_blk_readonly(ud_dev, &blk_bytes, &blk_rdev);
	if (blk_fd < 0) return 1;

	/* Gate 3: Ensure target dirs exist; verify F2FS on data_dir and zero fscrypt */
	if (ensure_dir(data_dir, 0700) != 0) {
		ERR("cannot create data dir\n");
		sys_close(blk_fd);
		return 1;
	}
	if (ensure_dir(meta_dir, 0755) != 0) {
		ERR("cannot create meta dir\n");
		sys_close(blk_fd);
		return 1;
	}
	int ddfd = (int)sys_openat(AT_FDCWD, data_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
	int mdfd = (int)sys_openat(AT_FDCWD, meta_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
	if (ddfd < 0 || mdfd < 0) {
		ERR("cannot open target directories\n");
		if (ddfd >= 0) sys_close(ddfd);
		if (mdfd >= 0) sys_close(mdfd);
		sys_close(blk_fd);
		return 1;
	}
	struct linux_statfs data_sf, meta_sf;
	if (sys_fstatfs(ddfd, &data_sf) != 0 || sys_fstatfs(mdfd, &meta_sf) != 0) {
		ERR("fstatfs failed\n");
		goto err_dirs;
	}
	if ((uint64_t)data_sf.f_type != F2FS_SUPER_MAGIC) {
		out_str(2, "ERROR: /data filesystem magic ");
		out_hex(2, (uint64_t)data_sf.f_type);
		out_str(2, " is not F2FS (0xf2f52010); refusing unpinnable filesystem\n");
		goto err_dirs;
	}
	if (check_no_fscrypt(ddfd, data_dir) != 0) goto err_dirs;

	/* Gate 4: Validate system.apfs source */
	int src_fd = (int)sys_openat(AT_FDCWD, sys_src, O_RDONLY | O_CLOEXEC, 0);
	if (src_fd < 0) {
		ERR("cannot open source system.apfs\n");
		goto err_dirs;
	}
	struct linux_stat src_st;
	if (sys_fstat(src_fd, &src_st) != 0 || !S_ISREG(src_st.st_mode) || src_st.st_size <= 0) {
		ERR("source system.apfs is not a non-empty regular file\n");
		sys_close(src_fd);
		goto err_dirs;
	}
	uint64_t sys_bytes = (uint64_t)src_st.st_size;
	if ((sys_bytes % 4096ULL) != 0) {
		ERR("system.apfs size is not 4096-byte aligned\n");
		sys_close(src_fd);
		goto err_dirs;
	}

	/* Gate 5: If keeping userdata_gsi, verify it first before allocating anything */
	g_ud_next = 0;
	if (keep_ud && ud_bytes > 0) {
		int ufd = (int)sys_openat(ddfd, UD_IMG_NAME, O_RDONLY | O_NOFOLLOW | O_CLOEXEC, 0);
		if (ufd < 0) {
			ERR("--keep-userdata set but existing userdata_gsi.img.0000 missing\n");
			sys_close(src_fd);
			goto err_dirs;
		}
		struct linux_stat ust;
		if (sys_fstat(ufd, &ust) != 0 || !S_ISREG(ust.st_mode) || (uint64_t)ust.st_size != ud_bytes ||
		    check_no_fscrypt(ufd, UD_IMG_NAME) != 0 ||
		    check_pin_enabled(ufd, UD_IMG_NAME) != 0 ||
		    collect_fiemap(ufd, ud_bytes, blk_bytes, g_ud_ext, &g_ud_next, UD_IMG_NAME) != 0) {
			sys_close(ufd);
			sys_close(src_fd);
			ERR("existing userdata_gsi failed safety verification; refusing to modify\n");
			goto err_dirs;
		}
		sys_close(ufd);
		out_str(1, "Verified existing userdata_gsi (");
		out_u64(1, ud_mb);
		out_str(1, " MiB, ");
		out_u64(1, g_ud_next);
		out_str(1, " extents) — keeping iOS data untouched.\n");
	}

	/* Gate 6: Free space check on /data and /metadata */
	uint64_t data_free = (uint64_t)data_sf.f_bavail * (uint64_t)data_sf.f_bsize;
	uint64_t meta_free = (uint64_t)meta_sf.f_bavail * (uint64_t)meta_sf.f_bsize;
	uint64_t need = sys_bytes + (keep_ud ? 0ULL : ud_bytes) + HEADROOM_BYTES;
	if (data_free < need) {
		out_str(2, "ERROR: insufficient /data free space: need=");
		out_u64(2, need);
		out_str(2, " avail=");
		out_u64(2, data_free);
		out_str(2, "\n");
		sys_close(src_fd);
		goto err_dirs;
	}
	if (meta_free < META_MIN_FREE) {
		ERR("insufficient /metadata free space (<512 KiB)\n");
		sys_close(src_fd);
		goto err_dirs;
	}

	/* Step 7: Allocate, pin, write, fsync, FIEMAP-validate, and raw-verify system_gsi.img.new */
	out_str(1, "Direct-FIEMAP: writing system_gsi (");
	out_u64(1, sys_bytes);
	out_str(1, " bytes)...\n");
	int sys_fd = -1, ud_fd = -1;
	int created_ud_tmp = 0;
	g_sys_next = 0;
	if (write_file_from_source(ddfd, SYS_TMP_NAME, src_fd, sys_bytes, 0, blk_bytes,
	    g_sys_ext, &g_sys_next, &sys_fd) != 0) {
		sys_close(src_fd);
		goto err_dirs;
	}
	sys_close(src_fd);
	sys_sync();
	if (verify_raw_plaintext(blk_fd, sys_fd, sys_bytes, g_sys_ext, g_sys_next, 0, "system_gsi") != 0) {
		sys_close(sys_fd);
		sys_unlinkat(ddfd, SYS_TMP_NAME, 0);
		goto err_dirs;
	}
	sys_close(sys_fd);
	out_str(1, "Verified system_gsi plaintext on raw UFS (");
	out_u64(1, g_sys_next);
	out_str(1, " extents).\n");

	/* Step 8: If creating fresh userdata_gsi, allocate, pin, zero-fill, FIEMAP & raw-verify */
	if (!keep_ud && ud_bytes > 0) {
		out_str(1, "Direct-FIEMAP: allocating & zeroing userdata_gsi (");
		out_u64(1, ud_mb);
		out_str(1, " MiB)...\n");
		if (write_file_from_source(ddfd, UD_TMP_NAME, -1, ud_bytes, 1, blk_bytes,
		    g_ud_ext, &g_ud_next, &ud_fd) != 0) {
			sys_unlinkat(ddfd, SYS_TMP_NAME, 0);
			goto err_dirs;
		}
		created_ud_tmp = 1;
		sys_sync();
		if (verify_raw_plaintext(blk_fd, ud_fd, ud_bytes, g_ud_ext, g_ud_next, 1, "userdata_gsi") != 0) {
			sys_close(ud_fd);
			sys_unlinkat(ddfd, UD_TMP_NAME, 0);
			sys_unlinkat(ddfd, SYS_TMP_NAME, 0);
			goto err_dirs;
		}
		sys_close(ud_fd);
		out_str(1, "Verified userdata_gsi plaintext zeroes on raw UFS (");
		out_u64(1, g_ud_next);
		out_str(1, " extents).\n");
	}
	sys_close(blk_fd);
	blk_fd = -1;

	/* Step 9: Build & self-verify liblp 10.0 lp_metadata in memory BEFORE committing renames */
	size_t meta_len = 0;
	if (build_lp_metadata(g_meta_buf, sizeof(g_meta_buf), &meta_len, blk_bytes,
	    g_sys_ext, g_sys_next, g_ud_ext, g_ud_next) != 0 ||
	    verify_lp_metadata_buf(g_meta_buf, meta_len) != 0) {
		ERR("failed building or verifying liblp metadata\n");
		if (created_ud_tmp) sys_unlinkat(ddfd, UD_TMP_NAME, 0);
		sys_unlinkat(ddfd, SYS_TMP_NAME, 0);
		goto err_dirs;
	}

	/* Step 10: Write lp_metadata.new, fsync, zero old lp_metadata (no duplicate copy!), rename */
	sys_unlinkat(mdfd, META_TMP_NAME, 0);
	int mnew = (int)sys_openat(mdfd, META_TMP_NAME, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
	if (mnew < 0 || pwrite_full(mnew, g_meta_buf, meta_len, 0) != 0 || sys_fsync(mnew) != 0) {
		ERR("failed writing lp_metadata.new\n");
		if (mnew >= 0) sys_close(mnew);
		sys_unlinkat(mdfd, META_TMP_NAME, 0);
		if (created_ud_tmp) sys_unlinkat(ddfd, UD_TMP_NAME, 0);
		sys_unlinkat(ddfd, SYS_TMP_NAME, 0);
		goto err_dirs;
	}
	sys_fchmod(mnew, 0644);
	sys_close(mnew);

	/* Commit backing image renames in /data/gsi/dsu */
	if (sys_renameat(ddfd, SYS_TMP_NAME, ddfd, SYS_IMG_NAME) != 0) {
		ERR("rename system_gsi.img.new failed\n");
		sys_unlinkat(mdfd, META_TMP_NAME, 0);
		goto err_dirs;
	}
	if (created_ud_tmp) {
		if (sys_renameat(ddfd, UD_TMP_NAME, ddfd, UD_IMG_NAME) != 0) {
			ERR("rename userdata_gsi.img.new failed\n");
			sys_unlinkat(mdfd, META_TMP_NAME, 0);
			goto err_dirs;
		}
	} else if (!keep_ud && ud_bytes == 0) {
		sys_unlinkat(ddfd, UD_IMG_NAME, 0);
	}
	sys_fsync(ddfd);

	/* Eliminate any prior copy of lp_metadata magic in ext4 before final rename */
	zero_and_unlink(mdfd, META_NAME, (uint64_t)meta_sf.f_type);
	if (sys_renameat(mdfd, META_TMP_NAME, mdfd, META_NAME) != 0) {
		ERR("rename lp_metadata.new failed\n");
		goto err_dirs;
	}
	sys_fsync(mdfd);
	sys_sync();
	sys_close(ddfd);
	sys_close(mdfd);
	out_str(1, "Direct-FIEMAP DSU installed: lp_metadata=");
	out_u64(1, meta_len);
	out_str(1, " bytes at ");
	out_str(1, meta_dir);
	out_str(1, "/" META_NAME "\n");
	return 0;

err_dirs:
	sys_close(ddfd);
	sys_close(mdfd);
	if (blk_fd >= 0) sys_close(blk_fd);
	return 1;
}

/* Read-only / safe temp-file probe (creates & deletes 64 KiB file in --dir). */
static int cmd_probe(const char *dir, const char *blk_opt, int allow_dm)
{
	char mnt_src[256];
	if (find_mount_source("/data", mnt_src, sizeof(mnt_src)) == 0) {
		out_str(1, "data_mount_source=");
		out_str(1, mnt_src);
		out_str(1, "\ndata_is_non_dm=");
		out_str(1, is_dm_or_virtual_dev(mnt_src) ? "0\n" : "1\n");
	}
	int dfd = (int)sys_openat(AT_FDCWD, dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
	if (dfd < 0) { ERR("cannot open probe dir\n"); return 1; }
	struct linux_statfs sf;
	if (sys_fstatfs(dfd, &sf) != 0) { ERR("fstatfs failed\n"); sys_close(dfd); return 1; }
	out_str(1, "fs_magic=");
	out_hex(1, (uint64_t)sf.f_type);
	out_str(1, "\nis_f2fs=");
	out_str(1, (uint64_t)sf.f_type == F2FS_SUPER_MAGIC ? "1\n" : "0\n");
	int enc_rc = check_no_fscrypt(dfd, dir);
	out_str(1, "dir_unencrypted=");
	out_str(1, enc_rc == 0 ? "1\n" : "0\n");

	static const char pname[] = ".hakios_dsu_probe.tmp";
	sys_unlinkat(dfd, pname, 0);
	int fd = (int)sys_openat(dfd, pname, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0) { ERR("cannot create probe file\n"); sys_close(dfd); return 1; }
	int file_enc_ok = (check_no_fscrypt(fd, pname) == 0);
	int pin_ok = (set_and_verify_pin(fd, pname) == 0);
	out_str(1, "file_unencrypted=");
	out_str(1, file_enc_ok ? "1\n" : "0\n");
	out_str(1, "pin_file_ok=");
	out_str(1, pin_ok ? "1\n" : "0\n");

	const uint64_t psz = 65536ULL;
	if (pin_ok && sys_fallocate(fd, 0, 0, (int64_t)psz) == 0) {
		for (size_t i = 0; i < psz; i++) g_io_buf[i] = (uint8_t)(0xA5u ^ (i & 0xffu) ^ ((i >> 8) & 0xffu));
		if (pwrite_full(fd, g_io_buf, psz, 0) == 0 && sys_fsync(fd) == 0) {
			uint64_t maxb = 1ULL << 60;
			int blk_fd = -1;
			if (blk_opt && *blk_opt && (allow_dm || !is_dm_or_virtual_dev(blk_opt))) {
				blk_fd = open_blk_readonly(blk_opt, &maxb, NULL);
			}
			uint32_t next = 0;
			int fmap_ok = (collect_fiemap(fd, psz, maxb, g_sys_ext, &next, pname) == 0);
			out_str(1, "fiemap_ok=");
			out_str(1, fmap_ok ? "1\n" : "0\n");
			if (fmap_ok) {
				out_str(1, "probe_extents=");
				out_u64(1, next);
				out_str(1, "\nprobe_first_phys=");
				out_hex(1, g_sys_ext[0].phys_byte);
				out_str(1, "\n");
				if (blk_fd >= 0) {
					sys_sync();
					int pt_ok = (verify_raw_plaintext(blk_fd, fd, psz, g_sys_ext, next, 0, pname) == 0);
					out_str(1, "raw_plaintext_match=");
					out_str(1, pt_ok ? "1\n" : "0\n");
				}
			}
			if (blk_fd >= 0) sys_close(blk_fd);
		}
	}
	sys_close(fd);
	sys_unlinkat(dfd, pname, 0);
	sys_close(dfd);
	return 0;
}

#ifndef DIRECT_HOST_TEST
static int app_main(int argc, char **argv)
#else
static int direct_main(int argc, char **argv)
#endif
{
	if (argc < 2) {
		ERR("usage: hakios-dsu-direct {install|status|wipe|probe} ...\n");
		return 1;
	}
	const char *cmd = argv[1];
	const char *sys_src = NULL;
	const char *ud_dev = DEFAULT_UD_DEV;
	const char *data_dir = DEFAULT_DATA_DIR;
	const char *meta_dir = DEFAULT_META_DIR;
	const char *probe_dir = NULL;
	const char *blk_opt = NULL;
	uint64_t ud_mb = 64;
	int keep_ud = 0, allow_dm = 0;

	for (int i = 2; i < argc; i++) {
		if (my_strcmp(argv[i], "--system") == 0 && i + 1 < argc) sys_src = argv[++i];
		else if (my_strcmp(argv[i], "--userdata-mb") == 0 && i + 1 < argc) {
			if (parse_u64(argv[++i], &ud_mb) != 0) { ERR("bad --userdata-mb\n"); return 1; }
		} else if (my_strcmp(argv[i], "--keep-userdata") == 0) keep_ud = 1;
		else if (my_strcmp(argv[i], "--userdata-dev") == 0 && i + 1 < argc) ud_dev = argv[++i];
		else if (my_strcmp(argv[i], "--data-dir") == 0 && i + 1 < argc) data_dir = argv[++i];
		else if (my_strcmp(argv[i], "--meta-dir") == 0 && i + 1 < argc) meta_dir = argv[++i];
		else if (my_strcmp(argv[i], "--dir") == 0 && i + 1 < argc) probe_dir = argv[++i];
		else if (my_strcmp(argv[i], "--blk") == 0 && i + 1 < argc) blk_opt = argv[++i];
		else if (my_strcmp(argv[i], "--allow-dm") == 0) allow_dm = 1;
		else {
			out_str(2, "ERROR: unknown argument: ");
			out_str(2, argv[i]);
			out_str(2, "\n");
			return 1;
		}
	}

	if (my_strcmp(cmd, "status") == 0) return cmd_status(data_dir, meta_dir);
	if (my_strcmp(cmd, "wipe") == 0) return cmd_wipe(data_dir, meta_dir);
	if (my_strcmp(cmd, "install") == 0) return cmd_install(sys_src, ud_mb, keep_ud, ud_dev, data_dir, meta_dir, allow_dm);
	if (my_strcmp(cmd, "probe") == 0) {
		if (!probe_dir) { ERR("missing --dir <path>\n"); return 1; }
		return cmd_probe(probe_dir, blk_opt, allow_dm);
	}
	ERR("unknown command\n");
	return 1;
}

#ifndef DIRECT_HOST_TEST
/* Freestanding ARM64 entry point: Linux places argc at [sp], argv at sp+8 */
__attribute__((naked, used)) void _start(void)
{
	__asm__ volatile(
		"mov x29, #0\n"
		"mov x30, #0\n"
		"ldr x0, [sp]\n"
		"add x1, sp, #8\n"
		"bl  _start_c\n"
	);
}
static __attribute__((used)) void _start_c(long argc, char **argv)
{
	sys_exit(app_main((int)argc, argv));
}
#else
/* ---- Host unit tests (compile with -DDIRECT_HOST_TEST) ---- */
int main(int argc, char **argv)
{
	if (argc >= 2 && strcmp(argv[1], "--selftest") == 0) {
		/* 1. SHA-256 NIST vectors */
		uint8_t digest[32];
		sha256((const uint8_t *)"", 0, digest);
		const char *exp_empty = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
		char hex[65];
		for (int i = 0; i < 32; i++) sprintf(hex + i * 2, "%02x", digest[i]);
		hex[64] = 0;
		if (strcmp(hex, exp_empty) != 0) { fprintf(stderr, "FAIL sha256('')\n"); return 1; }

		sha256((const uint8_t *)"abc", 3, digest);
		const char *exp_abc = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
		for (int i = 0; i < 32; i++) sprintf(hex + i * 2, "%02x", digest[i]);
		if (strcmp(hex, exp_abc) != 0) { fprintf(stderr, "FAIL sha256('abc')\n"); return 1; }
		printf("PASS: SHA-256 NIST vectors\n");

		/* 2. Extent validator negative & positive cases */
		struct fiemap_extent fe;
		struct dsu_ext_rec out[DSU_MAX_EXTENTS];
		uint64_t logical = 0; uint32_t next = 0; int last = 0;
		uint32_t bad_flags[] = {
			FIEMAP_EXTENT_UNKNOWN, FIEMAP_EXTENT_DELALLOC, FIEMAP_EXTENT_ENCODED,
			FIEMAP_EXTENT_DATA_ENCRYPTED, FIEMAP_EXTENT_NOT_ALIGNED,
			FIEMAP_EXTENT_DATA_INLINE, FIEMAP_EXTENT_DATA_TAIL,
			FIEMAP_EXTENT_UNWRITTEN, FIEMAP_EXTENT_SHARED
		};
		for (size_t i = 0; i < sizeof(bad_flags) / sizeof(bad_flags[0]); i++) {
			memset(&fe, 0, sizeof(fe));
			fe.fe_physical = 4096; fe.fe_length = 4096; fe.fe_flags = bad_flags[i];
			logical = 0; next = 0; last = 0;
			if (validate_extent_list(&fe, 1, 8192, 1048576, &logical, out, &next, &last) == 0) {
				fprintf(stderr, "FAIL: accepted bad flag 0x%x\n", bad_flags[i]);
				return 1;
			}
		}
		/* Unaligned phys */
		memset(&fe, 0, sizeof(fe));
		fe.fe_physical = 512; fe.fe_length = 4096; fe.fe_flags = FIEMAP_EXTENT_LAST;
		logical = 0; next = 0; last = 0;
		if (validate_extent_list(&fe, 1, 4096, 1048576, &logical, out, &next, &last) == 0) {
			fprintf(stderr, "FAIL: accepted unaligned phys\n"); return 1;
		}
		/* Unaligned len */
		memset(&fe, 0, sizeof(fe));
		fe.fe_physical = 4096; fe.fe_length = 512; fe.fe_flags = FIEMAP_EXTENT_LAST;
		logical = 0; next = 0; last = 0;
		if (validate_extent_list(&fe, 1, 4096, 1048576, &logical, out, &next, &last) == 0) {
			fprintf(stderr, "FAIL: accepted unaligned len\n"); return 1;
		}
		/* Gap / non-monotonic */
		memset(&fe, 0, sizeof(fe));
		fe.fe_logical = 4096; fe.fe_physical = 8192; fe.fe_length = 4096; fe.fe_flags = FIEMAP_EXTENT_LAST;
		logical = 0; next = 0; last = 0;
		if (validate_extent_list(&fe, 1, 8192, 1048576, &logical, out, &next, &last) == 0) {
			fprintf(stderr, "FAIL: accepted gap extent\n"); return 1;
		}
		/* Out of block device bounds */
		memset(&fe, 0, sizeof(fe));
		fe.fe_logical = 0; fe.fe_physical = 1048576 - 4096; fe.fe_length = 8192; fe.fe_flags = FIEMAP_EXTENT_LAST;
		logical = 0; next = 0; last = 0;
		if (validate_extent_list(&fe, 1, 8192, 1048576, &logical, out, &next, &last) == 0) {
			fprintf(stderr, "FAIL: accepted OOB extent\n"); return 1;
		}
		/* > 4096 non-adjacent extents */
		logical = 0; next = 0; last = 0;
		int overflow_rejected = 0;
		for (uint32_t i = 0; i < DSU_MAX_EXTENTS + 1u; i++) {
			memset(&fe, 0, sizeof(fe));
			fe.fe_logical = (uint64_t)i * 4096ULL;
			fe.fe_physical = (uint64_t)i * 8192ULL; /* non-adjacent */
			fe.fe_length = 4096ULL;
			fe.fe_flags = (i == DSU_MAX_EXTENTS) ? FIEMAP_EXTENT_LAST : 0;
			if (validate_extent_list(&fe, 1, (uint64_t)(DSU_MAX_EXTENTS + 1u) * 4096ULL,
			    1ULL << 30, &logical, out, &next, &last) != 0) {
				overflow_rejected = 1;
				break;
			}
		}
		if (!overflow_rejected) { fprintf(stderr, "FAIL: accepted >4096 extents\n"); return 1; }
		/* Coalescing adjacent extents */
		struct fiemap_extent pair[2];
		memset(pair, 0, sizeof(pair));
		pair[0].fe_logical = 0; pair[0].fe_physical = 8192; pair[0].fe_length = 4096;
		pair[1].fe_logical = 4096; pair[1].fe_physical = 12288; pair[1].fe_length = 4096; pair[1].fe_flags = FIEMAP_EXTENT_LAST;
		logical = 0; next = 0; last = 0;
		if (validate_extent_list(pair, 2, 8192, 1048576, &logical, out, &next, &last) != 0 ||
		    next != 1 || out[0].len_byte != 8192 || !last) {
			fprintf(stderr, "FAIL: coalescing adjacent extents\n"); return 1;
		}
		/* F2FS 2 MiB tail rounding on LAST extent (Matthew's exact 6967947264 B file size) */
		{
			uint64_t fsz = 6967947264ULL;
			uint64_t tail_log = fsz - 1212416ULL; /* 2 MiB aligned */
			struct fiemap_extent tail_pair[2];
			memset(tail_pair, 0, sizeof(tail_pair));
			tail_pair[0].fe_logical = 0;
			tail_pair[0].fe_physical = 4096ULL;
			tail_pair[0].fe_length = tail_log;
			tail_pair[1].fe_logical = tail_log;
			tail_pair[1].fe_physical = 16ULL * 1024ULL * 1024ULL * 1024ULL;
			tail_pair[1].fe_length = F2FS_SEG_BYTES; /* rounded up +884736 B past fsz */
			tail_pair[1].fe_flags = FIEMAP_EXTENT_MERGED | FIEMAP_EXTENT_LAST;
			logical = 0; next = 0; last = 0;
			if (validate_extent_list(tail_pair, 2, fsz, 240851595264ULL, &logical, out, &next, &last) != 0 ||
			    logical != fsz || next != 2 || out[1].len_byte != 1212416ULL || !last) {
				fprintf(stderr, "FAIL: F2FS 2 MiB tail rounding clip\n"); return 1;
			}
			/* Must reject non-LAST overrun */
			tail_pair[1].fe_flags = FIEMAP_EXTENT_MERGED;
			logical = 0; next = 0; last = 0;
			if (validate_extent_list(tail_pair, 2, fsz, 240851595264ULL, &logical, out, &next, &last) == 0) {
				fprintf(stderr, "FAIL: accepted non-LAST overrun\n"); return 1;
			}
			/* Must reject > 2 MiB overrun even with LAST */
			tail_pair[1].fe_length = F2FS_SEG_BYTES + 4096ULL + 1212416ULL;
			tail_pair[1].fe_flags = FIEMAP_EXTENT_LAST;
			logical = 0; next = 0; last = 0;
			if (validate_extent_list(tail_pair, 2, fsz, 240851595264ULL, &logical, out, &next, &last) == 0) {
				fprintf(stderr, "FAIL: accepted >2MiB overrun\n"); return 1;
			}
			/* Must reject extent starting at/past file size */
			memset(&fe, 0, sizeof(fe));
			fe.fe_logical = fsz; fe.fe_physical = 8192ULL; fe.fe_length = 4096ULL; fe.fe_flags = FIEMAP_EXTENT_LAST;
			logical = fsz; next = 0; last = 0;
			if (validate_extent_list(&fe, 1, fsz, 240851595264ULL, &logical, out, &next, &last) == 0) {
				fprintf(stderr, "FAIL: accepted extent starting at EOF\n"); return 1;
			}
		}
		printf("PASS: FIEMAP validator (9 dirty flags, alignment, gap, OOB, >4096 cap, coalesce, F2FS 2MiB tail clip)\n");

		/* 3. Dump both system-only and system+userdata lp_metadata images for dsu_parse() round-trip */
		const char *out_both = (argc >= 3) ? argv[2] : NULL;
		const char *out_sys  = (argc >= 4) ? argv[3] : NULL;
		struct dsu_ext_rec se[3] = {
			{ 6406144ULL * 512ULL, 12288ULL * 512ULL, 0ULL },
			{ 6447104ULL * 512ULL, 4096ULL * 512ULL,  12288ULL * 512ULL },
			{ 44761088ULL * 512ULL, 66872ULL * 512ULL, 16384ULL * 512ULL },
		};
		struct dsu_ext_rec ue[2] = {
			{ 5914624ULL * 512ULL, 12288ULL * 512ULL, 0ULL },
			{ 33632256ULL * 512ULL, 118784ULL * 512ULL, 12288ULL * 512ULL },
		};
		size_t mlen = 0;
		if (build_lp_metadata(g_meta_buf, sizeof(g_meta_buf), &mlen, 240851595264ULL, se, 3, ue, 2) != 0 ||
		    verify_lp_metadata_buf(g_meta_buf, mlen) != 0) {
			fprintf(stderr, "FAIL: build/verify system+userdata lp_metadata\n"); return 1;
		}
		if (out_both) {
			FILE *fp = fopen(out_both, "wb");
			if (!fp || fwrite(g_meta_buf, 1, mlen, fp) != mlen) return 1;
			fclose(fp);
		}
		if (build_lp_metadata(g_meta_buf, sizeof(g_meta_buf), &mlen, 240851595264ULL, se, 3, NULL, 0) != 0 ||
		    verify_lp_metadata_buf(g_meta_buf, mlen) != 0) {
			fprintf(stderr, "FAIL: build/verify system-only lp_metadata\n"); return 1;
		}
		if (out_sys) {
			FILE *fp = fopen(out_sys, "wb");
			if (!fp || fwrite(g_meta_buf, 1, mlen, fp) != mlen) return 1;
			fclose(fp);
		}
		printf("PASS: lp_metadata 10.0 build & self-verify (both + system-only)\n");
		return 0;
	}
	return direct_main(argc, argv);
}
#endif

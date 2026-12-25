/*
 * libhakios-fullfsync.dylib (2026-12-01): fcntl(F_FULLFSYNC / F_BARRIERFSYNC) that this port's APFS answers with ENOTTY
 * ("inappropriate ioctl for device": fs/apfs has no such ioctl) turned into a plain fsync(), which it does take.
 *
 * Go programs on Darwin flush files with fcntl(F_FULLFSYNC) and fall back to fsync() only on ENOTSUP, so on this port
 * every Go File.Sync() fails: ipatool's Apple ID sign-in stopped at "sync output: ... inappropriate ioctl for device"
 * while it unpacked its anisette frameworks, and unfairplay syncs the decrypted IPA the same way. installerd puts this
 * library into the two tools only (DYLD_INSERT_LIBRARIES in their environment). Plain arm64: the Go tools are arm64,
 * and an arm64 process does not load an arm64e library. (The real fix is F_FULLFSYNC in fs/apfs: todo.)
 */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <unistd.h>

static int
hakios_fcntl(int fd, int cmd, ...)
{
	va_list ap;
	va_start(ap, cmd);
	void *arg = va_arg(ap, void *);         /* (a variadic slot is 8 bytes: an int argument rides in it as well) */
	va_end(ap);

	int r = fcntl(fd, cmd, arg);            /* (inside the interposing library: the real fcntl) */
	if (r == -1 && (cmd == F_FULLFSYNC || cmd == F_BARRIERFSYNC) && (errno == ENOTTY || errno == ENOTSUP || errno == EINVAL)) {
		return fsync(fd);
	}
	return r;
}

__attribute__((used, section("__DATA,__interpose"))) static const struct {
	const void *replacement, *original;
} interposers[] = {
	{ (const void *)hakios_fcntl, (const void *)fcntl },
};

/*
 * installerd, built into the system (2026-11-24; was Enable Installer's helper on 16.5), /hakios/bin/installerd, 2.0 (2026-11-21).
 *
 *   installerd serve            the root daemon (launchd job com.ioshyper.installerd): socket SOCKET_PATH, SpringBoard
 *                               only; a request is one line "INSTALL /path/to/file.ipa", the answer the worker's lines
 *   installerd install FILE     the worker (run by the daemon, as root), lines on standard output:
 *                                 progress PERCENT TEXT / done BUNDLEID / error TEXT
 *
 * WITHOUT installd, as TrollStore installs: 1.5-1.8 handed the IPA to installd (LSApplicationWorkspace), whose signature
 * check crashes on this port -- SIGSEGV in Security under -[... performValidationWithError:] (InstalledContentLibrary's
 * verifier, set up with setAllowAdhocSigning:/setValidateResources:/setVerifyTrustCachePresence:), on an uninitialised
 * object, for a developer-signed and for an ad hoc-signed app alike. So the worker:
 *   1. reads the bundle id from Payload/NAME.app/Info.plist in the zip (its own reader),
 *   2. unpacks the IPA into a temporary folder (its own unzip since 11-26: iOS 27's /var/jb has no unzip/ldid/uicache),
 *   3. only if /var/jb/usr/bin/ldid is there: takes the provisioning profiles out and signs every Mach-O again ad hoc
 *      (deepest first, each keeping its entitlements); else the app keeps its own signatures (the kernel takes any),
 *   4. puts the .app into an app bundle container, /var/containers/Bundle/Application/UUID (the same one again when the
 *      app is already installed: an update),
 *   5. registers it as uicache -p / TrollStore do, built in since 11-26 (register_app: LaunchServices + the data, plug-in
 *      and group containers through MobileContainerManager),
 *   6. writes the bundle id into /var/mobile/Library/Preferences/com.ioshyper.installer.plist (Apps), which tells persist
 *      (jb-persist.sh) to keep that bundle on the computer and register it again after a reboot (/var is in memory).
 */
#include <fts.h>
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <signal.h>
/* (libproc.h is not in the iOS SDK; libSystem has both) */
extern int proc_listallpids(void *buffer, int buffersize);
extern int proc_name(int pid, void *buffer, uint32_t buffersize);
#include <objc/message.h>
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/event.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <zlib.h>
#include "zipread.h"

extern char **environ;
int proc_pidpath(int pid, void *buffer, uint32_t buffersize);
#ifndef LOCAL_PEERPID
#define LOCAL_PEERPID 0x002
#endif

#define SOCKET_PATH "/var/run/com.ioshyper.installerd.sock"
#define SELF "/hakios/bin/installerd"
#define LIST @"/var/mobile/Library/Preferences/com.ioshyper.installer.plist"
#define APPS @"/var/containers/Bundle/Application"

static void say(const char *fmt, ...)
{
	char buf[800];
	va_list ap;
	va_start(ap, fmt);
	int n = snprintf(buf, sizeof buf, "installerd: ");
	n += vsnprintf(buf + n, sizeof buf - n - 2, fmt, ap);
	va_end(ap);
	if (n > (int)sizeof buf - 2) n = sizeof buf - 2;
	buf[n++] = '\n';
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) { write(fd, buf, n); close(fd); }
}

/* progress lines; a GET (download + decrypt + install) maps install()'s own 0-100 into its last part */
static int g_prog_base = 0, g_prog_span = 100;
static void prog(int pct, const char *text)
{
	printf("progress %d %s\n", g_prog_base + pct * g_prog_span / 100, text);
}

/* the IPA's Info.plist: ipa_info() of zipread.h (shared with the SpringBoard part) */

/* ---- helpers ---- */

/* run a program, wait; its standard output to `out` (a file) or to ours on standard error */
static int run(NSArray *args, NSString *out)
{
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	if (out) posix_spawn_file_actions_addopen(&fa, 1, out.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	else posix_spawn_file_actions_adddup2(&fa, 2, 1);
	char *argv[args.count + 1];
	for (NSUInteger i = 0; i < args.count; i++) argv[i] = (char *)[args[i] fileSystemRepresentation];
	argv[args.count] = NULL;
	pid_t pid;
	int r = posix_spawn(&pid, argv[0], &fa, NULL, argv, environ);
	posix_spawn_file_actions_destroy(&fa);
	if (r != 0) {
		fprintf(stderr, "installerd: cannot start %s: %s\n", argv[0], strerror(r));
		return -1;
	}
	int st = 0;
	waitpid(pid, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}

static BOOL is_macho(NSString *path)
{
	int fd = open(path.fileSystemRepresentation, O_RDONLY);
	if (fd < 0) return NO;
	uint32_t m = 0;
	ssize_t n = read(fd, &m, 4);
	close(fd);
	return n == 4 && (m == 0xfeedfacf || m == 0xcffaedfe || m == 0xcafebabe || m == 0xbebafeca);
}

/* ---- built in (2026-11-26, iOS 27): no unzip, ldid or uicache in 27's /var/jb ("Could not unpack the IPA (unzip -1)":
   posix_spawn of /var/jb/usr/bin/unzip, ENOENT) ---- */

/* a zip entry's name that stays inside the folder it is unpacked into */
static BOOL safe_name(NSString *n)
{
	if (n.length == 0 || [n hasPrefix:@"/"]) return NO;
	for (NSString *c in [n componentsSeparatedByString:@"/"]) {
		if ([c isEqualToString:@".."]) return NO;
	}
	return YES;
}

static int write_all(int fd, const uint8_t *p, size_t n)
{
	while (n > 0) {
		ssize_t w = write(fd, p, n > (1u << 30) ? (1u << 30) : n);
		if (w <= 0) return -1;
		p += w;
		n -= (size_t)w;
	}
	return 0;
}

/* one entry's data (stored or deflated) to fd, streamed: 0 or -1 */
static int unpack_data(const uint8_t *in, uint64_t csize, uint64_t usize, uint16_t method, int fd)
{
	if (method == 0) {
		return csize == usize ? write_all(fd, in, (size_t)csize) : -1;
	}
	if (method != 8) return -1;
	static uint8_t out[1 << 18];
	z_stream s;
	memset(&s, 0, sizeof s);
	if (inflateInit2(&s, -15) != Z_OK) return -1;
	uint64_t left = csize;
	int r = Z_OK;
	while (r != Z_STREAM_END) {
		if (s.avail_in == 0 && left > 0) {
			uInt chunk = left > (1u << 30) ? (1u << 30) : (uInt)left;
			s.next_in = (Bytef *)in;
			s.avail_in = chunk;
			in += chunk;
			left -= chunk;
		}
		s.next_out = out;
		s.avail_out = sizeof out;
		r = inflate(&s, Z_NO_FLUSH);
		if (r != Z_OK && r != Z_STREAM_END) {
			fprintf(stderr, "installerd: unpack_data: inflate rc=%d msg=%s in_left=%llu out=%llu/%llu\n",
			    r, s.msg ? s.msg : "(none)", (unsigned long long)(left + s.avail_in),
			    (unsigned long long)s.total_out, (unsigned long long)usize);
			break;
		}
		if (write_all(fd, out, sizeof out - s.avail_out) != 0) {
			int saved_errno = errno;
			fprintf(stderr, "installerd: unpack_data: write failed errno=%d (%s) out=%llu/%llu\n",
			    saved_errno, strerror(saved_errno), (unsigned long long)s.total_out, (unsigned long long)usize);
			r = Z_ERRNO;
			break;
		}
		if (r == Z_OK && s.avail_in == 0 && left == 0 && s.avail_out != 0) {
			fprintf(stderr, "installerd: unpack_data: truncated deflate stream out=%llu/%llu\n",
			    (unsigned long long)s.total_out, (unsigned long long)usize);
			r = Z_DATA_ERROR;
			break;
		}
	}
	uint64_t total = s.total_out;
	inflateEnd(&s);
	if (r == Z_STREAM_END && total != usize) {
		fprintf(stderr, "installerd: unpack_data: size mismatch got=%llu expected=%llu\n",
		    (unsigned long long)total, (unsigned long long)usize);
	}
	return r == Z_STREAM_END && total == usize ? 0 : -1;
}

/* the whole IPA into `dest` (central directory, ZIP64; stored or deflated; Unix modes; symbolic links made last, relative
   ones only, so no later entry is written through one): the number of files, or -1 with the reason on standard error */
static long zip_extract(NSString *path, NSString *dest)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	int fd = open(path.fileSystemRepresentation, O_RDONLY);
	if (fd < 0) { fprintf(stderr, "installerd: unpack: cannot open the IPA: %s\n", strerror(errno)); return -1; }
	struct stat st;
	if (fstat(fd, &st) != 0 || st.st_size < 22) { close(fd); fprintf(stderr, "installerd: unpack: not a zip\n"); return -1; }
	size_t size = (size_t)st.st_size;
	const uint8_t *z = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (z == MAP_FAILED) { fprintf(stderr, "installerd: unpack: mmap: %s\n", strerror(errno)); return -1; }
	long eocd = -1;
	for (long i = (long)size - 22; i >= 0 && i >= (long)size - 22 - 65535; i--) {
		if (zr_le32(z + i) == 0x06054b50) { eocd = i; break; }
	}
	long files = 0;
	uint64_t since_commit = 0;
	const char *why = NULL;
	NSMutableArray *links = [NSMutableArray array];
	if (eocd < 0) why = "no zip directory";
	uint64_t count = 0, cd = 0;
	if (why == NULL) {
		count = zr_le16(z + eocd + 10);
		cd = zr_le32(z + eocd + 16);
		if ((cd == 0xffffffff || count == 0xffff) && eocd >= 20 && zr_le32(z + eocd - 20) == 0x07064b50) {
			uint64_t z64 = zr_le64(z + eocd - 20 + 8);
			if (z64 + 56 <= size && zr_le32(z + z64) == 0x06064b50) {
				count = zr_le64(z + z64 + 32);
				cd = zr_le64(z + z64 + 48);
			}
		}
	}
	uint64_t p = cd;
	for (uint64_t n = 0; why == NULL && n < count; n++) {
		if (p + 46 > size || zr_le32(z + p) != 0x02014b50) { why = "broken zip directory"; break; }
		uint16_t made = zr_le16(z + p + 4), flags = zr_le16(z + p + 8), method = zr_le16(z + p + 10);
		uint16_t nlen = zr_le16(z + p + 28), xlen = zr_le16(z + p + 30), clen = zr_le16(z + p + 32);
		uint64_t csize = zr_le32(z + p + 20), usize = zr_le32(z + p + 24), local = zr_le32(z + p + 42);
		uint32_t ext = zr_le32(z + p + 38);
		if (p + 46 + nlen + xlen > size) { why = "broken zip directory"; break; }
		for (uint64_t x = p + 46 + nlen; x + 4 <= p + 46 + nlen + xlen;) {
			uint16_t id = zr_le16(z + x), len = zr_le16(z + x + 2);
			if (id == 0x0001) {
				uint64_t q = x + 4;
				if (usize == 0xffffffff) { usize = zr_le64(z + q); q += 8; }
				if (csize == 0xffffffff) { csize = zr_le64(z + q); q += 8; }
				if (local == 0xffffffff) { local = zr_le64(z + q); }
			}
			x += 4 + len;
		}
		NSString *name = [[NSString alloc] initWithBytes:z + p + 46 length:nlen encoding:NSUTF8StringEncoding];
		p += 46 + nlen + xlen + clen;
		if (name == nil || !safe_name(name)) { why = "an entry with a name outside the IPA"; break; }
		if (flags & 1) { why = "encrypted entries"; break; }
		mode_t mode = (made >> 8) == 3 ? (mode_t)(ext >> 16) : 0;
		NSString *out = [dest stringByAppendingPathComponent:name];
		if ([name hasSuffix:@"/"] || S_ISDIR(mode)) {
			[fm createDirectoryAtPath:out withIntermediateDirectories:YES attributes:nil error:nil];
			continue;
		}
		if (local + 30 > size) { why = "broken entry"; break; }
		uint64_t data = local + 30 + zr_le16(z + local + 26) + zr_le16(z + local + 28);
		if (data > size || csize > size - data) { why = "an entry past the end of the IPA"; break; }
		[fm createDirectoryAtPath:out.stringByDeletingLastPathComponent withIntermediateDirectories:YES attributes:nil error:nil];
		if (S_ISLNK(mode)) {
			if (usize == 0 || usize > 1024) { why = "a strange symbolic link"; break; }
			char tmpl[] = "/var/tmp/installerd-link-XXXXXX";
			int t = mkstemp(tmpl);
			if (t < 0 || unpack_data(z + data, csize, usize, method, t) != 0) { if (t >= 0) { close(t); unlink(tmpl); } why = "a symbolic link that does not unpack"; break; }
			char target[1025] = { 0 };
			pread(t, target, (size_t)usize, 0);
			close(t);
			unlink(tmpl);
			NSString *to = [NSString stringWithUTF8String:target];
			if (to == nil || !safe_name(to)) { why = "a symbolic link that points out of the app"; break; }
			[links addObject:@[ out, to ]];
			continue;
		}
		int o = open(out.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
		if (o < 0) { fprintf(stderr, "installerd: unpack: %s: %s\n", name.UTF8String, strerror(errno)); why = "a file that cannot be written"; break; }
		int r = unpack_data(z + data, csize, usize, method, o);
		/* (12-09) as installd: readable by the app (mobile) whatever the IPA says -- AC Mirage's ShaderData.bin came out
		   unreadable (EACCES) with the IPA's own mode, and the game crashed on the empty read */
		mode_t perm = (mode & 0111) ? 0755 : 0644;
		fchmod(o, perm);
		close(o);
		if (r != 0) { fprintf(stderr, "installerd: unpack: %s (method %u) does not unpack\n", name.UTF8String, method); why = "an entry that does not unpack"; break; }
		if ((perm & 0111) == 0 && is_macho(out)) chmod(out.fileSystemRepresentation, 0755);
		files++;
		/* (11-26) /private/var is ramfs on flash: what is written stays in memory until a commit (every 30 s, or at 256 MB
		   of dirty pages). Spotify/X/Stremio unpacked in one go ran the phone out of pages -- jetsam VMPAGESHORTAGE took
		   backboardd, a respring. A commit every 64 MB unpacked (kern.ramfs_flash_commit; nothing on another file system) */
		since_commit += usize;
		if (since_commit >= (64u << 20)) {
			int one = 1;
			sysctlbyname("kern.ramfs_flash_commit", NULL, NULL, &one, sizeof(one));
			since_commit = 0;
		}
	}
	for (NSArray *l in links) {
		if (why == NULL && symlink([l[1] fileSystemRepresentation], [l[0] fileSystemRepresentation]) != 0) why = "a symbolic link that cannot be made";
	}
	munmap((void *)z, size);
	if (why != NULL) {
		fprintf(stderr, "installerd: unpack: %s\n", why);
		return -1;
	}
	return files;
}

/* the entitlements in a Mach-O's code signature (arm64 slice of a fat one), or nil */
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static NSDictionary *entitlements_of(NSString *path)
{
	NSData *d = [NSData dataWithContentsOfFile:path options:NSDataReadingMappedIfSafe error:nil];
	const uint8_t *b = d.bytes;
	size_t n = d.length;
	if (n < 32) return nil;
	uint64_t off = 0;
	if (be32(b) == 0xcafebabe) {
		uint32_t nfat = be32(b + 4);
		off = UINT64_MAX;
		for (uint32_t i = 0; i < nfat && 8 + (uint64_t)i * 20 + 20 <= n; i++) {
			const uint8_t *a = b + 8 + i * 20;
			if (be32(a) == 0x0100000c) { off = be32(a + 8); break; }       /* CPU_TYPE_ARM64 */
		}
		if (off == UINT64_MAX || off + 32 > n) return nil;
	}
	const uint8_t *m = b + off;
	if (zr_le32(m) != 0xfeedfacf) return nil;
	uint32_t ncmds = zr_le32(m + 16);
	uint64_t lc = off + 32;
	for (uint32_t i = 0; i < ncmds && lc + 8 <= n; i++) {
		uint32_t cmd = zr_le32(b + lc), cmdsize = zr_le32(b + lc + 4);
		if (cmdsize < 8) return nil;
		if (cmd == 0x1d && lc + 16 <= n) {                                 /* LC_CODE_SIGNATURE */
			uint64_t sig = off + zr_le32(b + lc + 8), sigsize = zr_le32(b + lc + 12);
			if (sig + 12 > n || sig + sigsize > n || be32(b + sig) != 0xfade0cc0) return nil;
			uint32_t blobs = be32(b + sig + 8);
			for (uint32_t k = 0; k < blobs && sig + 12 + (uint64_t)k * 8 + 8 <= n; k++) {
				uint32_t type = be32(b + sig + 12 + k * 8), at = be32(b + sig + 12 + k * 8 + 4);
				if (type != 5 || sig + at + 8 > n) continue;                /* CSSLOT_ENTITLEMENTS */
				const uint8_t *e = b + sig + at;
				uint32_t len = be32(e + 4);
				if (be32(e) != 0xfade7171 || len < 8 || sig + at + len > n) return nil;
				id plist = [NSPropertyListSerialization propertyListWithData:[NSData dataWithBytes:e + 8 length:len - 8]
				    options:0 format:NULL error:nil];
				return [plist isKindOfClass:[NSDictionary class]] ? plist : nil;
			}
			return nil;
		}
		lc += cmdsize;
	}
	return nil;
}

/* ---- registration with LaunchServices, as uicache -p / TrollStore do (data, plug-in and group containers through
   MobileContainerManager; LSApplicationWorkspace registerApplicationDictionary:, entitlement
   com.apple.lsapplicationworkspace.rebuildappdatabases) ---- */
@interface NSObject (HakiosInstall)
+ (id)defaultWorkspace;
- (BOOL)registerApplicationDictionary:(NSDictionary *)dict;
+ (id)containerWithIdentifier:(NSString *)identifier createIfNecessary:(BOOL)create existed:(BOOL *)existed error:(NSError **)error;
- (NSURL *)url;
@end

static NSString *container_path(NSString *cls, NSString *identifier)
{
	Class c = NSClassFromString(cls);
	if (c == Nil || identifier.length == 0) return nil;
	NSError *e = nil;
	BOOL existed = NO;
	id container = [c containerWithIdentifier:identifier createIfNecessary:YES existed:&existed error:&e];
	if (container == nil) {
		fprintf(stderr, "installerd: %s %s: %s\n", cls.UTF8String, identifier.UTF8String, e.description.UTF8String);
		return nil;
	}
	return [container url].path;
}

static BOOL is_containerized(NSDictionary *ent)
{
	if ([ent[@"com.apple.private.security.no-container"] boolValue]) return NO;
	if ([ent[@"com.apple.private.security.no-sandbox"] boolValue]) return NO;
	id required = ent[@"com.apple.private.security.container-required"];
	if ([required isKindOfClass:[NSNumber class]] && ![required boolValue]) return NO;
	return YES;
}

/* the keys TrollStore gives LaunchServices for a bundle: app or plug-in */
static NSMutableDictionary *bundle_record(NSString *path, NSString *type, NSString *containerClass)
{
	NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[path stringByAppendingPathComponent:@"Info.plist"]];
	NSString *bid = info[@"CFBundleIdentifier"], *exe = info[@"CFBundleExecutable"];
	if (![bid isKindOfClass:[NSString class]]) return nil;
	NSDictionary *ent = [exe isKindOfClass:[NSString class]] ? entitlements_of([path stringByAppendingPathComponent:exe]) : nil;
	if (ent == nil) ent = @{};
	BOOL contained = is_containerized(ent);
	NSMutableDictionary *d = [NSMutableDictionary dictionary];
	d[@"ApplicationType"] = type;
	d[@"CFBundleIdentifier"] = bid;
	d[@"CodeInfoIdentifier"] = bid;
	d[@"CompatibilityState"] = @0;
	d[@"Entitlements"] = ent;
	d[@"IsContainerized"] = @(contained);
	d[@"Path"] = path;
	d[@"SignerOrganization"] = @"Apple Inc.";
	d[@"SignatureVersion"] = @132352;
	d[@"SignerIdentity"] = @"Apple iPhone OS Application Signing";
	d[@"IsAdHocSigned"] = @YES;
	d[@"LSInstallType"] = @1;
	d[@"HasMIDBasedSINF"] = @0;
	d[@"MissingSINF"] = @0;
	d[@"FamilyID"] = @0;
	d[@"IsOnDemandInstallCapable"] = @0;
	NSString *container = container_path(containerClass, bid);
	if (container != nil) {
		d[@"Container"] = container;
		if (contained) {
			d[@"EnvironmentVariables"] = @{ @"CFFIXED_USER_HOME": container, @"HOME": container,
			    @"TMPDIR": [container stringByAppendingPathComponent:@"tmp"] };
		}
	}
	NSArray *groups = ent[@"com.apple.security.application-groups"];
	if ([groups isKindOfClass:[NSArray class]] && groups.count > 0) {
		NSMutableDictionary *gc = [NSMutableDictionary dictionary];
		for (NSString *g in groups) {
			NSString *gp = [g isKindOfClass:[NSString class]] ? container_path(@"MCMSharedDataContainer", g) : nil;
			if (gp != nil) gc[g] = gp;
		}
		d[@"GroupContainers"] = gc;
	}
	return d;
}

static int register_app_once(NSString *app, NSString *bid);

/*
 * 0 registered, else 1 with the reason on standard error. (2026-12-07) Refused, an app with ExtensionKit extensions
 * (Extensions/) is registered again without them -- the folder renamed Extensions.hakios-off -- after lsd has had a few
 * seconds to start again (it may have stopped itself on them): Fortnite's BackgroundInstaller.appex.
 */
static int register_app(NSString *app, NSString *bid)
{
	/*
	 * (16:20) not tried with them first: lsd stopped itself on Fortnite's in the middle of a registration, and its
	 * database's rebuild at the next boots hung on the same bundle -- the Apple logo for good, until the app was moved out
	 */
	NSFileManager *fm = [NSFileManager defaultManager];
	NSString *ext = [app stringByAppendingPathComponent:@"Extensions"];
	BOOL dir = NO;
	if ([fm fileExistsAtPath:ext isDirectory:&dir] && dir) {
		NSString *off = [app stringByAppendingPathComponent:@"Extensions.hakios-off"];
		[fm removeItemAtPath:off error:nil];
		NSError *err = nil;
		if (![fm moveItemAtPath:ext toPath:off error:&err]) {
			fprintf(stderr, "installerd: Extensions not moved aside: %s\n", err.localizedDescription.UTF8String);
			return 1;
		}
		fprintf(stderr, "installerd: %s: its ExtensionKit extensions (Extensions/) left out of the registration (Extensions.hakios-off)\n",
		    bid.UTF8String);
	}
	return register_app_once(app, bid);
}

static int register_app_once(NSString *app, NSString *bid)
{
	dlopen("/System/Library/PrivateFrameworks/MobileContainerManager.framework/MobileContainerManager", RTLD_NOW);
	dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_NOW);
	/* ("User": what installd registers an app in /var/containers/Bundle as -- Xcode's too; TrollStore's "System" was for
	   the old call) */
	NSMutableDictionary *d = bundle_record(app, @"User", @"MCMAppDataContainer");
	if (d == nil) { fprintf(stderr, "installerd: register: no bundle id in the app's Info.plist\n"); return 1; }
	d[@"IsDeletable"] = @YES;
	d[@"BundleContainer"] = app.stringByDeletingLastPathComponent;
	NSMutableDictionary *plugins = [NSMutableDictionary dictionary];
	/*
	 * (2026-12-07, Fortnite) and the ExtensionKit ones in Extensions/ (its BackgroundInstaller.appex): with only PlugIns/
	 * described, lsd met a bundle it had no record for and stopped itself (CFAutorelease of NULL, signal 5) -- every time
	 */
	for (NSString *sub in @[ @"PlugIns" ]) {
		NSString *pdir = [app stringByAppendingPathComponent:sub];
		for (NSString *n in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:pdir error:nil]) {
			if (![n hasSuffix:@".appex"]) continue;
			NSMutableDictionary *pd = bundle_record([pdir stringByAppendingPathComponent:n], @"PluginKitPlugin", @"MCMPluginKitPluginDataContainer");
			if (pd == nil) continue;
			pd[@"PluginOwnerBundleID"] = bid;
			plugins[pd[@"CFBundleIdentifier"]] = pd;
		}
	}
	if (plugins.count > 0) d[@"_LSBundlePlugins"] = plugins;
	Class ws = NSClassFromString(@"LSApplicationWorkspace");
	id w = ws != Nil ? [ws defaultWorkspace] : nil;
	const char *container = d[@"Container"] != nil ? "made" : "NONE";
	/*
	 * (11-26) iOS 27: -[LSApplicationWorkspace registerApplicationDictionary:withObserverNotification:] (what
	 * registerApplicationDictionary:, uicache and TrollStore call) only logs and returns NO (24A437 0x186e6c7dc). Its
	 * successors take the same legacy dictionaries as an array, one per bundle -- the app's and each extension's
	 * (-[LSInstallInfo initWithLegacyDictionaries:personasWithAttributes:]: CFBundleIdentifier, ApplicationType ->
	 * ICLAppRecord / ICLAppExtensionRecord / ...) -- and say why when they refuse: first installd's own call for an app in
	 * a bundle container (registerContainerizedApplicationWithInfoDictionaries:...), then the rebuild one.
	 */
	[d removeObjectForKey:@"_LSBundlePlugins"];
	NSMutableArray *records = [NSMutableArray arrayWithObject:d];
	[records addObjectsFromArray:plugins.allValues];
	SEL contained = NSSelectorFromString(@"registerContainerizedApplicationWithInfoDictionaries:operationUUID:requestContext:saveObserver:registrationError:");
	SEL rebuild = NSSelectorFromString(@"registerApplicationForRebuildWithInfoDictionaries:requestContext:registrationError:");
	NSError *e1 = nil, *e2 = nil;
	/* (the answer taken as a word: 27's calls do not return a clean BOOL -- the first install (11-26 19:5x) was registered
	   and yet went on to the rebuild call, the compiler testing bit 0 of a value that was not 0/1) */
	if (w != nil && [w respondsToSelector:contained]) {
		uintptr_t (*f)(id, SEL, id, id, id, id, NSError **) = (uintptr_t (*)(id, SEL, id, id, id, id, NSError **))objc_msgSend;
		if (f(w, contained, records, [NSUUID UUID], nil, nil, &e1) != 0 && e1 == nil) {
			fprintf(stderr, "installerd: registered with LaunchServices (as installd does; %lu plug-in(s), data container %s)\n",
			    (unsigned long)plugins.count, container);
			return 0;
		}
		fprintf(stderr, "installerd: register (containerized): %s\n", e1 != nil ? e1.description.UTF8String : "NO, no error");
	}
	if (w != nil && [w respondsToSelector:rebuild]) {
		uintptr_t (*f)(id, SEL, id, id, NSError **) = (uintptr_t (*)(id, SEL, id, id, NSError **))objc_msgSend;
		if (f(w, rebuild, records, nil, &e2) != 0 && e2 == nil) {
			fprintf(stderr, "installerd: registered with LaunchServices (rebuild call; %lu plug-in(s), data container %s)\n",
			    (unsigned long)plugins.count, container);
			return 0;
		}
		fprintf(stderr, "installerd: register (rebuild): %s\n", e2 != nil ? e2.description.UTF8String : "NO, no error");
	}
	if (w == nil) fprintf(stderr, "installerd: register: no LSApplicationWorkspace\n");
	fprintf(stderr, "installerd: register: LaunchServices said no (%lu plug-in(s), data container %s)\n",
	    (unsigned long)plugins.count, container);
	return 1;
}

/*
 * Register a standalone system/jailbreak app bundle (e.g. /Applications/Sileo.app or
 * /jb/Applications/Sileo.app) with iOS 27 LaunchServices. Legacy uicache calls
 * -[LSApplicationWorkspace registerApplicationDictionary:withObserverNotification:] which
 * unconditionally logs and returns NO on iOS 27; using iOS 27's rebuild/containerized
 * registration APIs makes Sileo appear on SpringBoard's Home Screen.
 */
static NSString *resolve_real_app_path(NSString *app)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	NSString *infoPath = [app stringByAppendingPathComponent:@"Info.plist"];
	NSDictionary *attrs = [fm attributesOfItemAtPath:infoPath error:nil];
	if (attrs != nil && [attrs[NSFileType] isEqualToString:NSFileTypeSymbolicLink]) {
		NSString *realInfo = [infoPath stringByResolvingSymlinksInPath];
		if (realInfo.length > 0) {
			return [realInfo stringByDeletingLastPathComponent];
		}
	}
	NSString *resolved = [app stringByResolvingSymlinksInPath];
	return resolved.length > 0 ? resolved : app;
}

static int register_system_app(NSString *app, BOOL force)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	app = resolve_real_app_path(app);
	BOOL isDir = NO;
	if (![fm fileExistsAtPath:app isDirectory:&isDir] || !isDir) {
		say("register-app: %s not found", app.UTF8String);
		return 1;
	}
	NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[app stringByAppendingPathComponent:@"Info.plist"]];
	NSString *bid = info[@"CFBundleIdentifier"];
	if (![bid isKindOfClass:[NSString class]] || bid.length == 0) {
		say("register-app: %s has no CFBundleIdentifier", app.UTF8String);
		return 1;
	}
	dlopen("/System/Library/PrivateFrameworks/MobileContainerManager.framework/MobileContainerManager", RTLD_NOW);
	dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_NOW);
	if (!force) {
		Class proxyCls = NSClassFromString(@"LSApplicationProxy");
		if (proxyCls != Nil) {
			id proxy = ((id (*)(id, SEL, id))objc_msgSend)((id)proxyCls,
			    sel_registerName("applicationProxyForIdentifier:"), bid);
			if (proxy != nil && [proxy respondsToSelector:sel_registerName("isInstalled")] &&
			    ((BOOL (*)(id, SEL))objc_msgSend)(proxy, sel_registerName("isInstalled"))) {
				NSURL *u = [proxy respondsToSelector:sel_registerName("bundleURL")]
				    ? ((NSURL *(*)(id, SEL))objc_msgSend)(proxy, sel_registerName("bundleURL")) : nil;
				NSString *atype = [proxy respondsToSelector:sel_registerName("applicationType")]
				    ? ((NSString *(*)(id, SEL))objc_msgSend)(proxy, sel_registerName("applicationType")) : nil;
				if (u != nil && [fm fileExistsAtPath:u.path] &&
				    [atype isKindOfClass:[NSString class]] && [atype isEqualToString:@"User"]) {
					say("register-app: %s already registered (User) at %s", bid.UTF8String, u.path.UTF8String);
					return 0;
				}
				say("register-app: %s had applicationType=%s; re-registering as User for SpringBoard visibility",
				    bid.UTF8String, atype != nil ? atype.UTF8String : "(nil)");
			}
		}
	}
	/*
	 * On iOS 27, com.apple.lsd.rebuild is unavailable (NSCocoaErrorDomain 4097), so registration
	 * goes through registerContainerizedApplicationWithInfoDictionaries:. That API requires
	 * ApplicationType="User" and BundleContainer so SpringBoard's SBIconModel and App Library
	 * surface the icon (registering ApplicationType="System" without BundleContainer records it
	 * in lsd silently without creating a Home Screen or App Library icon).
	 */
	NSMutableDictionary *d = bundle_record(app, @"User", @"MCMAppDataContainer");
	if (d == nil) {
		say("register-app: could not build bundle_record for %s", app.UTF8String);
		return 1;
	}
	d[@"IsDeletable"] = @NO;
	d[@"BundleContainer"] = app.stringByDeletingLastPathComponent;
	[d removeObjectForKey:@"_LSBundlePlugins"];
	NSArray *records = @[ d ];
	Class ws = NSClassFromString(@"LSApplicationWorkspace");
	id w = ws != Nil ? [ws defaultWorkspace] : nil;
	SEL contained = NSSelectorFromString(@"registerContainerizedApplicationWithInfoDictionaries:operationUUID:requestContext:saveObserver:registrationError:");
	SEL rebuild = NSSelectorFromString(@"registerApplicationForRebuildWithInfoDictionaries:requestContext:registrationError:");
	NSError *e1 = nil, *e2 = nil;
	if (w != nil && [w respondsToSelector:contained]) {
		uintptr_t (*f)(id, SEL, id, id, id, id, NSError **) = (uintptr_t (*)(id, SEL, id, id, id, id, NSError **))objc_msgSend;
		if (f(w, contained, records, [NSUUID UUID], nil, nil, &e1) != 0 && e1 == nil) {
			say("register-app: %s registered (User) from %s (containerized call)", bid.UTF8String, app.UTF8String);
			return 0;
		}
		say("register-app: %s containerized failed: %s", bid.UTF8String, e1 != nil ? e1.description.UTF8String : "NO");
	}
	if (w != nil && [w respondsToSelector:rebuild]) {
		uintptr_t (*f)(id, SEL, id, id, NSError **) = (uintptr_t (*)(id, SEL, id, id, NSError **))objc_msgSend;
		if (f(w, rebuild, records, nil, &e2) != 0 && e2 == nil) {
			say("register-app: %s registered (User) from %s (rebuild call)", bid.UTF8String, app.UTF8String);
			return 0;
		}
		say("register-app: %s rebuild failed: %s", bid.UTF8String, e2 != nil ? e2.description.UTF8String : "NO");
	}
	return 1;
}

static void register_jb_apps_boot(void)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	NSMutableArray<NSString *> *pending = [NSMutableArray array];
	NSMutableSet<NSString *> *seenBids = [NSMutableSet set];

	void (^addCandidate)(NSString *) = ^(NSString *rawPath) {
		NSString *path = resolve_real_app_path(rawPath);
		BOOL isDir = NO;
		NSString *plistPath = [path stringByAppendingPathComponent:@"Info.plist"];
		if (![fm fileExistsAtPath:path isDirectory:&isDir] || !isDir || ![fm fileExistsAtPath:plistPath]) {
			return;
		}
		NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:plistPath];
		NSString *bid = info[@"CFBundleIdentifier"];
		if (![bid isKindOfClass:[NSString class]] || bid.length == 0) {
			return;
		}
		if ([seenBids containsObject:bid]) {
			return;
		}
		[seenBids addObject:bid];
		[pending addObject:path];
	};

	/* Prefer preinstalled Sileo in /Applications, then scan all Sileo/dpkg-installed apps in /var/jb/Applications and /jb/Applications. */
	addCandidate(@"/Applications/Sileo.app");
	for (NSString *dir in @[ @"/var/jb/Applications", @"/jb/Applications" ]) {
		NSArray<NSString *> *entries = [fm contentsOfDirectoryAtPath:dir error:nil];
		for (NSString *name in entries) {
			if (![name hasSuffix:@".app"]) {
				continue;
			}
			addCandidate([dir stringByAppendingPathComponent:name]);
		}
	}

	if (pending.count == 0) {
		say("register-app: no jailbreak apps found in /Applications/Sileo.app, /var/jb/Applications, or /jb/Applications");
		return;
	}
	say("register-app: boot scan found %lu jailbreak app(s)", (unsigned long)pending.count);
	for (int attempt = 1; attempt <= 6 && pending.count > 0; attempt++) {
		NSMutableArray<NSString *> *remaining = [NSMutableArray array];
		for (NSString *path in pending) {
			if (register_system_app(path, NO) != 0) {
				[remaining addObject:path];
			}
		}
		pending = remaining;
		if (pending.count > 0 && attempt < 6) {
			sleep(10);
		}
	}
	for (NSString *path in pending) {
		say("register-app: gave up registering %s after 6 attempts", path.UTF8String);
	}
}

/*
 * Watch /var/jb/Applications and /jb/Applications for newly installed or updated Sileo/dpkg
 * .app bundles and register them with iOS 27 LaunchServices immediately so they appear in
 * SpringBoard / App Library without requiring a reboot (legacy uicache fails on iOS 27).
 */
static BOOL jb_app_bundle_ready(NSString *path, double *mtimeOut)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	BOOL isDir = NO;
	NSString *plistPath = [path stringByAppendingPathComponent:@"Info.plist"];
	if (![fm fileExistsAtPath:path isDirectory:&isDir] || !isDir || ![fm fileExistsAtPath:plistPath]) {
		return NO;
	}
	NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:plistPath];
	NSString *bid = info[@"CFBundleIdentifier"];
	if (![bid isKindOfClass:[NSString class]] || bid.length == 0) {
		return NO;
	}
	NSString *execName = info[@"CFBundleExecutable"];
	if ([execName isKindOfClass:[NSString class]] && execName.length > 0) {
		NSString *execPath = [path stringByAppendingPathComponent:execName];
		if (![fm fileExistsAtPath:execPath]) {
			return NO;
		}
	}
	if (mtimeOut != NULL) {
		struct stat st;
		if (stat(plistPath.UTF8String, &st) == 0) {
			*mtimeOut = (double)st.st_mtimespec.tv_sec + (double)st.st_mtimespec.tv_nsec * 1e-9;
		} else {
			*mtimeOut = 0.0;
		}
	}
	return YES;
}

static void watch_jb_apps(void)
{
	NSArray<NSString *> *dirs = @[ @"/var/jb/Applications", @"/jb/Applications" ];
	NSMutableDictionary<NSString *, NSNumber *> *registeredMtime = [NSMutableDictionary dictionary];
	NSMutableDictionary<NSString *, NSNumber *> *failCount = [NSMutableDictionary dictionary];

	/* Seed with bundles already present after register_jb_apps_boot(). */
	{
		NSFileManager *fm = [NSFileManager defaultManager];
		for (NSString *dir in dirs) {
			for (NSString *name in [fm contentsOfDirectoryAtPath:dir error:nil]) {
				if (![name hasSuffix:@".app"]) continue;
				NSString *path = resolve_real_app_path([dir stringByAppendingPathComponent:name]);
				double mt = 0.0;
				if (jb_app_bundle_ready(path, &mt)) {
					registeredMtime[path] = @(mt);
				}
			}
		}
	}

	int kq = kqueue();
	int fds[2] = { -1, -1 };
	struct timespec ts = { 3, 0 };
	say("register-app: watching /var/jb/Applications and /jb/Applications for Sileo installs");

	for (;;) {
		@autoreleasepool {
			for (NSUInteger i = 0; i < dirs.count; i++) {
				if (fds[i] < 0 && kq >= 0) {
					int fd = open(dirs[i].UTF8String, O_EVTONLY | O_CLOEXEC);
					if (fd >= 0) {
						struct kevent ev;
						EV_SET(&ev, (uintptr_t)fd, EVFILT_VNODE, EV_ADD | EV_CLEAR,
						    NOTE_WRITE | NOTE_EXTEND | NOTE_LINK | NOTE_RENAME | NOTE_DELETE, 0, NULL);
						if (kevent(kq, &ev, 1, NULL, 0, NULL) == 0) {
							fds[i] = fd;
						} else {
							close(fd);
						}
					}
				}
			}

			int nev = 0;
			if (kq >= 0) {
				struct kevent out[4];
				nev = kevent(kq, NULL, 0, out, 4, &ts);
				for (int e = 0; e < nev; e++) {
					if (out[e].fflags & (NOTE_DELETE | NOTE_RENAME)) {
						for (NSUInteger i = 0; i < dirs.count; i++) {
							if (fds[i] == (int)out[e].ident) {
								close(fds[i]);
								fds[i] = -1;
							}
						}
					}
				}
			} else {
				sleep(3);
			}

			if (nev > 0) {
				/* Brief debounce so dpkg finishes unpacking Info.plist, icon assets, and binary. */
				sleep(1);
			}

			NSFileManager *fm = [NSFileManager defaultManager];
			NSMutableSet<NSString *> *present = [NSMutableSet set];
			NSMutableSet<NSString *> *seenBids = [NSMutableSet set];

			for (NSString *dir in dirs) {
				NSArray<NSString *> *entries = [fm contentsOfDirectoryAtPath:dir error:nil];
				for (NSString *name in entries) {
					if (![name hasSuffix:@".app"]) continue;
					NSString *path = resolve_real_app_path([dir stringByAppendingPathComponent:name]);
					[present addObject:path];

					double mt = 0.0;
					if (!jb_app_bundle_ready(path, &mt)) {
						continue;
					}
					NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:
					    [path stringByAppendingPathComponent:@"Info.plist"]];
					NSString *bid = info[@"CFBundleIdentifier"];
					if (![bid isKindOfClass:[NSString class]] || bid.length == 0) continue;
					if ([seenBids containsObject:bid]) continue;
					[seenBids addObject:bid];

					NSNumber *prev = registeredMtime[path];
					if (prev != nil && prev.doubleValue == mt) {
						continue;
					}
					int fails = [failCount[path] intValue];
					if (fails >= 6) {
						continue;
					}

					BOOL isUpdate = (prev != nil);
					say("register-app: detected %s jailbreak app %s (%s)",
					    isUpdate ? "updated" : "new", path.UTF8String, bid.UTF8String);
					if (register_system_app(path, isUpdate) == 0) {
						registeredMtime[path] = @(mt);
						[failCount removeObjectForKey:path];
					} else {
						failCount[path] = @(fails + 1);
					}
				}
			}

			/* Drop entries for bundles removed by Sileo/dpkg so re-installing them triggers registration. */
			for (NSString *known in [registeredMtime.allKeys copy]) {
				if (![present containsObject:known]) {
					[registeredMtime removeObjectForKey:known];
					[failCount removeObjectForKey:known];
				}
			}
		}
	}
}

/* (2026-11-28) the small image's own ldid first (/hakios/bin/ldid: 16.5's Procursus ldid, its libraries in /hakios/lib,
   root26-darwin.sh), then a prefix's. Not optional after all: dyld REFUSES an embedded framework with no signature at all
   ("missing code signature": Spotify's EeveeSwiftProtobuf, Stremio's MobileVLCKit -> exit reason dyld 1 at launch), even
   though the kernel takes any signature. */
static const char *ldid_path(void)
{
	static const char *const paths[] = { "/hakios/bin/ldid", "/var/jb/usr/bin/ldid" };
	for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		if (access(paths[i], X_OK) == 0)
			return paths[i];
	}
	return NULL;
}
#define LDID (ldid_path() ? ldid_path() : "/hakios/bin/ldid")

/* every Mach-O signed again ad hoc, the deepest first, each with the entitlements it had; profiles out.
   The number signed, or -1 if one failed. (11-26: only when ldid is there -- the kernel takes any signature, and none:
   kern_minimac.c miniamfi_vnode_check_signature -- else the app keeps its own.) */
static int fakesign(NSString *app, NSString *tmp)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	NSMutableArray *machos = [NSMutableArray array];
	NSDirectoryEnumerator *en = [fm enumeratorAtPath:app];
	for (NSString *rel in en) {
		NSString *p = [app stringByAppendingPathComponent:rel];
		if ([rel.lastPathComponent isEqualToString:@"embedded.mobileprovision"]) {
			[fm removeItemAtPath:p error:nil];
			continue;
		}
		NSDictionary *a = en.fileAttributes;
		if ([a[NSFileType] isEqualToString:NSFileTypeRegular] && [a[NSFileSize] unsignedLongLongValue] > 4096 && is_macho(p))
			[machos addObject:p];
	}
	[machos sortUsingComparator:^NSComparisonResult(NSString *x, NSString *y) {
		NSUInteger a = x.pathComponents.count, b = y.pathComponents.count;
		return a > b ? NSOrderedAscending : a < b ? NSOrderedDescending : NSOrderedSame;
	}];
	NSString *ent = [tmp stringByAppendingPathComponent:@"ent.plist"];
	int n = 0;
	for (NSString *p in machos) {
		run(@[ @(LDID), @"-e", p ], ent);
		NSData *e = [NSData dataWithContentsOfFile:ent];
		BOOL has = e.length > 20 && [NSPropertyListSerialization propertyListWithData:e options:0 format:NULL error:nil] != nil;
		int r = run(@[ @(LDID), has ? [@"-S" stringByAppendingString:ent] : @"-S", p ], nil);
		if (r != 0) {
			fprintf(stderr, "installerd: ldid failed (%d) on %s\n", r, p.lastPathComponent.UTF8String);
			return -1;
		}
		n++;
	}
	return n;
}

/* the bundle container an installed copy of `bid` is in, or nil */
static NSString *container_of(NSString *bid)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	for (NSString *c in [fm contentsOfDirectoryAtPath:APPS error:nil]) {
		NSString *dir = [APPS stringByAppendingPathComponent:c];
		for (NSString *n in [fm contentsOfDirectoryAtPath:dir error:nil]) {
			if (![n hasSuffix:@".app"]) continue;
			NSString *info = [[dir stringByAppendingPathComponent:n] stringByAppendingPathComponent:@"Info.plist"];
			if ([[NSDictionary dictionaryWithContentsOfFile:info][@"CFBundleIdentifier"] isEqualToString:bid]) return dir;
		}
	}
	return nil;
}

static void chown_tree(NSString *path, uid_t u, gid_t g)
{
	lchown(path.fileSystemRepresentation, u, g);
	NSDirectoryEnumerator *en = [[NSFileManager defaultManager] enumeratorAtPath:path];
	for (NSString *rel in en) lchown([path stringByAppendingPathComponent:rel].fileSystemRepresentation, u, g);
}

static void remember(NSString *bundle)
{
	NSMutableDictionary *d = [NSMutableDictionary dictionaryWithContentsOfFile:LIST] ?: [NSMutableDictionary dictionary];
	NSMutableArray *apps = [NSMutableArray arrayWithArray:d[@"Apps"] ?: @[]];
	if (![apps containsObject:bundle]) [apps addObject:bundle];
	d[@"Apps"] = apps;
	[d writeToFile:LIST atomically:YES];      /* XML: persist reads it with grep */
	chown(LIST.fileSystemRepresentation, 501, 501);
}

/* (2026-11-28, owner's wish) the full names for apps whose own home-screen name (CFBundleDisplayName) is a short one:
   written into the installed copy's Info.plist before it is signed; the IPA itself and the picker's row are left as they are.
   Takes effect on (re)install. */
static void owner_name(NSString *app, NSString *bid)
{
	NSDictionary *names = @{
		@"com.robtop.geometryjump": @"Geometry Dash",   /* its own: "Geometry" */
		@"com.kiloo.subwaysurfers": @"Subway Surfers",  /* its own: "Subway Surf" */
	};
	NSString *want = names[bid];
	if (want == nil)
		return;
	NSString *plist = [app stringByAppendingPathComponent:@"Info.plist"];
	NSData *data = [NSData dataWithContentsOfFile:plist];
	NSPropertyListFormat format = NSPropertyListBinaryFormat_v1_0;
	id d = data ? [NSPropertyListSerialization propertyListWithData:data options:NSPropertyListMutableContainers format:&format
	    error:nil] : nil;
	if (![d isKindOfClass:[NSMutableDictionary class]]) {
		fprintf(stderr, "installerd: %s: Info.plist not read: name left as it is\n", bid.UTF8String);
		return;
	}
	((NSMutableDictionary *)d)[@"CFBundleDisplayName"] = want;
	NSData *out = [NSPropertyListSerialization dataWithPropertyList:d format:format options:0 error:nil];
	if (out != nil && [out writeToFile:plist atomically:YES])
		fprintf(stderr, "installerd: %s shown as \"%s\"\n", bid.UTF8String, want.UTF8String);
}

/* ---- the worker ---- */

static int install(NSString *ipa)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	if (![fm isReadableFileAtPath:ipa]) {
		printf("error Cannot read %s\n", ipa.UTF8String);
		return 1;
	}
	NSDictionary *info = ipa_info(ipa);
	NSString *bid = info[@"CFBundleIdentifier"];
	if (![bid isKindOfClass:[NSString class]] || bid.length == 0) {
		printf("error This IPA has no Payload/*.app/Info.plist with a bundle identifier\n");
		return 1;
	}
	fprintf(stderr, "installerd: %s %s\n", bid.UTF8String, [info[@"CFBundleShortVersionString"] description].UTF8String);

	prog(5, "Unpacking");
	NSString *tmp = [NSString stringWithFormat:@"/var/tmp/installerd-%d", getpid()];
	[fm removeItemAtPath:tmp error:nil];
	[fm createDirectoryAtPath:tmp withIntermediateDirectories:YES attributes:nil error:nil];
	long r = zip_extract(ipa, tmp);
	fprintf(stderr, "installerd: unpacked: %ld file(s)\n", r);
	NSString *payload = [tmp stringByAppendingPathComponent:@"Payload"];
	NSString *appName = nil;
	for (NSString *n in [fm contentsOfDirectoryAtPath:payload error:nil]) {
		if ([n hasSuffix:@".app"]) appName = n;
	}
	if (r < 0 || appName == nil) {
		printf("error Could not unpack the IPA%s\n", r < 0 ? " (extract failed; check disk space / log)" : " (no Payload/*.app in it)");
		[fm removeItemAtPath:tmp error:nil];
		return 1;
	}
	NSString *app = [payload stringByAppendingPathComponent:appName];
	/* (11-28 ~23:15) owner_name() no longer called: the owner wanted the full names in the picker, not on the home screen
	   (sb_installer.m read_ipa does that now); kept for reference */
	(void)owner_name;

	if (access(LDID, X_OK) == 0) {
		prog(35, "Signing");
		int signedCount = fakesign(app, tmp);
		fprintf(stderr, "installerd: %d Mach-O file(s) signed ad hoc in %s\n", signedCount, appName.UTF8String);
		if (signedCount <= 0) {
			printf("error Could not sign %s\n", appName.UTF8String);
			[fm removeItemAtPath:tmp error:nil];
			return 1;
		}
	} else {
		fprintf(stderr, "installerd: no %s: %s keeps its own signatures (the kernel takes any)\n", LDID, appName.UTF8String);
	}

	prog(70, "Installing");
	NSString *container = container_of(bid);
	BOOL update = container != nil;
	if (container == nil) {
		container = [APPS stringByAppendingPathComponent:[NSUUID UUID].UUIDString];
	} else {
		for (NSString *n in [fm contentsOfDirectoryAtPath:container error:nil]) {
			if ([n hasSuffix:@".app"]) [fm removeItemAtPath:[container stringByAppendingPathComponent:n] error:nil];
		}
	}
	[fm createDirectoryAtPath:container withIntermediateDirectories:YES attributes:nil error:nil];
	NSString *dest = [container stringByAppendingPathComponent:appName];
	NSError *err = nil;
	if (![fm moveItemAtPath:app toPath:dest error:&err]) {
		printf("error Could not put the app in place: %s\n", err.localizedDescription.UTF8String);
		[fm removeItemAtPath:tmp error:nil];
		return 1;
	}
	[fm removeItemAtPath:tmp error:nil];
	/* the bundle container as installd leaves one: its metadata, owned by _installd (33), readable by all */
	NSDictionary *meta = @{ @"MCMMetadataIdentifier": bid, @"MCMMetadataContentClass": @1,
		@"MCMMetadataUUID": container.lastPathComponent, @"MCMMetadataSchemaVersion": @1, @"MCMMetadataVersion": @5 };
	[meta writeToFile:[container stringByAppendingPathComponent:@".com.apple.mobile_container_manager.metadata.plist"] atomically:YES];
	chown_tree(container, 33, 33);
	chmod(container.fileSystemRepresentation, 0755);

	prog(90, "Registering");
	if (register_app(dest, bid) != 0) {
		printf("error The app is in place but iOS did not take it (LaunchServices)\n");
		return 1;
	}
	remember(bid);
	fprintf(stderr, "installerd: %s %s in %s\n", bid.UTF8String, update ? "updated" : "installed", container.UTF8String);
	printf("done %s\n", bid.UTF8String);
	return 0;
}

/* ---- the App Store pipeline (2026-12-01): GET = ipatool download -> unfairplay decrypt -> install() ----
 *
 * Apple-catalog apps come as FairPlay-encrypted IPAs personalized to the signed-in Apple ID. ipatool (iOS build, its own
 * keychain group) downloads one (acquiring the free license if needed); unfairplay decrypts it with a model recovered from
 * the owner's enrolled Mac (made once, from /var/hakios/enrollment.snapshot, on the first GET); install() then signs it ad
 * hoc and installs it as any IPA. The tools live on the system image (/usr/local/bin), next to sapd.
 * Never logged or echoed: the password (it arrives on the worker's standard input, not in a request line or argv here). */

#define STORE_TMP  @"/var/tmp/hakios-store"
#define MODEL_DIR  @"/var/hakios/unfairplay"
#define ENROLLMENT @"/var/hakios/enrollment.snapshot"

static NSString *tool(NSString *name)
{
	for (NSString *dir in @[ @"/usr/local/bin", @"/var/hakios/bin", @"/hakios/bin" ]) {
		NSString *p = [dir stringByAppendingPathComponent:name];
		if (access(p.fileSystemRepresentation, X_OK) == 0) return p;
	}
	return nil;
}

static BOOL good_bundle_id(NSString *b)
{
	if (b.length == 0 || b.length > 200) return NO;
	NSCharacterSet *ok = [NSCharacterSet characterSetWithCharactersInString:
	    @"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_"];
	return [b rangeOfCharacterFromSet:ok.invertedSet].location == NSNotFound && ![b hasPrefix:@"."];
}

/* the tools' environment: ours plus HOME (ipatool's state directory), TMPDIR (its download parts: where we can count them) */
static char **tool_env(NSString *tmpdir)
{
	NSMutableArray<NSString *> *e = [NSMutableArray array];
	BOOL home = NO;
	for (char **p = environ; *p != NULL; p++) {
		if (strncmp(*p, "TMPDIR=", 7) == 0 || strncmp(*p, "DYLD_INSERT_LIBRARIES=", 22) == 0) continue;
		if (strncmp(*p, "HOME=", 5) == 0) home = YES;
		[e addObject:@(*p)];
	}
	if (!home) [e addObject:@"HOME=/var/root"];
	if (tmpdir) [e addObject:[@"TMPDIR=" stringByAppendingString:tmpdir]];
	[e addObject:@"UNFAIRPLAY_MODEL_DIR=/var/hakios/unfairplay"];
	/* Go's File.Sync() is fcntl(F_FULLFSYNC), which this port's APFS refuses (ENOTTY): the shim turns it into fsync()
	   (components/store/fullfsync.c) */
	if (access("/hakios/lib/libhakios-fullfsync.dylib", R_OK) == 0)
		[e addObject:@"DYLD_INSERT_LIBRARIES=/hakios/lib/libhakios-fullfsync.dylib"];
	char **env = calloc(e.count + 1, sizeof(char *));
	for (NSUInteger i = 0; i < e.count; i++) env[i] = strdup(e[i].UTF8String);
	return env;
}

/* start ARGS with both output streams into the file OUT; INPUT (a secret, say) on its standard input through a pipe, or
   /dev/null; its pid, or -1 */
static pid_t start_to_file(NSArray<NSString *> *args, NSString *out, NSString *tmpdir, NSData *input)
{
	int in[2] = { -1, -1 };
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	if (input != nil && pipe(in) == 0) {
		posix_spawn_file_actions_adddup2(&fa, in[0], 0);
		posix_spawn_file_actions_addclose(&fa, in[1]);
	} else {
		posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
	}
	posix_spawn_file_actions_addopen(&fa, 1, out.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	posix_spawn_file_actions_adddup2(&fa, 1, 2);
	char *argv[args.count + 1];
	for (NSUInteger i = 0; i < args.count; i++) argv[i] = (char *)args[i].UTF8String;
	argv[args.count] = NULL;
	char **env = tool_env(tmpdir);
	pid_t pid;
	int r = posix_spawn(&pid, argv[0], &fa, NULL, argv, env);
	posix_spawn_file_actions_destroy(&fa);
	for (char **p = env; *p != NULL; p++) free(*p);
	free(env);
	if (in[0] >= 0) close(in[0]);
	if (in[1] >= 0) {
		if (r == 0) write_all(in[1], (const uint8_t *)input.bytes, input.length);
		close(in[1]);
	}
	return r == 0 ? pid : -1;
}

static int wait_status(int st) { return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st); }

/* run to the end, INPUT (or nothing) on its standard input; both its streams returned in *OUTPUT */
static int run_capture_in(NSArray<NSString *> *args, NSData *input, NSString **output)
{
	NSString *out = [NSString stringWithFormat:@"/var/tmp/installerd-out-%d-%u", getpid(), arc4random()];
	pid_t pid = start_to_file(args, out, nil, input);
	if (pid < 0) {
		if (output) *output = @"could not start the tool";
		return -1;
	}
	int st = 0;
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
	if (output) *output = [NSString stringWithContentsOfFile:out encoding:NSUTF8StringEncoding error:nil] ?: @"";
	unlink(out.fileSystemRepresentation);
	return wait_status(st);
}

static int run_capture(NSArray<NSString *> *args, NSString **output) { return run_capture_in(args, nil, output); }

/* ipatool --format json writes one JSON object per line: the first value of KEY in any of them */
static id json_field(NSString *output, NSString *key)
{
	for (NSString *line in [output componentsSeparatedByString:@"\n"]) {
		NSData *d = [line dataUsingEncoding:NSUTF8StringEncoding];
		id o = d.length ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
		if ([o isKindOfClass:[NSDictionary class]] && o[key] != nil && o[key] != [NSNull null]) return o[key];
	}
	return nil;
}

/* one line saying why a tool failed, for the store's alert */
static NSString *reason_of(NSString *output)
{
	id e = json_field(output, @"error") ?: json_field(output, @"message");
	NSString *s = [e isKindOfClass:[NSString class]] ? e : nil;
	if (s.length == 0) {
		for (NSString *line in [output componentsSeparatedByString:@"\n"]) {
			NSString *t = [line stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
			if (t.length) s = t;
		}
	}
	s = [s stringByReplacingOccurrencesOfString:@"\n" withString:@" "] ?: @"";
	if (s.length == 0) s = @"unknown error";
	return s.length > 300 ? [s substringToIndex:300] : s;
}

static BOOL says_not_signed_in(NSString *o)
{
	NSString *l = o.lowercaseString;
	return [l containsString:@"not logged in"] || [l containsString:@"login required"] || [l containsString:@"auth login"] ||
	    [l containsString:@"failed to read account"] || [l containsString:@"failed to get account"] ||
	    [l containsString:@"item not found"] || [l containsString:@"password token"] || [l containsString:@"unauthorized"];
}

/* ACCOUNT: who ipatool is signed in as ("done EMAIL"), or "error needlogin" */
static int account(void)
{
	NSString *ipa = tool(@"ipatool");
	if (ipa == nil) {
		printf("error ipatool is not on this phone\n");
		return 1;
	}
	NSString *o = nil;
	int r = run_capture(@[ ipa, @"auth", @"info", @"--format", @"json", @"--non-interactive" ], &o);
	id email = json_field(o, @"email"), name = json_field(o, @"name");
	if (r == 0 && [email isKindOfClass:[NSString class]] && [email length] > 0) {
		if ([name isKindOfClass:[NSString class]] && [name length] > 0) {
			printf("name %s\n", [name UTF8String]);     /* (the store's avatar shows its initials) */
		}
		printf("done %s\n", [email UTF8String]);
		return 0;
	}
	fprintf(stderr, "installerd: account: %s\n", reason_of(o).UTF8String);
	printf("error needlogin\n");
	return 1;
}

/* LOGIN: standard input = "EMAIL\nPASSWORD\n[2FA CODE]\n". Answers "done EMAIL", "need2fa" (Apple sent a code to the
 * owner's devices: ask for it and send LOGIN again with it) or "error TEXT". */
static int login(void)
{
	NSString *ipa = tool(@"ipatool");
	if (ipa == nil) {
		printf("error ipatool is not on this phone\n");
		return 1;
	}
	NSData *in = [[NSFileHandle fileHandleWithStandardInput] readDataToEndOfFile];
	NSArray<NSString *> *f = [([[NSString alloc] initWithData:in encoding:NSUTF8StringEncoding] ?: @"") componentsSeparatedByString:@"\n"];
	NSString *email = f.count > 0 ? f[0] : @"", *pw = f.count > 1 ? f[1] : @"", *code = f.count > 2 ? f[2] : @"";
	code = [code stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
	if (email.length == 0 || pw.length == 0) {
		printf("error Both the Apple ID and its password are needed\n");
		return 1;
	}
	/* the password goes on ipatool's standard input (--password-stdin, our build): a command line is visible to every
	   process listing, and the boot's `ps -A` once put it into the console log */
	NSMutableArray<NSString *> *args = [@[ ipa, @"auth", @"login", @"--email", email, @"--password-stdin",
		@"--non-interactive", @"--format", @"json" ] mutableCopy];
	if (code.length > 0) [args addObjectsFromArray:@[ @"--auth-code", code ]];
	NSString *o = nil;
	int r = run_capture_in(args, [[pw stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding], &o);
	if (pw.length >= 3) o = [o stringByReplacingOccurrencesOfString:pw withString:@"***"];      /* (in case a tool ever echoes it) */
	pw = nil;
	[args removeAllObjects];
	id ok = json_field(o, @"success"), em = json_field(o, @"email");
	BOOL success = r == 0 && [ok respondsToSelector:@selector(boolValue)] && [ok boolValue];
	BOOL asks_code = [o.lowercaseString containsString:@"2fa code is required"] || [o.lowercaseString containsString:@"auth-code"];
	if (success && !asks_code) {
		printf("done %s\n", [em isKindOfClass:[NSString class]] ? [em UTF8String] : email.UTF8String);
		say("signed in to the App Store tools");
		return 0;
	}
	if (asks_code && code.length == 0) {
		printf("need2fa\n");
		return 0;
	}
	printf("error %s\n", asks_code ? "Apple did not accept that code" : reason_of(o).UTF8String);
	return 1;
}

/* the decryption model: made once from the enrollment snapshot and an IPA of the same Apple ID */
static BOOL have_model(void)
{
	NSArray *items = [NSFileManager.defaultManager contentsOfDirectoryAtPath:MODEL_DIR error:nil];
	return items.count > 0;
}

/* GET BUNDLEID SIZE: download, decrypt, install. SIZE (bytes, from the catalog) only scales the download's progress. */
static int get_app(NSString *bid, long long size)
{
	NSFileManager *fm = NSFileManager.defaultManager;
	NSString *ipatool = tool(@"ipatool"), *ufp = tool(@"unfairplay");
	if (ipatool == nil || ufp == nil) {
		printf("error %s is not on this phone\n", ipatool == nil ? "ipatool" : "unfairplay");
		return 1;
	}
	if (!good_bundle_id(bid)) {
		printf("error Bad bundle identifier\n");
		return 1;
	}
	NSString *dir = [STORE_TMP stringByAppendingPathComponent:bid];
	[fm removeItemAtPath:dir error:nil];
	[fm createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:@{ NSFilePosixPermissions: @0700 } error:nil];
	NSString *log = [dir stringByAppendingPathComponent:@".ipatool.out"];

	/* 1. download (0-55 %): the parts land in TMPDIR = dir, so what has arrived is the size of the folder */
	printf("progress 1 Downloading\n");
	pid_t pid = start_to_file(@[ ipatool, @"download", @"--bundle-identifier", bid, @"--output", dir, @"--purchase",
		@"--non-interactive", @"--format", @"json" ], log, dir, nil);
	if (pid < 0) {
		printf("error Could not start ipatool\n");
		return 1;
	}
	int st = 0, last = -1;
	for (;;) {
		pid_t w = waitpid(pid, &st, WNOHANG);
		if (w == pid || (w < 0 && errno != EINTR)) break;
		long long got = 0;
		NSDirectoryEnumerator *en = [fm enumeratorAtPath:dir];
		for (NSString *n in en) {
			if ([n hasPrefix:@".ipatool"]) continue;
			got += [en.fileAttributes fileSize];
		}
		int pct = size > 0 ? (int)MIN(55, 1 + got * 54 / size) : 5;
		if (pct != last) {
			printf("progress %d Downloading\n", pct);
			last = pct;
		}
		usleep(400000);
	}
	NSString *o = [NSString stringWithContentsOfFile:log encoding:NSUTF8StringEncoding error:nil] ?: @"";
	id outPath = json_field(o, @"output");
	NSString *enc = [outPath isKindOfClass:[NSString class]] ? outPath : nil;
	if (wait_status(st) != 0 || enc == nil || ![fm fileExistsAtPath:enc]) {
		fprintf(stderr, "installerd: ipatool download %s: %s\n", bid.UTF8String, reason_of(o).UTF8String);
		printf("error %s\n", says_not_signed_in(o) ? "needlogin" : reason_of(o).UTF8String);
		[fm removeItemAtPath:dir error:nil];
		return 1;
	}
	fprintf(stderr, "installerd: downloaded %s (%lld bytes)\n", enc.lastPathComponent.UTF8String,
	    [[fm attributesOfItemAtPath:enc error:nil] fileSize]);

	/* 2. the decryption model, the first time (from the Mac's enrollment snapshot and this IPA) */
	if (!have_model()) {
		if (![fm fileExistsAtPath:ENROLLMENT]) {
			printf("error No decryption model yet: the Mac's enrollment snapshot is not on this phone\n");
			[fm removeItemAtPath:dir error:nil];
			return 1;
		}
		printf("progress 57 Setting up decryption\n");
		[fm createDirectoryAtPath:MODEL_DIR withIntermediateDirectories:YES attributes:@{ NSFilePosixPermissions: @0700 } error:nil];
		chmod(MODEL_DIR.fileSystemRepresentation, 0700);
		NSString *so = nil;
		int sr = run_capture(@[ ufp, @"setup", @"--enrollment", ENROLLMENT, @"--ipa", enc, @"--model-dir", MODEL_DIR ], &so);
		fprintf(stderr, "installerd: unfairplay setup: %d %s\n", sr, reason_of(so).UTF8String);
		if (sr != 0 || !have_model()) {
			printf("error Decryption setup failed: %s\n", reason_of(so).UTF8String);
			[fm removeItemAtPath:dir error:nil];
			return 1;
		}
	}

	/* 3. decrypt (55-70 %) */
	printf("progress 60 Decrypting\n");
	NSString *dec = [dir stringByAppendingPathComponent:@"decrypted.ipa"];
	NSString *report = [dir stringByAppendingPathComponent:@".unfairplay-report.json"];
	NSString *dout = nil;
	int dr = run_capture(@[ ufp, @"decrypt", @"--input", enc, @"--output", dec, @"--report", report, @"--model", MODEL_DIR,
		@"--force" ], &dout);
	fprintf(stderr, "installerd: unfairplay decrypt: %d %s\n", dr, reason_of(dout).UTF8String);
	if (dr != 0 || ![fm fileExistsAtPath:dec]) {
		printf("error Decryption failed: %s\n", reason_of(dout).UTF8String);
		[fm removeItemAtPath:dir error:nil];
		return 1;
	}
	[fm removeItemAtPath:enc error:nil];

	/* 4. install (70-100 %) */
	g_prog_base = 70;
	g_prog_span = 30;
	int ir = install(dec);
	[fm removeItemAtPath:dir error:nil];
	return ir;
}

/* ---- the daemon ---- */

static BOOL from_springboard(int s)
{
	pid_t pid = 0;
	socklen_t len = sizeof(pid);
	if (getsockopt(s, SOL_LOCAL, LOCAL_PEERPID, &pid, &len) != 0 || pid <= 0) return NO;
	char path[1024] = { 0 };
	if (proc_pidpath(pid, path, sizeof(path)) <= 0) return NO;
	if (strcmp(path, "/System/Library/CoreServices/SpringBoard.app/SpringBoard") == 0) return YES;
	/* (2026-12-01) the App Store app too: our pages inside it (components/store/storepages.m) install what they offer */
	if (strcmp(path, "/Applications/AppStore.app/AppStore") == 0) return YES;
	say("refused a request from %s (pid %d)", path, pid);
	return NO;
}


/* (12-12) KICKSTORE: end appstored (SIGKILL, as its crash loop did until 12-07); launchd starts it again on demand and the
   App Store's queries reload after the reconnect ("Forcing query refresh following broker connection") -> Open */
static int kick_appstored(void)
{
	int mib[3] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL };
	size_t len = 0;
	if (sysctl(mib, 3, NULL, &len, NULL, 0) != 0 || len == 0) return -1;
	len += 64 * sizeof(struct kinfo_proc);
	struct kinfo_proc *p = malloc(len);
	if (p == NULL || sysctl(mib, 3, p, &len, NULL, 0) != 0) { free(p); return -1; }
	int k = 0;
	for (size_t i = 0; i < len / sizeof *p; i++) {
		if (strcmp(p[i].kp_proc.p_comm, "appstored") == 0 && kill(p[i].kp_proc.p_pid, SIGKILL) == 0) k++;
	}
	free(p);
	return k;
}

/* safe delete of a downloaded .ipa file requested by SpringBoard's Install IPA picker */
static BOOL safe_ipa_delete_path(NSString *path)
{
	if (path.length == 0 || ![path hasPrefix:@"/"] || [path rangeOfString:@"\n"].location != NSNotFound) return NO;
	if (![path.pathExtension.lowercaseString isEqualToString:@"ipa"]) return NO;
	for (NSString *c in path.pathComponents) {
		if ([c isEqualToString:@".."]) return NO;
	}
	static NSArray<NSString *> *prefixes;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		prefixes = @[
			@"/var/mobile/Documents/", @"/private/var/mobile/Documents/",
			@"/var/mobile/Downloads/", @"/private/var/mobile/Downloads/",
			@"/var/mobile/Media/", @"/private/var/mobile/Media/",
			@"/var/mobile/Library/Mobile Documents/", @"/private/var/mobile/Library/Mobile Documents/",
			@"/var/mobile/Containers/Data/Application/", @"/private/var/mobile/Containers/Data/Application/",
			@"/var/mobile/Containers/Shared/AppGroup/", @"/private/var/mobile/Containers/Shared/AppGroup/",
			@"/var/mobile/tmp/", @"/private/var/mobile/tmp/",
			@"/var/tmp/", @"/private/var/tmp/",
			@"/var/jb/var/mobile/", @"/private/var/jb/var/mobile/",
		];
	});
	for (NSString *p in prefixes) {
		if ([path hasPrefix:p]) return YES;
	}
	return NO;
}

static int delete_ipa_cmd(int s, const char *raw_path)
{
	NSString *path = [NSString stringWithUTF8String:raw_path];
	if (!safe_ipa_delete_path(path)) {
		dprintf(s, "error Refused to delete path outside allowed IPA folders\n");
		return 1;
	}
	struct stat st;
	if (lstat(path.fileSystemRepresentation, &st) != 0) {
		dprintf(s, "error Cannot find %s (%s)\n", path.lastPathComponent.UTF8String, strerror(errno));
		return 1;
	}
	if (!S_ISREG(st.st_mode)) {
		dprintf(s, "error Refused: not a regular file\n");
		return 1;
	}
	unsigned long long bytes = (unsigned long long)st.st_size;
	if (unlink(path.fileSystemRepresentation) != 0) {
		dprintf(s, "error Could not delete %s (%s)\n", path.lastPathComponent.UTF8String, strerror(errno));
		return 1;
	}
	/* Safari puts each download inside its own Downloads/<UUID>/ directory; remove it only if now empty */
	NSString *parent = path.stringByDeletingLastPathComponent;
	if ([parent rangeOfString:@"/Library/Safari/Downloads/"].location != NSNotFound) {
		(void)rmdir(parent.fileSystemRepresentation);
	}
	say("deleted %s (%llu MB)", path.UTF8String, bytes >> 20);
	dprintf(s, "done deleted\n");
	return 0;
}

static void serve_one(int s)
{
	char line[2048];
	ssize_t n = 0;
	while (n < (ssize_t)sizeof line - 1) {
		ssize_t r = read(s, line + n, 1);
		if (r <= 0 || line[n] == '\n') break;
		n++;
	}
	line[n] = 0;
	/*
	 * INSTALL /path.ipa        install a local IPA
	 * DELETE /path.ipa         delete a downloaded IPA (safe roots, regular .ipa files only)
	 * GET BUNDLEID SIZE        App Store: download (ipatool) + decrypt (unfairplay) + install
	 * ACCOUNT                  App Store: who the tools are signed in as
	 * LOGIN BASE64             App Store: sign in; BASE64 of "EMAIL\nPASSWORD\n[CODE]" -- handed to the worker on its
	 *                          standard input, never put in a command line or the log
	 */
	char *argv[6] = { "installerd", NULL, NULL, NULL, NULL, NULL };
	char bid[256] = "", size[32] = "0";
	NSData *secret = nil;
	if (strncmp(line, "INSTALL ", 8) == 0) {
		argv[1] = "install";
		argv[2] = line + 8;
		say("install %s", line + 8);
	} else if (strncmp(line, "DELETE ", 7) == 0) {
		(void)delete_ipa_cmd(s, line + 7);
		return;
	} else if (strncmp(line, "GET ", 4) == 0 && sscanf(line + 4, "%255s %31s", bid, size) >= 1) {
		argv[1] = "get";
		argv[2] = bid;
		argv[3] = size;
		say("get %s (%s bytes)", bid, size);
	} else if (strcmp(line, "KICKSTORE") == 0) {
		int k = kick_appstored();
		say("KICKSTORE: appstored ended (%d)", k);
		dprintf(s, "done %d\n", k);
		return;
	} else if (strcmp(line, "ACCOUNT") == 0) {
		argv[1] = "account";
	} else if (strncmp(line, "LOGIN ", 6) == 0) {
		argv[1] = "login";
		secret = [[NSData alloc] initWithBase64EncodedString:@(line + 6) options:NSDataBase64DecodingIgnoreUnknownCharacters];
		memset(line, 0, sizeof line);
		if (secret == nil) {
			dprintf(s, "error Bad sign-in request\n");
			return;
		}
		say("sign-in requested");
	} else {
		dprintf(s, "error Unknown request\n");
		return;
	}
	int in[2] = { -1, -1 };
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	if (secret != nil && pipe(in) == 0) {
		posix_spawn_file_actions_adddup2(&fa, in[0], 0);
		posix_spawn_file_actions_addclose(&fa, in[1]);
	}
	posix_spawn_file_actions_adddup2(&fa, s, 1);
	posix_spawn_file_actions_adddup2(&fa, s, 2);
	pid_t pid;
	int r = posix_spawn(&pid, SELF, &fa, NULL, argv, environ);
	posix_spawn_file_actions_destroy(&fa);
	if (in[0] >= 0) close(in[0]);
	if (r != 0) {
		if (in[1] >= 0) close(in[1]);
		dprintf(s, "error Could not start the installer: %s\n", strerror(r));
		return;
	}
	if (in[1] >= 0) {
		write_all(in[1], (const uint8_t *)secret.bytes, secret.length);
		close(in[1]);
		secret = nil;
	}
	int st = 0;
	waitpid(pid, &st, 0);
	say("%s finished: %d", argv[1], WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st));
}

/*
 * (2026-12-07, Fortnite: "The app is in place but iOS did not take it", twice -- lsd crashed in the first) every app in
 * APPS that LaunchServices does not know is registered again, with its layout written down first: what the reason was is
 * then in the log without the 2 GB download again. Run once a boot, a minute after serve starts (lsd up by then).
 */
static BOOL ls_knows(NSString *bid)
{
	Class rc = NSClassFromString(@"LSApplicationRecord");
	if (rc == Nil) return YES;      /* (cannot tell: leave it) */
	NSError *e = nil;
	/* (raw pointers: under ARC the alloc's object was released again after init had consumed it -- all186's SIGSEGV) */
	void *(*alloc_f)(Class, SEL) = (void *(*)(Class, SEL))objc_msgSend;
	void *(*init_f)(void *, SEL, id, BOOL, NSError **) = (void *(*)(void *, SEL, id, BOOL, NSError **))objc_msgSend;
	void *raw = alloc_f(rc, NSSelectorFromString(@"alloc"));
	void *rec = raw ? init_f(raw, NSSelectorFromString(@"initWithBundleIdentifier:allowPlaceholder:error:"), bid, NO, &e) : NULL;
	if (rec != NULL) CFRelease(rec);
	return rec != NULL;
}

static void layout_of(NSString *app, NSString *bid)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[app stringByAppendingPathComponent:@"Info.plist"]];
	NSMutableString *top = [NSMutableString string];
	for (NSString *d in @[ @"PlugIns", @"Extensions", @"AppClips", @"Watch", @"Frameworks", @"SC_Info", @"_CodeSignature" ]) {
		NSArray *in = [fm contentsOfDirectoryAtPath:[app stringByAppendingPathComponent:d] error:nil];
		if (in != nil) [top appendFormat:@" %@=%lu%@", d, (unsigned long)in.count,
		    in.count > 0 && in.count <= 6 ? [NSString stringWithFormat:@"(%@)", [in componentsJoinedByString:@","]] : @""];
	}
	fprintf(stderr, "installerd: retry %s: %s; layout:%s\n", bid.UTF8String, app.lastPathComponent.UTF8String, top.UTF8String);
	fprintf(stderr, "installerd: retry %s: Info.plist %lu keys; MinimumOSVersion %s, UIDeviceFamily %s, UIRequiredDeviceCapabilities "
	    "%s, NSExtension %s, executable %s\n", bid.UTF8String, (unsigned long)info.count,
	    [[info[@"MinimumOSVersion"] description] UTF8String], [[[info[@"UIDeviceFamily"] description]
	    stringByReplacingOccurrencesOfString:@"\n" withString:@" "] UTF8String], [[[info[@"UIRequiredDeviceCapabilities"] description]
	    stringByReplacingOccurrencesOfString:@"\n" withString:@" "] UTF8String], info[@"NSExtension"] ? "yes" : "no",
	    [[info[@"CFBundleExecutable"] description] UTF8String]);
	NSString *exe = info[@"CFBundleExecutable"];
	NSDictionary *ent = [exe isKindOfClass:[NSString class]] ? entitlements_of([app stringByAppendingPathComponent:exe]) : nil;
	fprintf(stderr, "installerd: retry %s: entitlements: %s\n", bid.UTF8String,
	    ent ? [[ent.allKeys sortedArrayUsingSelector:@selector(compare:)] componentsJoinedByString:@" "].UTF8String : "(none read)");
}

static int reregister(void)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	/* (the job's standard error goes nowhere: only say() reached the console) */
	int console = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (console >= 0) { dup2(console, 2); close(console); }
	alarm(600);     /* (a call into LaunchServices that never answers ends it, not the boot) */
	(void)ls_knows;
	dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_NOW);
	int tried = 0;
	/* (16:20) what quarantine() moved out goes back first; refused again, it goes out again (below) */
	NSString *q = @"/var/tmp/hakios-quarantine";
	NSMutableSet *back = [NSMutableSet set];
	for (NSString *c in [fm contentsOfDirectoryAtPath:q error:nil]) {
		NSError *e = nil;
		if ([fm moveItemAtPath:[q stringByAppendingPathComponent:c] toPath:[APPS stringByAppendingPathComponent:c] error:&e]) {
			[back addObject:c];
			fprintf(stderr, "installerd: retry: %s back from the quarantine\n", c.UTF8String);
		} else {
			fprintf(stderr, "installerd: retry: %s not back: %s\n", c.UTF8String, e.localizedDescription.UTF8String);
		}
	}
	for (NSString *c in [fm contentsOfDirectoryAtPath:APPS error:nil]) {
		NSString *dir = [APPS stringByAppendingPathComponent:c];
		for (NSString *n in [fm contentsOfDirectoryAtPath:dir error:nil]) {
			if (![n hasSuffix:@".app"]) continue;
			NSString *app = [dir stringByAppendingPathComponent:n];
			NSString *bid = [NSDictionary dictionaryWithContentsOfFile:[app stringByAppendingPathComponent:@"Info.plist"]][@"CFBundleIdentifier"];
			/* (all187: LSApplicationRecord blocked for good in this root job -- "Database was seeding; client will retry and
			   block" -- so: the apps this daemon never registered, as remember()'s list has them) */
			NSArray *known = [NSDictionary dictionaryWithContentsOfFile:LIST][@"Apps"];
			if (![bid isKindOfClass:[NSString class]] || [known containsObject:bid]) continue;
			@autoreleasepool {
				tried++;
				layout_of(app, bid);
				if (register_app(app, bid) == 0) {
					remember(bid);
					fprintf(stderr, "installerd: retry %s: REGISTERED now\n", bid.UTF8String);
				} else {
					fprintf(stderr, "installerd: retry %s: still refused (reason above)\n", bid.UTF8String);
					if ([back containsObject:c]) {
						[fm moveItemAtPath:dir toPath:[q stringByAppendingPathComponent:c] error:nil];
						fprintf(stderr, "installerd: retry %s: back into the quarantine\n", bid.UTF8String);
					}
				}
			}
		}
	}
	fprintf(stderr, "installerd: retry: %d app(s) LaunchServices did not know\n", tried);
	return 0;
}

/*
 * (2026-12-07 16:15) after Fortnite's refused registrations (lsd stopped itself in the middle of them) every boot stayed at the
 * Apple logo: SpringBoard up and idle, lsd idle after 10 s. Its bundle container is moved out of APPS -- nothing deleted --
 * into /var/tmp/hakios-quarantine, first thing, before SpringBoard asks LaunchServices for the apps.
 */
static void quarantine(void)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	NSString *q = @"/var/tmp/hakios-quarantine";
	for (NSString *c in [fm contentsOfDirectoryAtPath:APPS error:nil]) {
		NSString *dir = [APPS stringByAppendingPathComponent:c];
		for (NSString *n in [fm contentsOfDirectoryAtPath:dir error:nil]) {
			if (![n hasSuffix:@".app"]) continue;
			NSString *bid = [NSDictionary dictionaryWithContentsOfFile:[[dir stringByAppendingPathComponent:n]
			    stringByAppendingPathComponent:@"Info.plist"]][@"CFBundleIdentifier"];
			if (![bid isEqual:@"com.epicgames.FortniteGame"]) continue;
			/* (registered -- remember()'s list -- it stays) */
			if ([[NSDictionary dictionaryWithContentsOfFile:LIST][@"Apps"] containsObject:bid]) continue;
			[fm createDirectoryAtPath:q withIntermediateDirectories:YES attributes:nil error:nil];
			NSError *e = nil;
			NSString *to = [q stringByAppendingPathComponent:c];
			BOOL ok = [fm moveItemAtPath:dir toPath:to error:&e];
			say("quarantine: %s (%s) %s%s", bid.UTF8String, c.UTF8String, ok ? "moved to " : "NOT moved: ",
			    ok ? to.UTF8String : e.localizedDescription.UTF8String);
		}
	}
}

/*
 * (2026-12-07 17:10) after an App Store GET whose registration stopped lsd (Fortnite), lsd's next start hung in
 * -[_LSInstallProgressService performJournalRecovery] -- the install-progress journal it kept for that install -- with every
 * client waiting for the database to finish seeding: the Apple logo for good. Its journal ("...LaunchServices.InstallJournal")
 * is looked for in /var's LaunchServices places, logged, emptied; if anything was in it, lsd is ended once (launchd starts it
 * again, without the entry).
 */
static void ls_journal(void)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	NSMutableArray *roots = [NSMutableArray arrayWithArray:@[ @"/private/var/db/lsd", @"/private/var/mobile/Library/Caches",
	    @"/private/var/root/Library/Caches", @"/private/var/mobile/Library/Preferences/com.apple.MobileCoreServices",
	    @"/private/var/db" ]];
	for (NSString *c in [fm contentsOfDirectoryAtPath:@"/private/var/containers/Data/System" error:nil])
		[roots addObject:[NSString stringWithFormat:@"/private/var/containers/Data/System/%@/Library/Caches", c]];
	unsigned removed = 0;
	for (NSString *root in roots) {
		NSDirectoryEnumerator *en = [fm enumeratorAtPath:root];
		for (NSString *rel in en) {
			if (en.level > 3) { [en skipDescendants]; continue; }
			if ([rel.lastPathComponent rangeOfString:@"InstallJournal" options:NSCaseInsensitiveSearch].location == NSNotFound)
				continue;
			NSString *p = [root stringByAppendingPathComponent:rel];
			NSArray *in = [fm contentsOfDirectoryAtPath:p error:nil];
			say("LaunchServices journal: %s (%lu entries)", p.UTF8String, (unsigned long)in.count);
			if (in == nil) {
				removed += [fm removeItemAtPath:p error:nil] ? 1 : 0;
			} else {
				for (NSString *n in in) removed += [fm removeItemAtPath:[p stringByAppendingPathComponent:n] error:nil] ? 1 : 0;
			}
			[en skipDescendants];
		}
	}
	if (removed == 0) return;
	int pids[2048];
	int bytes = proc_listallpids(pids, sizeof(pids));
	for (int i = 0; i < bytes / (int)sizeof(int); i++) {
		char name[64] = "";
		if (pids[i] > 0 && proc_name(pids[i], name, sizeof(name)) > 0 && strcmp(name, "lsd") == 0) {
			say("LaunchServices journal: %u entries removed; lsd[%d] ended once, to start again without them", removed, pids[i]);
			kill(pids[i], SIGKILL);
		}
	}
}

/*
 * (2026-12-07 17:45) since Fortnite's GET, about every other boot stays at the Apple logo: lsd's journal recovery and its
 * database seeding wait on each other (lsd at ~10 s of CPU, then idle; SpringBoard idle; ~175 processes where a started
 * phone has ~270). A thread of this process looks 3 and 5 minutes after the start: still under 200 processes, lsd is ended
 * (launchd starts it again, and the boots that got through show the race can go either way). Twice at most.
 */
static int process_count(void)
{
	int pids[4096];
	int bytes = proc_listallpids(pids, sizeof(pids));
	return bytes > 0 ? bytes / (int)sizeof(int) : -1;
}


/*
 * (12-09) apps installed before the unzip fix: every file of a bundle container readable by all (an execute bit, if any,
 * for all), every folder r-x for all -- once per container (.hakios-perms-1). AC Mirage's ShaderData.bin was unreadable.
 */
static unsigned perms_readable(NSString *dir)
{
	unsigned fixed = 0;
	char *paths[] = { (char *)dir.fileSystemRepresentation, NULL };
	FTS *t = fts_open(paths, FTS_PHYSICAL | FTS_NOCHDIR, NULL);
	FTSENT *e;

	if (t == NULL) return 0;
	while ((e = fts_read(t)) != NULL) {
		if (e->fts_info != FTS_F && e->fts_info != FTS_D) continue;
		mode_t mode = e->fts_statp->st_mode & 07777;
		mode_t want = e->fts_info == FTS_D ? (mode | 0555) : (mode | 0444 | ((mode & 0111) ? 0111 : 0));
		if (want != mode && chmod(e->fts_accpath, want) == 0) fixed++;
	}
	fts_close(t);
	return fixed;
}

static void perms_fix(void)
{
	NSFileManager *fm = NSFileManager.defaultManager;
	unsigned fixed = 0, apps = 0;

	for (NSString *c in [fm contentsOfDirectoryAtPath:APPS error:nil]) {
		NSString *dir = [APPS stringByAppendingPathComponent:c];
		NSString *mark = [dir stringByAppendingPathComponent:@".hakios-perms-1"];
		BOOL isdir = NO;

		if (![fm fileExistsAtPath:dir isDirectory:&isdir] || !isdir || [fm fileExistsAtPath:mark]) continue;
		unsigned n = perms_readable(dir);
		if (n) fprintf(stderr, "installerd: perms: %u made readable in %s\\n", n, c.UTF8String);
		fixed += n;
		apps++;
		int o = open(mark.fileSystemRepresentation, O_WRONLY | O_CREAT, 0644);
		if (o >= 0) close(o);
	}
	fprintf(stderr, "installerd: perms: %u containers looked at, %u files/folders made readable\\n", apps, fixed);
}

static void lsd_watchdog(void)
{
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		const unsigned waits[] = { 180, 120 };
		for (unsigned k = 0; k < 2; k++) {
			sleep(waits[k]);
			int n = process_count();
			if (n < 0 || n >= 200) {
				say("lsd watchdog: %d processes after %u s: started normally", n, k == 0 ? 180 : 300);
				return;
			}
			int pids[4096];
			int bytes = proc_listallpids(pids, sizeof(pids));
			for (int i = 0; i < bytes / (int)sizeof(int); i++) {
				char name[64] = "";
				if (pids[i] > 0 && proc_name(pids[i], name, sizeof(name)) > 0 && strcmp(name, "lsd") == 0) {
					say("lsd watchdog: only %d processes after %u s (the start is stuck): lsd[%d] ended, to start again",
					    n, k == 0 ? 180 : 300, pids[i]);
					kill(pids[i], SIGKILL);
				}
			}
		}
	});
}

/*
 * (2026-12-07) metal2vulkan's cache /private/var/db/m2v is the window server's (mobile, var.skel): a root process that opened
 * a new metal2vulkan build first made that build's directory root's, and the window server had no GPU after (all197). What
 * in it is not mobile's is given back (no links followed); HakiosMetalCA.m no longer lets root in.
 */
static void m2v_owner(void)
{
	NSString *top = @"/private/var/db/m2v";
	unsigned fixed = 0;
	struct stat st;
	if (lstat(top.fileSystemRepresentation, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid != 501)
		fixed += lchown(top.fileSystemRepresentation, 501, 501) == 0;
	NSDirectoryEnumerator *en = [[NSFileManager defaultManager] enumeratorAtPath:top];
	for (NSString *rel in en) {
		NSString *p = [top stringByAppendingPathComponent:rel];
		if (lstat(p.fileSystemRepresentation, &st) == 0 && (st.st_uid != 501 || st.st_gid != 501))
			fixed += lchown(p.fileSystemRepresentation, 501, 501) == 0;
	}
	if (fixed) say("m2v cache: %u entries given back to mobile", fixed);
}

/*
 * (2026-12-07) PUBG MOBILE (com.tencent.ig, ShadowTrackerExtra) ends a few seconds in with pc 0 -- a call through a register
 * that holds 0 -- returning to +0x17ee980 of its executable (so the call is the instruction at +0x17ee97c). Missing weak
 * import (fixable) or its protection (left alone)? Read off the executable on disk, once, 40 s after the start:
 *   "pubgprobe: code <vmaddr>: <word>" for 48 instructions before the call and 4 after (decoded on the PC), and every
 *   ADRP+LDR pair among them that reads an 8-byte slot named by a chained fixup: the import (name, library ordinal, weak).
 */
#include <mach-o/loader.h>
#include <mach-o/fat.h>
#include <mach-o/fixup-chains.h>

static const uint8_t *pp_base;   /* the arm64 slice */
static size_t pp_len;

static const struct segment_command_64 *pp_seg_of(uint64_t vmaddr, const struct mach_header_64 *mh)
{
	const uint8_t *lc = (const uint8_t *)(mh + 1);
	for (uint32_t i = 0; i < mh->ncmds; i++) {
		const struct load_command *c = (const struct load_command *)lc;
		if (c->cmd == LC_SEGMENT_64) {
			const struct segment_command_64 *s = (const void *)c;
			if (vmaddr >= s->vmaddr && vmaddr < s->vmaddr + s->vmsize) return s;
		}
		lc += c->cmdsize;
	}
	return NULL;
}

static const char *pp_section_of(uint64_t vmaddr, const struct segment_command_64 *s)
{
	static char name[40];
	const struct section_64 *sec = (const void *)(s + 1);
	for (uint32_t i = 0; i < s->nsects; i++)
		if (vmaddr >= sec[i].addr && vmaddr < sec[i].addr + sec[i].size) {
			snprintf(name, sizeof(name), "%.16s,%.16s", sec[i].segname, sec[i].sectname);
			return name;
		}
	return "?";
}

/* the chained fixup at file offset OFF (in segment index SEGI of the starts): its import, or "rebase" */
static void pp_fixup(const struct mach_header_64 *mh, const struct linkedit_data_command *cf, uint64_t vmaddr)
{
	const uint8_t *f = pp_base + cf->dataoff;
	const struct dyld_chained_fixups_header *h = (const void *)f;
	const struct dyld_chained_starts_in_image *si = (const void *)(f + h->starts_offset);
	/* the segment index of VMADDR among the LC_SEGMENT_64s */
	const uint8_t *lc = (const uint8_t *)(mh + 1);
	uint32_t segi = 0;
	const struct segment_command_64 *seg = NULL;
	for (uint32_t i = 0; i < mh->ncmds; i++) {
		const struct load_command *c = (const struct load_command *)lc;
		if (c->cmd == LC_SEGMENT_64) {
			const struct segment_command_64 *s = (const void *)c;
			if (vmaddr >= s->vmaddr && vmaddr < s->vmaddr + s->vmsize) { seg = s; break; }
			segi++;
		}
		lc += c->cmdsize;
	}
	if (seg == NULL || segi >= si->seg_count || si->seg_info_offset[segi] == 0) {
		say("pubgprobe:   slot %llx: no chained fixups for its segment", vmaddr);
		return;
	}
	const struct dyld_chained_starts_in_segment *ss = (const void *)((const uint8_t *)si + si->seg_info_offset[segi]);
	uint64_t in_seg = vmaddr - seg->vmaddr;
	uint32_t page = (uint32_t)(in_seg / ss->page_size);
	if (page >= ss->page_count || ss->page_start[page] == DYLD_CHAINED_PTR_START_NONE) {
		say("pubgprobe:   slot %llx: page %u has no chain (format %u)", vmaddr, page, (unsigned)ss->pointer_format);
		return;
	}
	uint64_t at = seg->fileoff + (uint64_t)page * ss->page_size + ss->page_start[page];
	uint64_t want = seg->fileoff + in_seg;
	bool e = ss->pointer_format == DYLD_CHAINED_PTR_ARM64E || ss->pointer_format == DYLD_CHAINED_PTR_ARM64E_USERLAND ||
	    ss->pointer_format == DYLD_CHAINED_PTR_ARM64E_USERLAND24;
	for (int guard = 0; guard < 4096 && at + 8 <= pp_len; guard++) {
		uint64_t v;
		memcpy(&v, pp_base + at, 8);
		bool bind;
		uint32_t ordinal, next;
		if (e) {
			bind = (v >> 62) & 1;
			next = (uint32_t)((v >> 51) & 0x7ff) * 8;
			ordinal = ss->pointer_format == DYLD_CHAINED_PTR_ARM64E_USERLAND24 ? (uint32_t)(v & 0xffffff) : (uint32_t)(v & 0xffff);
		} else {
			bind = (v >> 63) & 1;
			next = (uint32_t)((v >> 51) & 0xfff) * 4;
			ordinal = (uint32_t)(v & 0xffffff);
		}
		if (at == want) {
			if (!bind) { say("pubgprobe:   slot %llx: a rebase (a pointer inside the app), raw %llx", vmaddr, v); return; }
			const char *syms = (const char *)(f + h->symbols_offset);
			uint32_t lib = 0, name = 0; int weak = 0;
			if (ordinal >= h->imports_count) { say("pubgprobe:   slot %llx: bind ordinal %u past %u", vmaddr, ordinal, h->imports_count); return; }
			if (h->imports_format == DYLD_CHAINED_IMPORT) {
				const struct dyld_chained_import *im = (const void *)(f + h->imports_offset);
				lib = im[ordinal].lib_ordinal; weak = im[ordinal].weak_import; name = im[ordinal].name_offset;
			} else if (h->imports_format == DYLD_CHAINED_IMPORT_ADDEND) {
				const struct dyld_chained_import_addend *im = (const void *)(f + h->imports_offset);
				lib = im[ordinal].lib_ordinal; weak = im[ordinal].weak_import; name = im[ordinal].name_offset;
			} else {
				const struct dyld_chained_import_addend64 *im = (const void *)(f + h->imports_offset);
				lib = im[ordinal].lib_ordinal; weak = im[ordinal].weak_import; name = im[ordinal].name_offset;
			}
			/* the library: the LIB-th LC_LOAD_*DYLIB */
			const char *libname = "?";
			const uint8_t *l2 = (const uint8_t *)(mh + 1);
			uint32_t n = 0;
			for (uint32_t i = 0; i < mh->ncmds; i++) {
				const struct load_command *c = (const struct load_command *)l2;
				if (c->cmd == LC_LOAD_DYLIB || c->cmd == LC_LOAD_WEAK_DYLIB || c->cmd == LC_REEXPORT_DYLIB ||
				    c->cmd == LC_LOAD_UPWARD_DYLIB || c->cmd == LC_LAZY_LOAD_DYLIB) {
					if (++n == (lib & 0xff)) { libname = (const char *)c + ((const struct dylib_command *)c)->dylib.name.offset; break; }
				}
				l2 += c->cmdsize;
			}
			say("pubgprobe:   slot %llx: IMPORT %s from %s (lib ordinal %d)%s", vmaddr, syms + name, libname, (int)(int8_t)lib,
			    weak ? " WEAK" : "");
			return;
		}
		if (next == 0 || at > want) break;
		at += next;
	}
	say("pubgprobe:   slot %llx: not on its page's chain", vmaddr);
}

/* (19:40) PUBG's executable has no chained fixups but LC_DYLD_INFO: the bind opcodes (regular, weak, lazy) of the 8-byte slot */
static uint64_t pp_uleb(const uint8_t **p, const uint8_t *end)
{
	uint64_t v = 0;
	int shift = 0;
	while (*p < end) {
		uint8_t b = *(*p)++;
		if (shift < 64) v |= (uint64_t)(b & 0x7f) << shift;
		shift += 7;
		if (!(b & 0x80)) break;
	}
	return v;
}

/* (19:55) listing mode: every symbol bound from library ordinal PP_LIST_LIB goes into PP_NAMES */
static int64_t pp_list_lib;
static NSMutableOrderedSet *pp_names;

static int pp_binds(const struct mach_header_64 *mh, const uint8_t *p, const uint8_t *end, uint64_t slot, const char *kind)
{
	const struct segment_command_64 *segs[32];
	int nseg = 0;
	const uint8_t *lc = (const uint8_t *)(mh + 1);
	for (uint32_t i = 0; i < mh->ncmds && nseg < 32; i++) {
		const struct load_command *c = (const struct load_command *)lc;
		if (c->cmd == LC_SEGMENT_64) segs[nseg++] = (const void *)c;
		lc += c->cmdsize;
	}
	const char *sym = "?";
	int64_t lib = 0;
	unsigned flags = 0;
	uint64_t addr = 0;
	int found = 0;
#define PP_BIND() do { if (pp_list_lib != 0 && lib == pp_list_lib && sym[0] != '?') [pp_names addObject:@(sym)]; \
	if (pp_list_lib == 0 && addr == slot) { \
		const char *libname = "?"; const uint8_t *l2 = (const uint8_t *)(mh + 1); int64_t n = 0; \
		for (uint32_t i = 0; i < mh->ncmds; i++) { const struct load_command *c = (const struct load_command *)l2; \
			if (c->cmd == LC_LOAD_DYLIB || c->cmd == LC_LOAD_WEAK_DYLIB || c->cmd == LC_REEXPORT_DYLIB || c->cmd == LC_LOAD_UPWARD_DYLIB) \
				if (++n == lib) { libname = (const char *)c + ((const struct dylib_command *)c)->dylib.name.offset; break; } \
			l2 += c->cmdsize; } \
		say("pubgprobe:   slot %llx: %s bind %s from %s (ordinal %lld)%s", slot, kind, sym, libname, (long long)lib, \
		    (flags & BIND_SYMBOL_FLAGS_WEAK_IMPORT) ? " WEAK IMPORT" : ""); found++; } } while (0)
	while (p < end) {
		uint8_t b = *p++, op = b & BIND_OPCODE_MASK, imm = b & BIND_IMMEDIATE_MASK;
		switch (op) {
		case BIND_OPCODE_DONE: break;   /* (lazy binds: one entry each, go on) */
		case BIND_OPCODE_SET_DYLIB_ORDINAL_IMM: lib = imm; break;
		case BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB: lib = (int64_t)pp_uleb(&p, end); break;
		case BIND_OPCODE_SET_DYLIB_SPECIAL_IMM: lib = imm ? (int64_t)(int8_t)(BIND_OPCODE_MASK | imm) : 0; break;
		case BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM: flags = imm; sym = (const char *)p; p += strnlen(sym, (size_t)(end - p)) + 1; break;
		case BIND_OPCODE_SET_TYPE_IMM: break;
		case BIND_OPCODE_SET_ADDEND_SLEB: pp_uleb(&p, end); break;
		case BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB: addr = (imm < nseg ? segs[imm]->vmaddr : 0) + pp_uleb(&p, end); break;
		case BIND_OPCODE_ADD_ADDR_ULEB: addr += pp_uleb(&p, end); break;
		case BIND_OPCODE_DO_BIND: PP_BIND(); addr += 8; break;
		case BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB: PP_BIND(); addr += pp_uleb(&p, end) + 8; break;
		case BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED: PP_BIND(); addr += (uint64_t)imm * 8 + 8; break;
		case BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB: {
			uint64_t count = pp_uleb(&p, end), skip = pp_uleb(&p, end);
			for (uint64_t k = 0; k < count && k < 1000000; k++) { PP_BIND(); addr += skip + 8; }
			break;
		}
		default: return found;   /* (THREADED and anything unknown: stop) */
		}
	}
#undef PP_BIND
	return found;
}

static void pp_slot(const struct mach_header_64 *mh, uint64_t slot)
{
	const uint8_t *lc = (const uint8_t *)(mh + 1);
	int found = 0;
	for (uint32_t i = 0; i < mh->ncmds; i++) {
		const struct load_command *c = (const struct load_command *)lc;
		if (c->cmd == LC_DYLD_INFO || c->cmd == LC_DYLD_INFO_ONLY) {
			const struct dyld_info_command *d = (const void *)c;
			found += pp_binds(mh, pp_base + d->bind_off, pp_base + d->bind_off + d->bind_size, slot, "regular");
			found += pp_binds(mh, pp_base + d->weak_bind_off, pp_base + d->weak_bind_off + d->weak_bind_size, slot, "weak-def");
			found += pp_binds(mh, pp_base + d->lazy_bind_off, pp_base + d->lazy_bind_off + d->lazy_bind_size, slot, "lazy");
		}
		lc += c->cmdsize;
	}
	if (!found) say("pubgprobe:   slot %llx: no bind names it (a pointer the app fills itself)", slot);
}

/* the target of the BL at the call: its section, its first words, and a stub's slot (ADRP x16 ; LDR x16 ; BR x16) */
static void pp_follow(const struct mach_header_64 *mh, uint64_t target)
{
	const struct segment_command_64 *s = pp_seg_of(target, mh);
	if (s == NULL) { say("pubgprobe: bl target %llx outside every segment", target); return; }
	uint32_t w[6];
	for (int i = 0; i < 6; i++) memcpy(&w[i], pp_base + s->fileoff + (target - s->vmaddr) + (uint64_t)i * 4, 4);
	say("pubgprobe: bl target %llx in %s: %08x %08x %08x %08x %08x %08x", target, pp_section_of(target, s),
	    w[0], w[1], w[2], w[3], w[4], w[5]);
	if ((w[0] & 0x9f000000) == 0x90000000 && (w[1] & 0xffc00000) == 0xf9400000) {
		int64_t imm = ((int64_t)(((w[0] >> 5) & 0x7ffff) << 2 | ((w[0] >> 29) & 3)) << 43) >> 31;
		uint64_t slot = (target & ~0xfffULL) + (uint64_t)imm + (((w[1] >> 10) & 0xfff) << 3);
		const struct segment_command_64 *ds = pp_seg_of(slot, mh);
		say("pubgprobe: stub: x%u = [%llx] (%s), then %08x", w[1] & 31, slot, ds ? pp_section_of(slot, ds) : "?", w[2]);
		pp_slot(mh, slot);
	}
}

/* (19:55) every symbol PUBG binds from libstdc++.6.dylib, and which of them libc++/libc++abi (what the shim re-exports) lack */
static void pp_stdcxx(const struct mach_header_64 *mh)
{
	const uint8_t *lc = (const uint8_t *)(mh + 1);
	int64_t n = 0;
	for (uint32_t i = 0; i < mh->ncmds; i++) {
		const struct load_command *c = (const struct load_command *)lc;
		if (c->cmd == LC_LOAD_DYLIB || c->cmd == LC_LOAD_WEAK_DYLIB || c->cmd == LC_REEXPORT_DYLIB || c->cmd == LC_LOAD_UPWARD_DYLIB) {
			n++;
			if (strstr((const char *)c + ((const struct dylib_command *)c)->dylib.name.offset, "libstdc++")) pp_list_lib = n;
		}
		lc += c->cmdsize;
	}
	if (pp_list_lib == 0) { say("pubgprobe: no libstdc++ among its libraries"); return; }
	pp_names = [NSMutableOrderedSet orderedSet];
	lc = (const uint8_t *)(mh + 1);
	for (uint32_t i = 0; i < mh->ncmds; i++) {
		const struct load_command *c = (const struct load_command *)lc;
		if (c->cmd == LC_DYLD_INFO || c->cmd == LC_DYLD_INFO_ONLY) {
			const struct dyld_info_command *d = (const void *)c;
			pp_binds(mh, pp_base + d->bind_off, pp_base + d->bind_off + d->bind_size, 0, "regular");
			pp_binds(mh, pp_base + d->lazy_bind_off, pp_base + d->lazy_bind_off + d->lazy_bind_size, 0, "lazy");
		}
		lc += c->cmdsize;
	}
	void *cxx = dlopen("/usr/lib/libc++.1.dylib", RTLD_NOW), *abi = dlopen("/usr/lib/libc++abi.dylib", RTLD_NOW);
	NSMutableArray *missing = [NSMutableArray array];
	for (NSString *s in pp_names) {
		const char *name = s.UTF8String + (s.UTF8String[0] == '_' ? 1 : 0);
		if ((cxx == NULL || dlsym(cxx, name) == NULL) && (abi == NULL || dlsym(abi, name) == NULL)) [missing addObject:s];
	}
	say("pubgprobe: libstdc++ (ordinal %lld): %lu symbols bound, %lu of them NOT in libc++/libc++abi", (long long)pp_list_lib,
	    (unsigned long)pp_names.count, (unsigned long)missing.count);
	NSUInteger k = 0;
	for (NSString *s in missing) {
		if (k++ >= 400) { say("pubgprobe: missing: ... (%lu more)", (unsigned long)(missing.count - 400)); break; }
		say("pubgprobe: missing: %s", s.UTF8String);
	}
	pp_list_lib = 0;
}

static void pubg_probe(void)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	NSString *exe = nil;
	for (NSString *c in [fm contentsOfDirectoryAtPath:APPS error:nil]) {
		NSString *dir = [APPS stringByAppendingPathComponent:c];
		for (NSString *a in [fm contentsOfDirectoryAtPath:dir error:nil]) {
			if (![a hasSuffix:@".app"]) continue;
			NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[dir stringByAppendingFormat:@"/%@/Info.plist", a]];
			if ([info[@"CFBundleIdentifier"] isEqual:@"com.tencent.ig"])
				exe = [dir stringByAppendingFormat:@"/%@/%@", a, info[@"CFBundleExecutable"]];
		}
	}
	if (exe == nil) { say("pubgprobe: PUBG is not installed"); return; }
	int fd = open(exe.fileSystemRepresentation, O_RDONLY);
	struct stat st;
	if (fd < 0 || fstat(fd, &st) != 0) { say("pubgprobe: %s: %s", exe.UTF8String, strerror(errno)); if (fd >= 0) close(fd); return; }
	const uint8_t *map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (map == MAP_FAILED) { say("pubgprobe: mmap: %s", strerror(errno)); return; }
	pp_base = map; pp_len = (size_t)st.st_size;
	uint32_t magic = *(const uint32_t *)map;
	if (magic == FAT_CIGAM || magic == FAT_MAGIC) {
		const struct fat_header *fh = (const void *)map;
		const struct fat_arch *fa = (const void *)(fh + 1);
		for (uint32_t i = 0; i < OSSwapBigToHostInt32(fh->nfat_arch); i++)
			if ((cpu_type_t)OSSwapBigToHostInt32(fa[i].cputype) == CPU_TYPE_ARM64) {
				pp_base = map + OSSwapBigToHostInt32(fa[i].offset);
				pp_len = OSSwapBigToHostInt32(fa[i].size);
			}
	}
	const struct mach_header_64 *mh = (const void *)pp_base;
	if (mh->magic != MH_MAGIC_64) { say("pubgprobe: not a 64-bit Mach-O (%x)", mh->magic); return; }
	uint64_t text = 0;
	const struct linkedit_data_command *cf = NULL;
	const uint8_t *lc = (const uint8_t *)(mh + 1);
	for (uint32_t i = 0; i < mh->ncmds; i++) {
		const struct load_command *c = (const struct load_command *)lc;
		if (c->cmd == LC_SEGMENT_64 && strncmp(((const struct segment_command_64 *)c)->segname, "__TEXT", 16) == 0)
			text = ((const struct segment_command_64 *)c)->vmaddr;
		if (c->cmd == LC_DYLD_CHAINED_FIXUPS) cf = (const void *)c;
		lc += c->cmdsize;
	}
	uint64_t call = text + 0x17ee97c;
	const struct segment_command_64 *s = pp_seg_of(call, mh);
	say("pubgprobe: %s: %lld bytes, cpusubtype %x, __TEXT at %llx, call at %llx in %s, chained fixups %s",
	    exe.lastPathComponent.UTF8String, (long long)st.st_size, mh->cpusubtype, text, call, s ? pp_section_of(call, s) : "?",
	    cf ? "yes" : "no");
	if (s == NULL) return;
	uint32_t w[52];
	uint64_t first = call - 48 * 4;
	for (int i = 0; i < 52; i++) {
		uint64_t a = first + (uint64_t)i * 4;
		memcpy(&w[i], pp_base + s->fileoff + (a - s->vmaddr), 4);
	}
	for (int i = 0; i < 52; i += 4)
		say("pubgprobe: code %llx: %08x %08x %08x %08x", first + (uint64_t)i * 4, w[i], w[i + 1], w[i + 2], w[i + 3]);
	/* ADRP xN, page ; LDR xM, [xN, #imm] (64-bit unsigned offset) */
	for (int i = 0; i < 51; i++) {
		uint32_t a = w[i];
		if ((a & 0x9f000000) != 0x90000000) continue;
		uint32_t rd = a & 31;
		int64_t imm = ((int64_t)(((a >> 5) & 0x7ffff) << 2 | ((a >> 29) & 3)) << 43) >> 31;
		uint64_t page = ((first + (uint64_t)i * 4) & ~0xfffULL) + (uint64_t)imm;
		for (int j = i + 1; j < 52 && j <= i + 4; j++) {
			uint32_t b = w[j];
			if ((b & 0xffc00000) == 0xf9400000 && ((b >> 5) & 31) == rd) {
				uint64_t slot = page + (((b >> 10) & 0xfff) << 3);
				const struct segment_command_64 *ds = pp_seg_of(slot, mh);
				say("pubgprobe: at %llx: x%u = [%llx] (%s)", first + (uint64_t)j * 4, b & 31, slot, ds ? pp_section_of(slot, ds) : "?");
				if (cf && ds) pp_fixup(mh, cf, slot);
				break;
			}
		}
	}
	/* the call itself: BL imm26 */
	uint32_t bl = w[48];
	if ((bl & 0xfc000000) == 0x94000000) {
		int64_t off = ((int64_t)(bl & 0x3ffffff) << 38) >> 36;
		pp_follow(mh, call + (uint64_t)off);
	} else {
		say("pubgprobe: the call is %08x, not a BL", bl);
	}
	pp_stdcxx(mh);
	say("pubgprobe: done");
}

/*
 * (2026-12-07 20:40) owner: no stale files from the failed Fortnite installs. Deleted, once per boot, 60 s in (after SpringBoard):
 *  - /var/tmp/hakios-quarantine (only quarantine() fills it: Fortnite's bundle containers, never registered);
 *  - a Fortnite bundle container still in APPS that remember()'s list does not have (never registered);
 *  - Fortnite's data containers (metadata identifier com.epicgames.FortniteGame) when it is not registered;
 *  - /var/tmp/hakios-store, /var/tmp/installerd-<pid> and installerd-out-* of earlier runs (download/unpack leftovers).
 * Each with its size: "cleanup: ...".
 */
static unsigned long long du(NSString *path)
{
	unsigned long long n = 0;
	struct stat st;
	if (lstat(path.fileSystemRepresentation, &st) != 0) return 0;
	if (!S_ISDIR(st.st_mode)) return (unsigned long long)st.st_blocks * 512;
	NSDirectoryEnumerator *en = [[NSFileManager defaultManager] enumeratorAtPath:path];
	for (NSString *f in en) {
		if (lstat([path stringByAppendingPathComponent:f].fileSystemRepresentation, &st) == 0) n += (unsigned long long)st.st_blocks * 512;
	}
	return n;
}

static unsigned long long cleanup_one(NSString *path, const char *why)
{
	unsigned long long n = du(path);
	NSError *e = nil;
	BOOL ok = [[NSFileManager defaultManager] removeItemAtPath:path error:&e];
	say("cleanup: %s %s (%llu MB, %s)", ok ? "deleted" : "NOT deleted:", path.UTF8String, n >> 20,
	    ok ? why : e.localizedDescription.UTF8String);
	return ok ? n : 0;
}

static void cleanup_stale(void)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	NSString *fort = @"com.epicgames.FortniteGame";
	BOOL registered = [[NSDictionary dictionaryWithContentsOfFile:LIST][@"Apps"] containsObject:fort];
	unsigned long long freed = 0;
	if ([fm fileExistsAtPath:@"/var/tmp/hakios-quarantine"])
		freed += cleanup_one(@"/var/tmp/hakios-quarantine", "Fortnite's never-registered bundle");
	if (!registered) {
		for (NSString *c in [fm contentsOfDirectoryAtPath:APPS error:nil]) {
			NSString *dir = [APPS stringByAppendingPathComponent:c];
			for (NSString *n in [fm contentsOfDirectoryAtPath:dir error:nil]) {
				if (![n hasSuffix:@".app"]) continue;
				NSString *bid = [NSDictionary dictionaryWithContentsOfFile:[[dir stringByAppendingPathComponent:n]
				    stringByAppendingPathComponent:@"Info.plist"]][@"CFBundleIdentifier"];
				if ([bid isEqual:fort]) freed += cleanup_one(dir, "Fortnite bundle, not registered");
			}
		}
		NSString *data = @"/var/mobile/Containers/Data/Application";
		for (NSString *c in [fm contentsOfDirectoryAtPath:data error:nil]) {
			NSString *dir = [data stringByAppendingPathComponent:c];
			NSDictionary *m = [NSDictionary dictionaryWithContentsOfFile:
			    [dir stringByAppendingPathComponent:@".com.apple.mobile_container_manager.metadata.plist"]];
			if ([m[@"MCMMetadataIdentifier"] isEqual:fort]) freed += cleanup_one(dir, "Fortnite data, not registered");
		}
	}
	if ([fm fileExistsAtPath:STORE_TMP]) freed += cleanup_one(STORE_TMP, "store download leftovers");
	NSString *mine = [NSString stringWithFormat:@"installerd-%d", getpid()];
	for (NSString *t in [fm contentsOfDirectoryAtPath:@"/var/tmp" error:nil]) {
		if ([t hasPrefix:@"installerd-link-"]) continue;
		if (([t hasPrefix:@"installerd-"] && ![t hasPrefix:mine]))
			freed += cleanup_one([@"/var/tmp" stringByAppendingPathComponent:t], "an earlier run's unpack/output");
	}
	NSDictionary *fs = [fm attributesOfFileSystemForPath:@"/var" error:nil];
	say("cleanup: %llu MB freed; /var now has %llu MB free", freed >> 20, [fs[NSFileSystemFreeSize] unsignedLongLongValue] >> 20);
}

static int serve(void)
{
	signal(SIGPIPE, SIG_IGN);
	/* (20:40) pubg_probe() done (all201-203): the gap was 28 old-libstdc++ functions, now in /hakios/lib/libstdc++.6.dylib */
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		@autoreleasepool { cleanup_stale(); }
	});
	m2v_owner();
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 35 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		@autoreleasepool {
			register_jb_apps_boot();
			watch_jb_apps();
		}
	});
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 45 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		@autoreleasepool { perms_fix(); }
	});
	lsd_watchdog();
	ls_journal();
	quarantine();
	/* (16:20) once a boot, 3 minutes in (lsd's database up): a quarantined app back and registered without Extensions/ */
	/*
	 * (16:35) in a thread of this process, not a forked child: every boot whose installerd forked at start (all185-189, 191)
	 * stayed at the Apple logo -- SpringBoard up and idle, ~175 processes -- and all190, the one without the fork, started
	 */
	/* (16:55) OFF: lsd stopped itself on Fortnite even without Extensions/ -- 3 minutes into every boot. Fortnite parked. */
	if ((0)) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 180 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
			@autoreleasepool { reregister(); }
		});
	}
	unlink(SOCKET_PATH);
	int ls = socket(AF_UNIX, SOCK_STREAM, 0);
	struct sockaddr_un a;
	memset(&a, 0, sizeof a);
	a.sun_family = AF_UNIX;
	strlcpy(a.sun_path, SOCKET_PATH, sizeof a.sun_path);
	if (ls < 0 || bind(ls, (struct sockaddr *)&a, sizeof a) != 0 || listen(ls, 4) != 0) {
		say("socket %s: %s", SOCKET_PATH, strerror(errno));
		return 1;
	}
	chmod(SOCKET_PATH, 0666);       /* SpringBoard runs as mobile; who may ask is checked per request */
	say("ready (%s)", SOCKET_PATH);
	for (;;) {
		int s = accept(ls, NULL, NULL);
		if (s < 0) {
			if (errno == EINTR) continue;
			sleep(1);
			continue;
		}
		if (from_springboard(s)) {
			@autoreleasepool { serve_one(s); }
		}
		close(s);
	}
}

int main(int argc, char **argv)
{
	@autoreleasepool {
		setvbuf(stdout, NULL, _IOLBF, 0);
		if (argc == 2 && strcmp(argv[1], "serve") == 0) return serve();
		if (argc == 3 && strcmp(argv[1], "install") == 0) return install([NSString stringWithUTF8String:argv[2]]);
		if (argc >= 3 && strcmp(argv[1], "get") == 0)
			return get_app(@(argv[2]), argc >= 4 ? atoll(argv[3]) : 0);
		if (argc == 2 && strcmp(argv[1], "reregister") == 0) return reregister();
		if (argc == 3 && strcmp(argv[1], "register-app") == 0) return register_system_app(@(argv[2]), YES);
		if (argc == 2 && strcmp(argv[1], "account") == 0) return account();
		if (argc == 2 && strcmp(argv[1], "login") == 0) return login();
		fprintf(stderr, "usage: installerd serve | install FILE.ipa | get BUNDLEID [SIZE] | account | login (stdin)\n");
		return 2;
	}
}

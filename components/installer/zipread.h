/*
 * zipread.h (Enable Installer, 2026-11-21): reading single files out of an IPA (a zip) without unpacking it, for the
 * worker (installerd.m: the bundle id) and the SpringBoard picker (Tweak.x: name, version, icon). Central directory,
 * ZIP64 too; stored or deflated entries. Shared as static functions: each side compiles its own copy.
 */
#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

static uint16_t zr_le16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t zr_le32(const uint8_t *p) { return zr_le16(p) | (uint32_t)zr_le16(p + 2) << 16; }
static uint64_t zr_le64(const uint8_t *p) { return zr_le32(p) | (uint64_t)zr_le32(p + 4) << 32; }

/* the files of the zip at `path` that `want` takes (name, uncompressed size), at most `max` of them: name -> contents */
static NSDictionary *zip_read(NSString *path, BOOL (^want)(NSString *name, uint64_t size), NSUInteger max)
{
	NSMutableDictionary *out = [NSMutableDictionary dictionary];
	int fd = open(path.fileSystemRepresentation, O_RDONLY);
	if (fd < 0) return out;
	struct stat st;
	if (fstat(fd, &st) != 0 || st.st_size < 22) { close(fd); return out; }
	size_t size = (size_t)st.st_size;
	const uint8_t *z = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (z == MAP_FAILED) return out;
	long eocd = -1;
	for (long i = (long)size - 22; i >= 0 && i >= (long)size - 22 - 65535; i--) {
		if (zr_le32(z + i) == 0x06054b50) { eocd = i; break; }
	}
	if (eocd >= 0) {
		uint64_t count = zr_le16(z + eocd + 10), cd = zr_le32(z + eocd + 16);
		if ((cd == 0xffffffff || count == 0xffff) && eocd >= 20 && zr_le32(z + eocd - 20) == 0x07064b50) {
			uint64_t z64 = zr_le64(z + eocd - 20 + 8);
			if (z64 + 56 <= size && zr_le32(z + z64) == 0x06064b50) {
				count = zr_le64(z + z64 + 32);
				cd = zr_le64(z + z64 + 48);
			}
		}
		uint64_t p = cd;
		for (uint64_t n = 0; n < count && p + 46 <= size && zr_le32(z + p) == 0x02014b50 && out.count < max; n++) {
			uint16_t method = zr_le16(z + p + 10), nlen = zr_le16(z + p + 28), xlen = zr_le16(z + p + 30), clen = zr_le16(z + p + 32);
			uint64_t csize = zr_le32(z + p + 20), usize = zr_le32(z + p + 24), local = zr_le32(z + p + 42);
			if (p + 46 + nlen + xlen > size) break;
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
			if (name && usize < (64 << 20) && local + 30 <= size && want(name, usize)) {
				uint64_t data = local + 30 + zr_le16(z + local + 26) + zr_le16(z + local + 28);
				if (data + csize <= size) {
					NSMutableData *d = [NSMutableData dataWithLength:(NSUInteger)usize];
					BOOL ok = NO;
					if (method == 0 && csize == usize) {
						memcpy(d.mutableBytes, z + data, (size_t)usize);
						ok = YES;
					} else if (method == 8) {
						z_stream s;
						memset(&s, 0, sizeof s);
						if (inflateInit2(&s, -15) == Z_OK) {
							s.next_in = (Bytef *)(z + data);
							s.avail_in = (uInt)csize;
							s.next_out = d.mutableBytes;
							s.avail_out = (uInt)usize;
							int r = inflate(&s, Z_FINISH);
							ok = (r == Z_STREAM_END || r == Z_OK) && s.total_out == usize;
							inflateEnd(&s);
						}
					}
					if (ok) out[name] = d;
				}
			}
			p += 46 + nlen + xlen + clen;
		}
	}
	munmap((void *)z, size);
	return out;
}

/* Payload/NAME.app/FILE (directly in the app bundle): FILE, else nil */
static NSString *zip_app_file(NSString *name)
{
	NSArray *parts = [name componentsSeparatedByString:@"/"];
	if (parts.count == 3 && [parts[0] isEqualToString:@"Payload"] && [parts[1] hasSuffix:@".app"]) return parts[2];
	return nil;
}

/* the app's Info.plist */
static NSDictionary *ipa_info(NSString *path)
{
	NSDictionary *f = zip_read(path, ^BOOL(NSString *n, uint64_t s) {
		return [zip_app_file(n) isEqualToString:@"Info.plist"];
	}, 1);
	NSData *d = f.allValues.firstObject;
	id p = d ? [NSPropertyListSerialization propertyListWithData:d options:0 format:NULL error:nil] : nil;
	return [p isKindOfClass:[NSDictionary class]] ? p : nil;
}

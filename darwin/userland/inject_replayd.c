/*
 * Screen recording software encoder glue for replayd (/usr/libexec/replayd).
 *
 * iOS's replayd encodes screen recordings via AVAssetWriter / VideoToolbox, which expects
 * Apple's hardware H.264/HEVC encoder (AppleAVE2). On Snapdragon hardware without AppleAVE2,
 * replayd runs the recording timer to completion but fails to encode and save the file.
 *
 * Mirrors components/camera/src/inject_capture.c:
 *   1. Registers VCPHEVC.videocodec's software encoder (HEVCVideoEncoder_CreateInstance) for 'hvc1'
 *      (and VCPH264 if present for 'avc1').
 *   2. Hooks AVAssetWriterInput init methods to redirect 'avc1' video settings to 'hvc1' when no
 *      H.264 encoder is registered, stripping H.264-only ProfileLevel and enabling low-latency
 *      real-time software HEVC properties (AllowFrameReordering=false, RealTime=true,
 *      MaxKeyFrameInterval=30, MaxFrameDelayCount=1) so encoding keeps up without timing out.
 *   3. Logs AVAssetWriter finish status/error for silicon verification.
 */

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOKit/IOKitLib.h>
#include <IOSurface/IOSurfaceRef.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int console_fd = -1;
static bool hevc_registered = false;
static bool h264_registered = false;
static bool paravirt_h264 = false;

static void
say(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	int n;

	if (console_fd < 0) {
		console_fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	}
	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n <= 0) {
		return;
	}
	if (n >= (int)sizeof(buf)) {
		n = (int)sizeof(buf) - 1;
	}
	if (console_fd >= 0) {
		(void)write(console_fd, buf, (size_t)n);
	} else {
		(void)write(STDERR_FILENO, buf, (size_t)n);
	}
}

static void
register_software_encoders(void)
{
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
	int (*register_encoder)(uint32_t, CFDictionaryRef, void *) =
	    vt != NULL ? (int (*)(uint32_t, CFDictionaryRef, void *))dlsym(vt, "VTRegisterVideoEncoderWithInfo") : NULL;
	CFStringRef *id_key = vt != NULL ? (CFStringRef *)dlsym(vt, "kVTVideoEncoderList_EncoderID") : NULL;
	CFStringRef *name_key = vt != NULL ? (CFStringRef *)dlsym(vt, "kVTVideoEncoderList_EncoderName") : NULL;
	CFStringRef *hw_key = vt != NULL ? (CFStringRef *)dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated") : NULL;

	if (register_encoder == NULL || id_key == NULL || name_key == NULL || hw_key == NULL) {
		say("hakios: replayd: VideoToolbox registration symbols unavailable\n");
		return;
	}

	void *hevc_codec = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_NOW | RTLD_LOCAL);
	void *hevc_create = hevc_codec != NULL ? dlsym(hevc_codec, "HEVCVideoEncoder_CreateInstance") : NULL;
	if (hevc_create != NULL) {
		const void *keys[] = { *id_key, *name_key, *hw_key };
		const void *vals[] = {
			CFSTR("com.apple.videotoolbox.videoencoder.hevc.vcp"),
			CFSTR("HEVC (VCPHEVC, software)"),
			kCFBooleanFalse,
		};
		CFDictionaryRef info = CFDictionaryCreate(NULL, keys, vals, 3,
		    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		if (info != NULL) {
			int st = register_encoder('hvc1', info, hevc_create);
			CFRelease(info);
			hevc_registered = (st == 0);
			say("hakios: replayd: software HEVC encoder registered for 'hvc1' (%d)\n", st);
		}
	} else {
		say("hakios: replayd: VCPHEVC HEVCVideoEncoder_CreateInstance not found\n");
	}

	void *h264_codec = dlopen("/System/Library/VideoCodecs/VCPH264.videocodec", RTLD_NOW | RTLD_LOCAL);
	void *h264_create = h264_codec != NULL ? dlsym(h264_codec, "H264VideoEncoder_CreateInstance") : NULL;
	if (h264_create != NULL) {
		const void *keys[] = { *id_key, *name_key, *hw_key };
		const void *vals[] = {
			CFSTR("com.apple.videotoolbox.videoencoder.h264.vcp"),
			CFSTR("H.264 (VCPH264, software)"),
			kCFBooleanFalse,
		};
		CFDictionaryRef info = CFDictionaryCreate(NULL, keys, vals, 3,
		    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		if (info != NULL) {
			int st = register_encoder('avc1', info, h264_create);
			CFRelease(info);
			h264_registered = (st == 0);
			say("hakios: replayd: software H.264 encoder registered for 'avc1' (%d)\n", st);
		}
	}
}

static bool
is_video_media_type(id media_type)
{
	if (media_type == nil || CFGetTypeID((CFTypeRef)media_type) != CFStringGetTypeID()) {
		return false;
	}
	return CFEqual((CFStringRef)media_type, CFSTR("vide"));
}

static CFDictionaryRef
adjust_video_settings(CFDictionaryRef asked)
{
	if (asked == NULL || CFGetTypeID(asked) != CFDictionaryGetTypeID()) {
		return NULL;
	}
	CFTypeRef codec = CFDictionaryGetValue(asked, CFSTR("AVVideoCodecKey"));
	bool is_h264 = (codec != NULL && CFGetTypeID(codec) == CFStringGetTypeID() &&
	    CFEqual(codec, CFSTR("avc1")));
	bool is_hevc = (codec != NULL && CFGetTypeID(codec) == CFStringGetTypeID() &&
	    CFEqual(codec, CFSTR("hvc1")));

	if (!is_h264 && !is_hevc) {
		return NULL;
	}

	/*
	 * When libhakios-videoenc.dylib (OpenH264 paravirtual H.264 encoder) is loaded first and
	 * active, keep 'avc1' and steer 'hvc1' -> 'avc1' (unless /private/var/tmp/replayd-hevc is
	 * present), matching components/camera/src/inject_capture.c.
	 */
	bool want_paravirt = paravirt_h264 && access("/private/var/tmp/replayd-hevc", F_OK) != 0;
	if (!want_paravirt && !hevc_registered) {
		return NULL;
	}

	CFMutableDictionaryRef settings = CFDictionaryCreateMutableCopy(NULL, 0, asked);
	if (settings == NULL) {
		return NULL;
	}
	bool switched_to_hevc = false;
	bool switched_to_h264 = false;
	if (want_paravirt) {
		if (is_hevc) {
			CFDictionarySetValue(settings, CFSTR("AVVideoCodecKey"), CFSTR("avc1"));
			switched_to_h264 = true;
		}
	} else if (is_h264 && !h264_registered) {
		CFDictionarySetValue(settings, CFSTR("AVVideoCodecKey"), CFSTR("hvc1"));
		switched_to_hevc = true;
	}

	CFTypeRef inner = CFDictionaryGetValue(asked, CFSTR("AVVideoCompressionPropertiesKey"));
	CFMutableDictionaryRef props = (inner != NULL && CFGetTypeID(inner) == CFDictionaryGetTypeID())
	    ? CFDictionaryCreateMutableCopy(NULL, 0, inner)
	    : CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	if (props != NULL) {
		int32_t gop = 30, delay = 1;
		CFNumberRef n_gop = CFNumberCreate(NULL, kCFNumberSInt32Type, &gop);
		CFNumberRef n_delay = CFNumberCreate(NULL, kCFNumberSInt32Type, &delay);

		if (switched_to_hevc) {
			/* Remove H.264-specific ProfileLevel / H264EntropyMode keys so VCPHEVC accepts the config. */
			CFDictionaryRemoveValue(props, CFSTR("ProfileLevel"));
			CFDictionaryRemoveValue(props, CFSTR("H264EntropyMode"));
		} else if (switched_to_h264 && CFDictionaryContainsKey(props, CFSTR("ProfileLevel"))) {
			CFDictionarySetValue(props, CFSTR("ProfileLevel"), CFSTR("H264_High_AutoLevel"));
		}
		CFDictionarySetValue(props, CFSTR("AllowFrameReordering"), kCFBooleanFalse);
		CFDictionarySetValue(props, CFSTR("RealTime"), kCFBooleanTrue);
		if (n_gop != NULL) {
			CFDictionarySetValue(props, CFSTR("MaxKeyFrameInterval"), n_gop);
			CFRelease(n_gop);
		}
		if (n_delay != NULL) {
			if (!want_paravirt) {
				CFDictionarySetValue(props, CFSTR("MaxFrameDelayCount"), n_delay);
			}
			CFRelease(n_delay);
		}
		CFDictionarySetValue(settings, CFSTR("AVVideoCompressionPropertiesKey"), props);
		CFRelease(props);
	}
	say("hakios: replayd: AVAssetWriterInput video settings %s (RealTime=1, AllowFrameReordering=0)\n",
	    switched_to_h264 ? "hvc1 -> avc1 (openh264)" :
	    switched_to_hevc ? "avc1 -> hvc1 (VCPHEVC)" :
	    want_paravirt ? "avc1 tuned (openh264)" : "hvc1 tuned");
	return settings;
}

typedef id (*init3_fn)(id, SEL, id, id, void *);
typedef id (*init2_fn)(id, SEL, id, id);
typedef void (*finish_fn)(id, SEL, id);

static init3_fn orig_init3;
static init2_fn orig_init2;
static finish_fn orig_finish;

typedef id (*writer_init_fn)(id, SEL, id, id, id *);
typedef signed char (*bool0_fn)(id, SEL);
typedef signed char (*append_fn)(id, SEL, void *);
typedef void (*void0_fn)(id, SEL);
typedef void (*void1_fn)(id, SEL, id);

static writer_init_fn orig_writer_init;
static bool0_fn orig_start_writing;
static void0_fn orig_cancel_writing;
static append_fn orig_append_sb;
static void1_fn orig_rp_start;
static void1_fn orig_rp_finish;
typedef void (*fig_recv_fn)(id, SEL, id, void *, uint64_t);
typedef void (*fig_fail_fn)(id, SEL, id, int32_t);

static void0_fn orig_fig_start;
static void0_fn orig_fig_stop;
static void1_fn orig_add_input;
static fig_recv_fn orig_fig_recv;
static fig_fail_fn orig_fig_fail;
static void1_fn orig_fig_preempt;
static void1_fn orig_fig_reset;
static bool g_delegate_hooked;
static unsigned g_append_count;
static unsigned g_fig_frames;

static void
media_type_str(id media_type, char out[32])
{
	out[0] = '?';
	out[1] = '\0';
	if (media_type != nil && CFGetTypeID((CFTypeRef)media_type) == CFStringGetTypeID()) {
		(void)CFStringGetCString((CFStringRef)media_type, out, 32, kCFStringEncodingUTF8);
	}
}

static id
hook_init3(id self, SEL sel, id media_type, id output_settings, void *format_hint)
{
	char mt[32];
	const bool is_vid = is_video_media_type(media_type);
	media_type_str(media_type, mt);
	CFDictionaryRef adj = is_vid
	    ? adjust_video_settings((CFDictionaryRef)output_settings) : NULL;
	id res = orig_init3(self, sel, media_type, adj != NULL ? (id)adj : output_settings, format_hint);
	say("hakios: replayd: AVAssetWriterInput init3 media=%s settings=%s ok=%d\n",
	    mt, output_settings != NULL ? "set" : "nil", res != nil ? 1 : 0);
	if (adj != NULL) {
		CFRelease(adj);
	}
	return res;
}

static id
hook_init2(id self, SEL sel, id media_type, id output_settings)
{
	char mt[32];
	const bool is_vid = is_video_media_type(media_type);
	media_type_str(media_type, mt);
	CFDictionaryRef adj = is_vid
	    ? adjust_video_settings((CFDictionaryRef)output_settings) : NULL;
	id res = orig_init2(self, sel, media_type, adj != NULL ? (id)adj : output_settings);
	say("hakios: replayd: AVAssetWriterInput init2 media=%s settings=%s ok=%d\n",
	    mt, output_settings != NULL ? "set" : "nil", res != nil ? 1 : 0);
	if (adj != NULL) {
		CFRelease(adj);
	}
	return res;
}

static void
hook_add_input(id self, SEL sel, id input)
{
	char mt[32] = "?";
	if (input != nil) {
		id (*get_obj)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
		id m = get_obj(input, sel_registerName("mediaType"));
		media_type_str(m, mt);
	}
	say("hakios: replayd: AVAssetWriter addInput media=%s\n", mt);
	orig_add_input(self, sel, input);
}

static id
hook_writer_init(id self, SEL sel, id url, id file_type, id *err)
{
	id res = orig_writer_init(self, sel, url, file_type, err);
	char ft[64] = "";
	if (file_type != NULL && CFGetTypeID((CFTypeRef)file_type) == CFStringGetTypeID()) {
		CFStringGetCString((CFStringRef)file_type, ft, sizeof(ft), kCFStringEncodingUTF8);
	}
	say("hakios: replayd: AVAssetWriter init fileType=%s ok=%d err=%p\n",
	    ft[0] ? ft : "?", res != NULL ? 1 : 0, (err != NULL) ? *err : NULL);
	return res;
}

static signed char
hook_start_writing(id self, SEL sel)
{
	signed char ok = orig_start_writing(self, sel);
	long (*get_status)(id, SEL) = (long (*)(id, SEL))objc_msgSend;
	id (*get_obj)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	long st = get_status(self, sel_registerName("status"));
	id err = get_obj(self, sel_registerName("error"));
	say("hakios: replayd: AVAssetWriter startWriting ok=%d status=%ld err=%p\n", (int)ok, st, err);
	return ok;
}

static void
hook_cancel_writing(id self, SEL sel)
{
	say("hakios: replayd: AVAssetWriter cancelWriting (appended=%u)\n", g_append_count);
	orig_cancel_writing(self, sel);
}

static signed char
hook_append_sb(id self, SEL sel, void *sb)
{
	signed char ok = orig_append_sb(self, sel, sb);
	unsigned n = __atomic_add_fetch(&g_append_count, 1, __ATOMIC_RELAXED);
	if (n <= 3 || (n % 120) == 0 || !ok) {
		say("hakios: replayd: AVAssetWriterInput appendSampleBuffer #%u ok=%d\n", n, (int)ok);
	}
	return ok;
}

static void
hook_rp_start(id self, SEL sel, id handler)
{
	say("hakios: replayd: RPMovieWriter startWritingHandler\n");
	orig_rp_start(self, sel, handler);
}

static void
hook_rp_finish(id self, SEL sel, id handler)
{
	say("hakios: replayd: RPMovieWriter finishWritingWithHandler (appended=%u)\n", g_append_count);
	orig_rp_finish(self, sel, handler);
}

static void
hook_fig_recv(id self, SEL sel, id ctrl, void *sb, uint64_t flags)
{
	unsigned n = __atomic_add_fetch(&g_fig_frames, 1, __ATOMIC_RELAXED);
	if (n <= 3 || (n % 120) == 0) {
		say("hakios: replayd: FigScreenCapture didReceiveSampleBuffer #%u sb=%p flags=%#llx\n",
		    n, sb, (unsigned long long)flags);
	}
	orig_fig_recv(self, sel, ctrl, sb, flags);
}

static void
hook_fig_fail(id self, SEL sel, id ctrl, int32_t status)
{
	say("hakios: replayd: FigScreenCapture didFailWithStatus=%d (frames=%u appended=%u)\n",
	    status, g_fig_frames, g_append_count);
	orig_fig_fail(self, sel, ctrl, status);
}

static void
hook_fig_preempt(id self, SEL sel, id ctrl)
{
	say("hakios: replayd: FigScreenCapture wasPreempted (frames=%u)\n", g_fig_frames);
	orig_fig_preempt(self, sel, ctrl);
}

static void
hook_fig_reset(id self, SEL sel, id ctrl)
{
	say("hakios: replayd: FigScreenCapture mediaServicesWereReset (frames=%u)\n", g_fig_frames);
	orig_fig_reset(self, sel, ctrl);
}

static void
hook_fig_delegate_once(id ctrl)
{
	if (g_delegate_hooked || ctrl == nil) {
		return;
	}
	id (*get_obj)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	id del = get_obj(ctrl, sel_registerName("delegate"));
	if (del == nil) {
		say("hakios: replayd: FigScreenCaptureController delegate=nil\n");
		return;
	}
	Class dcls = object_getClass(del);
	g_delegate_hooked = true;
	Method m;
	m = class_getInstanceMethod(dcls, sel_registerName("screenCaptureController:didReceiveSampleBuffer:transformFlags:"));
	if (m != NULL) orig_fig_recv = (fig_recv_fn)method_setImplementation(m, (IMP)hook_fig_recv);
	m = class_getInstanceMethod(dcls, sel_registerName("screenCaptureController:didFailWithStatus:"));
	if (m != NULL) orig_fig_fail = (fig_fail_fn)method_setImplementation(m, (IMP)hook_fig_fail);
	m = class_getInstanceMethod(dcls, sel_registerName("screenCaptureControllerWasPreempted:"));
	if (m != NULL) orig_fig_preempt = (void1_fn)method_setImplementation(m, (IMP)hook_fig_preempt);
	m = class_getInstanceMethod(dcls, sel_registerName("screenCaptureControllerMediaServicesWereReset:"));
	if (m != NULL) orig_fig_reset = (void1_fn)method_setImplementation(m, (IMP)hook_fig_reset);
	say("hakios: replayd: FigScreenCapture delegate=%s hooks=%d%d%d%d\n",
	    class_getName(dcls), orig_fig_recv != NULL ? 1 : 0, orig_fig_fail != NULL ? 1 : 0,
	    orig_fig_preempt != NULL ? 1 : 0, orig_fig_reset != NULL ? 1 : 0);
}

#define HAKIOS_FB_COPY_DISPLAYED_FRAME 127u

static dispatch_queue_t g_cap_queue;
static dispatch_source_t g_cap_timer;
static io_connect_t g_fb_conn;
static CVPixelBufferRef g_cap_pb[2];
static uint32_t g_cap_sid[2];
static CMFormatDescriptionRef g_cap_fmt[2];
static unsigned g_cap_idx;
static bool g_cap_running;
static id g_cap_ctrl;
static id g_cap_delegate;

static io_connect_t
open_framebuffer_client(void)
{
	static const char *const names[] = { "AppleCLCD2", "IOMobileFramebuffer" };
	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching(names[i]));
		if (svc == 0) {
			continue;
		}
		io_connect_t conn = 0;
		kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
		IOObjectRelease(svc);
		if (kr == KERN_SUCCESS && conn != 0) {
			return conn;
		}
	}
	return 0;
}

static void
capture_cleanup_locked(void)
{
	g_cap_running = false;
	if (g_cap_timer != NULL) {
		dispatch_source_cancel(g_cap_timer);
		dispatch_release(g_cap_timer);
		g_cap_timer = NULL;
	}
	for (int i = 0; i < 2; i++) {
		if (g_cap_fmt[i] != NULL) {
			CFRelease(g_cap_fmt[i]);
			g_cap_fmt[i] = NULL;
		}
		if (g_cap_pb[i] != NULL) {
			CVPixelBufferRelease(g_cap_pb[i]);
			g_cap_pb[i] = NULL;
		}
		g_cap_sid[i] = 0;
	}
	if (g_fb_conn != 0) {
		IOServiceClose(g_fb_conn);
		g_fb_conn = 0;
	}
	if (g_cap_ctrl != nil) {
		((void (*)(id, SEL))objc_msgSend)(g_cap_ctrl, sel_registerName("release"));
		g_cap_ctrl = nil;
	}
	if (g_cap_delegate != nil) {
		((void (*)(id, SEL))objc_msgSend)(g_cap_delegate, sel_registerName("release"));
		g_cap_delegate = nil;
	}
}

static void
capture_tick(void)
{
	if (!g_cap_running || g_fb_conn == 0 || g_cap_delegate == nil) {
		return;
	}
	unsigned idx = g_cap_idx++ & 1u;
	CVPixelBufferRef pb = g_cap_pb[idx];
	uint32_t sid = g_cap_sid[idx];
	CMFormatDescriptionRef fmt = g_cap_fmt[idx];
	if (pb == NULL || sid == 0 || fmt == NULL) {
		return;
	}

	uint64_t in_sid = sid;
	uint64_t out[3] = { 0, 0, 0 };
	uint32_t out_cnt = 3;
	kern_return_t kr = IOConnectCallScalarMethod(g_fb_conn, HAKIOS_FB_COPY_DISPLAYED_FRAME,
	    &in_sid, 1, out, &out_cnt);
	if (kr != KERN_SUCCESS) {
		static unsigned fail_cnt;
		if (++fail_cnt <= 5) {
			say("hakios: replayd: copyDisplayedFrame failed kr=%#x\n", (unsigned)kr);
		}
		return;
	}

	CMSampleTimingInfo timing;
	timing.duration = CMTimeMake(1, 30);
	timing.presentationTimeStamp = CMClockGetTime(CMClockGetHostTimeClock());
	timing.decodeTimeStamp = kCMTimeInvalid;

	CMSampleBufferRef sb = NULL;
	OSStatus st = CMSampleBufferCreateReadyWithImageBuffer(kCFAllocatorDefault, pb, fmt, &timing, &sb);
	if (st != 0 || sb == NULL) {
		say("hakios: replayd: CMSampleBufferCreateReadyWithImageBuffer failed st=%d\n", (int)st);
		return;
	}

	SEL recv_sel = sel_registerName("screenCaptureController:didReceiveSampleBuffer:transformFlags:");
	if (orig_fig_recv != NULL) {
		hook_fig_recv(g_cap_delegate, recv_sel, g_cap_ctrl, sb, 0);
	} else {
		((fig_recv_fn)objc_msgSend)(g_cap_delegate, recv_sel, g_cap_ctrl, sb, 0);
	}
	CFRelease(sb);
}

static bool
hakios_capture_start(id ctrl)
{
	if (g_cap_queue == NULL) {
		g_cap_queue = dispatch_queue_create("hakios.replayd.capture", DISPATCH_QUEUE_SERIAL);
	}
	id (*get_obj)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	id del = get_obj(ctrl, sel_registerName("delegate"));
	if (del == nil) {
		say("hakios: replayd: live capture aborted (delegate=nil)\n");
		return false;
	}

	__block bool ok = false;
	dispatch_sync(g_cap_queue, ^{
		capture_cleanup_locked();
		g_fb_conn = open_framebuffer_client();
		if (g_fb_conn == 0) {
			say("hakios: replayd: failed to open AppleCLCD2/IOMobileFramebuffer\n");
			return;
		}

		uint64_t query_in = 0;
		uint64_t out[3] = { 0, 0, 0 };
		uint32_t out_cnt = 3;
		kern_return_t kr = IOConnectCallScalarMethod(g_fb_conn, HAKIOS_FB_COPY_DISPLAYED_FRAME,
		    &query_in, 1, out, &out_cnt);
		uint32_t fb_w = (kr == KERN_SUCCESS && out[0] > 0) ? (uint32_t)out[0] : 610;
		uint32_t fb_h = (kr == KERN_SUCCESS && out[1] > 0) ? (uint32_t)out[1] : 1356;

		/* Cap width <= 720 and align to 16px so software H.264 encodes cleanly at 30 fps. */
		uint32_t cap_w = fb_w;
		uint32_t cap_h = fb_h;
		if (cap_w > 720u) {
			cap_h = (uint32_t)(((uint64_t)fb_h * 720u) / fb_w);
			cap_w = 720u;
		}
		cap_w = (cap_w + 8u) & ~15u;
		cap_h = (cap_h + 8u) & ~15u;
		if (cap_w < 64u) cap_w = 64u;
		if (cap_h < 64u) cap_h = 64u;

		CFDictionaryRef empty_iosurf = CFDictionaryCreate(kCFAllocatorDefault, NULL, NULL, 0,
		    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		const void *pb_keys[] = { kCVPixelBufferIOSurfacePropertiesKey };
		const void *pb_vals[] = { empty_iosurf };
		CFDictionaryRef pb_attrs = CFDictionaryCreate(kCFAllocatorDefault, pb_keys, pb_vals, 1,
		    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

		for (int i = 0; i < 2; i++) {
			CVReturn cvr = CVPixelBufferCreate(kCFAllocatorDefault, cap_w, cap_h,
			    kCVPixelFormatType_32BGRA, pb_attrs, &g_cap_pb[i]);
			if (cvr != kCVReturnSuccess || g_cap_pb[i] == NULL) {
				say("hakios: replayd: CVPixelBufferCreate[%d] failed (%d)\n", i, (int)cvr);
				CFRelease(pb_attrs);
				CFRelease(empty_iosurf);
				capture_cleanup_locked();
				return;
			}
			IOSurfaceRef surf = CVPixelBufferGetIOSurface(g_cap_pb[i]);
			g_cap_sid[i] = surf != NULL ? IOSurfaceGetID(surf) : 0;
			OSStatus fst = CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault,
			    g_cap_pb[i], &g_cap_fmt[i]);
			if (g_cap_sid[i] == 0 || fst != 0 || g_cap_fmt[i] == NULL) {
				say("hakios: replayd: IOSurface/FormatDesc[%d] failed sid=%u st=%d\n",
				    i, g_cap_sid[i], (int)fst);
				CFRelease(pb_attrs);
				CFRelease(empty_iosurf);
				capture_cleanup_locked();
				return;
			}
		}
		CFRelease(pb_attrs);
		CFRelease(empty_iosurf);

		g_cap_ctrl = ((id (*)(id, SEL))objc_msgSend)(ctrl, sel_registerName("retain"));
		g_cap_delegate = ((id (*)(id, SEL))objc_msgSend)(del, sel_registerName("retain"));
		g_cap_idx = 0;
		__atomic_store_n(&g_fig_frames, 0u, __ATOMIC_RELAXED);
		__atomic_store_n(&g_append_count, 0u, __ATOMIC_RELAXED);
		g_cap_running = true;

		g_cap_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, g_cap_queue);
		dispatch_source_set_timer(g_cap_timer, dispatch_time(DISPATCH_TIME_NOW, 0),
		    33333333ull, 2000000ull);
		dispatch_source_set_event_handler(g_cap_timer, ^{
			capture_tick();
		});
		dispatch_resume(g_cap_timer);
		ok = true;
		say("hakios: replayd: live framebuffer capture started (%ux%u from %ux%u @30fps, sids=%u/%u)\n",
		    cap_w, cap_h, fb_w, fb_h, g_cap_sid[0], g_cap_sid[1]);
	});
	return ok;
}

static void
hakios_capture_stop(void)
{
	if (g_cap_queue == NULL) {
		return;
	}
	dispatch_sync(g_cap_queue, ^{
		capture_cleanup_locked();
	});
}

static void
hook_fig_start(id self, SEL sel)
{
	hook_fig_delegate_once(self);
	say("hakios: replayd: FigScreenCaptureController startCapture enter\n");
	if (access("/private/var/tmp/replayd-orig-fig", F_OK) == 0) {
		orig_fig_start(self, sel);
		say("hakios: replayd: FigScreenCaptureController startCapture returned (orig, frames=%u)\n", g_fig_frames);
		return;
	}
	if (!hakios_capture_start(self)) {
		say("hakios: replayd: live capture failed, falling back to orig startCapture\n");
		orig_fig_start(self, sel);
	}
	say("hakios: replayd: FigScreenCaptureController startCapture returned (frames=%u)\n", g_fig_frames);
}

static void
hook_fig_stop(id self, SEL sel)
{
	say("hakios: replayd: FigScreenCaptureController stopCapture enter (frames=%u appended=%u)\n",
	    g_fig_frames, g_append_count);
	if (access("/private/var/tmp/replayd-orig-fig", F_OK) == 0) {
		orig_fig_stop(self, sel);
	} else {
		hakios_capture_stop();
	}
	say("hakios: replayd: FigScreenCaptureController stopCapture returned\n");
}

static void
hook_finish(id self, SEL sel, id handler)
{
	long (*get_status)(id, SEL) = (long (*)(id, SEL))objc_msgSend;
	id (*get_obj)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	long st = get_status(self, sel_registerName("status"));
	id err = get_obj(self, sel_registerName("error"));
	id url = get_obj(self, sel_registerName("outputURL"));
	const char *url_s = "(nil)";
	const char *err_s = "none";

	if (url != nil) {
		id path = get_obj(url, sel_registerName("path"));
		if (path != nil) {
			const char *(*utf8)(id, SEL) = (const char *(*)(id, SEL))objc_msgSend;
			const char *p = utf8(path, sel_registerName("UTF8String"));
			if (p != NULL) {
				url_s = p;
			}
		}
	}
	if (err != nil) {
		id desc = get_obj(err, sel_registerName("localizedDescription"));
		if (desc != nil) {
			const char *(*utf8)(id, SEL) = (const char *(*)(id, SEL))objc_msgSend;
			const char *p = utf8(desc, sel_registerName("UTF8String"));
			if (p != NULL) {
				err_s = p;
			}
		}
	}
	say("hakios: replayd: AVAssetWriter finishWriting (status=%ld, err=%s, path=%s)\n", st, err_s, url_s);
	orig_finish(self, sel, handler);
}

static void
install_hooks(void)
{
	(void)dlopen("/System/Library/Frameworks/AVFoundation.framework/AVFoundation", RTLD_NOW | RTLD_GLOBAL);
	Class input_cls = objc_getClass("AVAssetWriterInput");
	if (input_cls != Nil) {
		Method m3 = class_getInstanceMethod(input_cls,
		    sel_registerName("initWithMediaType:outputSettings:sourceFormatHint:"));
		if (m3 != NULL) {
			orig_init3 = (init3_fn)method_setImplementation(m3, (IMP)hook_init3);
		}
		Method m2 = class_getInstanceMethod(input_cls,
		    sel_registerName("initWithMediaType:outputSettings:"));
		if (m2 != NULL) {
			orig_init2 = (init2_fn)method_setImplementation(m2, (IMP)hook_init2);
		}
	}
	Class writer_cls = objc_getClass("AVAssetWriter");
	if (writer_cls != Nil) {
		Method mf = class_getInstanceMethod(writer_cls,
		    sel_registerName("finishWritingWithCompletionHandler:"));
		if (mf != NULL) {
			orig_finish = (finish_fn)method_setImplementation(mf, (IMP)hook_finish);
		}
	}
	if (writer_cls != Nil) {
		Method m;
		m = class_getInstanceMethod(writer_cls, sel_registerName("initWithURL:fileType:error:"));
		if (m != NULL) orig_writer_init = (writer_init_fn)method_setImplementation(m, (IMP)hook_writer_init);
		m = class_getInstanceMethod(writer_cls, sel_registerName("startWriting"));
		if (m != NULL) orig_start_writing = (bool0_fn)method_setImplementation(m, (IMP)hook_start_writing);
		m = class_getInstanceMethod(writer_cls, sel_registerName("cancelWriting"));
		if (m != NULL) orig_cancel_writing = (void0_fn)method_setImplementation(m, (IMP)hook_cancel_writing);
		m = class_getInstanceMethod(writer_cls, sel_registerName("addInput:"));
		if (m != NULL) orig_add_input = (void1_fn)method_setImplementation(m, (IMP)hook_add_input);
	}
	if (input_cls != Nil) {
		Method m = class_getInstanceMethod(input_cls, sel_registerName("appendSampleBuffer:"));
		if (m != NULL) orig_append_sb = (append_fn)method_setImplementation(m, (IMP)hook_append_sb);
	}
	Class rp_cls = objc_getClass("RPMovieWriter");
	if (rp_cls != Nil) {
		Method m;
		m = class_getInstanceMethod(rp_cls, sel_registerName("startWritingHandler:"));
		if (m != NULL) orig_rp_start = (void1_fn)method_setImplementation(m, (IMP)hook_rp_start);
		m = class_getInstanceMethod(rp_cls, sel_registerName("finishWritingWithHandler:"));
		if (m != NULL) orig_rp_finish = (void1_fn)method_setImplementation(m, (IMP)hook_rp_finish);
	}
	Class fig_cls = objc_getClass("FigScreenCaptureController");
	if (fig_cls != Nil) {
		Method m;
		m = class_getInstanceMethod(fig_cls, sel_registerName("startCapture"));
		if (m != NULL) orig_fig_start = (void0_fn)method_setImplementation(m, (IMP)hook_fig_start);
		m = class_getInstanceMethod(fig_cls, sel_registerName("stopCapture"));
		if (m != NULL) orig_fig_stop = (void0_fn)method_setImplementation(m, (IMP)hook_fig_stop);
	}
	say("hakios: replayd: loaded (paravirt=%d hevc=%d h264=%d hooks=%d/%d/%d diag=%d%d%d%d/%d%d/%d%d)\n",
	    paravirt_h264 ? 1 : 0, hevc_registered ? 1 : 0, h264_registered ? 1 : 0,
	    orig_init3 != NULL ? 1 : 0, orig_init2 != NULL ? 1 : 0, orig_finish != NULL ? 1 : 0,
	    orig_writer_init != NULL ? 1 : 0, orig_start_writing != NULL ? 1 : 0, orig_cancel_writing != NULL ? 1 : 0, orig_append_sb != NULL ? 1 : 0,
	    orig_rp_start != NULL ? 1 : 0, orig_rp_finish != NULL ? 1 : 0, orig_fig_start != NULL ? 1 : 0, orig_fig_stop != NULL ? 1 : 0);
}

__attribute__((constructor))
static void
replayd_init(void)
{
	bool (*in_guest)(void) = (bool (*)(void))dlsym(RTLD_DEFAULT, "VTParavirtualizationIsRunningInGuest");
	paravirt_h264 = (in_guest != NULL && in_guest());
	register_software_encoders();
	install_hooks();
}

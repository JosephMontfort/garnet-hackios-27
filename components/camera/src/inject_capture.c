/*
 * libhakios-capture.dylib: inside cameracaptured, iOS 27's camera daemon, the flashlight.
 *
 * iOS 27 has no mediaserverd: the capture stack (CMCapture) runs in cameracaptured, and so does the
 * flashlight's server (com.apple.coremedia.flashlight). Control Center's button and AVFlashlight reach
 * it through FigFlashlightRemote; the server makes a FigFlashlightLocal for each client, which asks
 * the capture stack's device vendor (+[BWFigCaptureDeviceVendor sharedCaptureDeviceVendor]) for the
 * back camera's device and stream and sets the stream's "TorchLevel" (0 to 1). There is no camera of
 * Apple's here: no vendor, no device, and the flashlight is never available.
 *
 * Where the kernel has a flashlight (boot-arg torch=3, bsd/dev/board/torch.c: /dev/hakios-torch takes a
 * level of 0 to 1000), each FigFlashlightLocal is given a device and a stream of ours
 * (-_createDeviceAndStream), whose "TorchLevel" goes to the kernel; it says it is available
 * (-isAvailable, and in the "FlashlightAvailable" notification a client is sent as it connects),
 * and the capture stack's thermal monitor does not take the level down
 * (-[FigCaptureThermalMonitor maxTorchLevel] 1, -[FigFlashlightLocal isOverheated] NO): the kernel's
 * driver guards the light itself -- Android's current at most, a time limit, the module's fault and
 * temperature flags, the PMIC's and the battery's temperature. Everything else of FigFlashlightLocal is
 * Apple's: the levels, the notifications its clients get, the power-off.
 *
 * Methods are found by name and checked by their type encoding; a build where they differ is left
 * alone and says so. Where there is no /dev/hakios-torch nothing is changed. Messages the capture stack
 * sends our device or stream that they do not have are answered with 0 and named once in the log.
 *
 * The camera (only where the kernel has one: cam=5, /dev/hakios-camera): the capture stack's device vendor
 * is made with the create function of our capture device (components/camera/src/camera_device.c, its formats N104's
 * with HAKIOS_IOS27) in place of the one iOS looks for among the iPhones' ISP drivers in IOKit
 * (FigCaptureGetCaptureDeviceCreateFunction, which finds none here and fails after 8 s): the factory
 * +[BWFigCaptureDeviceVendor sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:] is given it when it
 * is given none. What the capture graph asks of hardware this phone has none of is refused or passed by,
 * as on 16.5 (see each below): video stabilization, the microphone of a capture session, the photograph's
 * SIS bracket and noise reduction -- and on iOS 27 its unified bracketing (NRF), its HDR and its packed 10-bit
 * buffers, which leave the photograph the pipeline 16.5 had; and the software HEVC encoder is registered for HEIC
 * photographs.
 *
 * (iOS 16.5 did all this in mediaserverd, by the addresses of the code it replaced:
 * userland/userland/src/inject_media.c.)
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int torch = -1;                  /* /dev/hakios-torch */
static int hakios_camera_log = 2;       /* dup(2) kept past Metal's stderr pipe filter */
static Class device_class, stream_class;
static Ivar device_ivar, stream_ivar;
static unsigned level_said;

static void
say(const char *format, ...) __printflike(1, 2);
static void preview_path(void);

static void
say(const char *format, ...)
{
	char line[512];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = (int)sizeof(line) - 1;
	}
	if (n > 0) {
		write(hakios_camera_log, line, (size_t)n);
	}
}

/* a method's type encoding without the offsets ("B16@0:8" -> "B@:") */
static bool
types_are(Method m, const char *want)
{
	const char *t = m ? method_getTypeEncoding(m) : NULL;
	char out[48];
	size_t n = 0;

	if (t == NULL) {
		return false;
	}
	for (; *t != '\0' && n + 2 < sizeof(out); t++) {
		if (*t == '{') {                /* a structure by its braces only: "^{opaqueCMSampleBuffer=}" -> "^{}" */
			int depth = 1;

			out[n++] = '{';
			while (depth > 0 && t[1] != '\0') {
				t++;
				depth += *t == '{' ? 1 : *t == '}' ? -1 : 0;
			}
			out[n++] = '}';
		} else if (*t < '0' || *t > '9') {
			out[n++] = *t;
		}
	}
	out[n] = '\0';
	return strcmp(out, want) == 0;
}

static void
torch_set(uint32_t level)
{
	static uint32_t last_level = UINT32_MAX;

	if (level == last_level) {
		return;
	}
	ssize_t written = write(torch, &level, sizeof(level));
	if (written == (ssize_t)sizeof(level)) {
		last_level = level;
	}
	if (written != (ssize_t)sizeof(level) || level_said < 20) {
		level_said++;
		say("hakios: cameracaptured: the flashlight at %u of 1000%s\n", level,
		    written == (ssize_t)sizeof(level) ? "" : " (NOT TAKEN by /dev/hakios-torch)");
	}
}

/* ---- our device and stream ------------------------------------------------------------------------ */

/* the stream's -supportedProperties: none of the optional ones FigFlashlightLocal sets up */
static id
stream_properties(__unused id self, __unused SEL selector)
{
	static CFDictionaryRef none;

	if (none == NULL) {
		none = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	}
	return (id)none;
}

/* the stream's -setProperty:value: -- "TorchLevel", 0 to 1, as thousandths to the kernel */
static int
stream_set(__unused id self, __unused SEL selector, id key, id value)
{
	float level = 0;

	if (key != NULL && CFGetTypeID((CFTypeRef)key) == CFStringGetTypeID() && CFEqual((CFTypeRef)key, CFSTR("TorchLevel"))) {
		if (value != NULL && CFGetTypeID((CFTypeRef)value) == CFNumberGetTypeID()) {
			CFNumberGetValue((CFNumberRef)value, kCFNumberFloatType, &level);
		}
		level = level < 0 ? 0 : level > 1 ? 1 : level;
		torch_set((uint32_t)(level * 1000 + 0.5f));
	}
	return 0;
}

/* anything else asked of our device or stream: 0, and its name once */
static long
answer_zero(id self, SEL selector)
{
	static char said[16][96];
	static unsigned count;
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	const char *name = sel_getName(selector);
	bool known = false;

	pthread_mutex_lock(&lock);
	for (unsigned i = 0; i < count && !known; i++) {
		known = strncmp(said[i], name, sizeof(said[i]) - 1) == 0;
	}
	if (!known && count < 16) {
		strlcpy(said[count++], name, sizeof(said[0]));
		say("hakios: cameracaptured: the flashlight's %s was asked -%s: answered 0\n", class_getName(object_getClass(self)), name);
	}
	pthread_mutex_unlock(&lock);
	return 0;
}

/* +resolveInstanceMethod: of our classes: every selector they lack answers 0 (answer_zero) */
static BOOL
resolve(Class cls, __unused SEL cmd, SEL selector)
{
	return class_addMethod(cls, selector, (IMP)answer_zero, "q@:");
}

static Class
make_class(const char *name, bool stream)
{
	Class made = objc_allocateClassPair(objc_getClass("NSObject"), name, 0);

	if (made == NULL) {
		return objc_getClass(name);
	}
	if (stream) {
		class_addMethod(made, sel_registerName("supportedProperties"), (IMP)stream_properties, "@@:");
		class_addMethod(made, sel_registerName("setProperty:value:"), (IMP)stream_set, "i@:@@");
	}
	class_addMethod(object_getClass((id)made), sel_registerName("resolveInstanceMethod:"), (IMP)resolve, "B@::");
	objc_registerClassPair(made);
	return made;
}

/* ---- FigFlashlightLocal --------------------------------------------------------------------------- */

typedef int (*int_fn)(id, SEL);
static int_fn original_create;

/* -[FigFlashlightLocal _createDeviceAndStream]: ours, set where Apple's would be */
static int
create_device_and_stream(id self, SEL selector)
{
	id device, stream;

	if (torch < 0) {
		return original_create(self, selector);
	}
	device = class_createInstance(device_class, 0);
	stream = class_createInstance(stream_class, 0);
	/*
	 * Retained there as Apple's own would be: object_setIvar() stores without retaining where the runtime
	 * does not know the ivar to be strong -- it did not here -- and the release below then freed our stream
	 * under FigFlashlightLocal: cameracaptured died in objc_msgSend at its first message to it (far 0x10, the
	 * freed object's class zeroed).
	 */
	object_setIvarWithStrongDefault(self, device_ivar, device);
	object_setIvarWithStrongDefault(self, stream_ivar, stream);
	((void (*)(id, SEL))objc_msgSend)(device, sel_registerName("release"));
	((void (*)(id, SEL))objc_msgSend)(stream, sel_registerName("release"));
	say("hakios: cameracaptured: a flashlight client gets the kernel's flashlight\n");
	return 0;
}

static BOOL
is_available(__unused id self, __unused SEL selector)
{
	return YES;
}

/*
 * What a client is told of the flashlight's availability, as it connects (-[FigFlashlightLocal notifyForCurrentState])
 * and as the capture devices come and go (-_handleDeviceAvailabilityChangedNotification:): not -isAvailable, which
 * answers a client that asks, but -[BWFigCaptureDeviceVendor isActiveDefaultDeviceAvailableToFlashlight:] of the
 * camera's device vendor -- none without the camera (cam=5), and a message to nil is NO. SpringBoard, which takes the
 * flashlight's state from what it is told, was told "not available", and the lock screen's flashlight button stayed
 * off (29.11: "FlashlightAvailable = 0" to SpringBoard while -isAvailable said yes). The flashlight is the kernel's: in
 * that notification it is available, as -isAvailable says; the others go as Apple's code posts them.
 */
typedef void (*post_fn)(id, SEL, CFStringRef, id);
static post_fn original_post;

static void
post_notification(id self, SEL selector, CFStringRef name, id value)
{
	if (name != NULL && CFStringCompare(name, CFSTR("FlashlightAvailable"), 0) == kCFCompareEqualTo) {
		value = (id)kCFBooleanTrue;
	}
	original_post(self, selector, name, value);
}

static BOOL
is_overheated(__unused id self, __unused SEL selector)
{
	return NO;
}

static float
max_torch_level(__unused id self, __unused SEL selector)
{
	return 1.0f;
}

static bool
replace(const char *class_name, const char *selector, const char *types, IMP with, IMP *original)
{
	Class cls = objc_getClass(class_name);
	Method m = cls ? class_getInstanceMethod(cls, sel_registerName(selector)) : NULL;

	if (!types_are(m, types)) {
		say("hakios: cameracaptured: no -[%s %s] of type %s: left alone\n", class_name, selector, types);
		return false;
	}
	if (original != NULL) {
		*original = method_getImplementation(m);
	}
	method_setImplementation(m, with);
	return true;
}

static void
flashlight_init(void)
{
	Class local = objc_getClass("FigFlashlightLocal");
	IMP was;

	device_ivar = local ? class_getInstanceVariable(local, "_device") : NULL;
	stream_ivar = local ? class_getInstanceVariable(local, "_stream") : NULL;
	if (device_ivar == NULL || stream_ivar == NULL) {
		say("hakios: cameracaptured: FigFlashlightLocal has no _device and _stream: the flashlight is left alone\n");
		return;
	}
	device_class = make_class("HakiosFlashlightDevice", false);
	stream_class = make_class("HakiosFlashlightStream", true);
	if (!replace("FigFlashlightLocal", "_createDeviceAndStream", "i@:", (IMP)create_device_and_stream, &was)) {
		return;
	}
	original_create = (int_fn)was;
	replace("FigFlashlightLocal", "isAvailable", "B@:", (IMP)is_available, NULL);
	{
		IMP was = NULL;

		if (replace("FigFlashlightLocal", "_postNotification:withValue:", "v@:^{}@", (IMP)post_notification, &was)) {
			original_post = (post_fn)was;
		}
	}
	replace("FigFlashlightLocal", "isOverheated", "B@:", (IMP)is_overheated, NULL);
	replace("FigCaptureThermalMonitor", "maxTorchLevel", "f@:", (IMP)max_torch_level, NULL);
	say("hakios: cameracaptured: the flashlight is the kernel's (/dev/hakios-torch)\n");
}

/* ---- the camera ----------------------------------------------------------------------------------- */

static bool camera;                     /* /dev/hakios-camera is there */
extern OSStatus hakios_camera_device_create(CFAllocatorRef allocator, CFDictionaryRef options, void **out);

typedef id (*factory_fn)(Class, SEL, void *);
static factory_fn original_factory;

/* +[BWFigCaptureDeviceVendor sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:]: ours where none is given */
static id
vendor_factory(Class self, SEL selector, void *create)
{
	static bool said;

	if (create == NULL && camera) {
		create = (void *)hakios_camera_device_create;
		if (!said) {
			said = true;
			say("hakios: cameracaptured: the camera's device vendor is made with our capture device (camera_device.c)\n");
		}
	}
	return original_factory(self, selector, create);
}

/*
 * Video stabilization, of which this hardware has none: the capture graph's VIS pipeline needs the ISP's
 * processing session, and without it the graph is torn down -- the preview too. 0 is "none", in the
 * method the stack computes it by and in the type the application's configuration brings.
 */
static int
no_stabilization(__unused id self, __unused SEL selector)
{
	return 0;
}

/*
 * The microphone, which the capture stack has none of here: a session's audio source node's start comes
 * back with 'nope' (the HAL's "no such thing"), and the graph took that for the whole session's error.
 * That one error is swallowed: the node gives no sound and the rest -- the preview, the photograph -- runs.
 */
#define ERROR_NO_SUCH_THING     1852797029      /* 'nope' */

typedef BOOL (*start_fn)(id, SEL, id *);
static start_fn original_audio_start;

static BOOL
audio_source_start(id self, SEL selector, id *error)
{
	BOOL started = original_audio_start(self, selector, error);
	id made = error != NULL ? *error : NULL;
	static bool said;

	if (started || made == NULL || ((long (*)(id, SEL))objc_msgSend)(made, sel_registerName("code")) != ERROR_NO_SUCH_THING) {
		return started;
	}
	*error = NULL;
	if (!said) {
		said = true;
		say("hakios: cameracaptured: no capture audio on this phone: the session's audio source gives nothing\n");
	}
	return YES;
}

/* A photograph's quality prioritization, "speed" at the most: one frame, no SIS bracket nothing here fuses */
typedef int (*int_getter)(id, SEL);
static int_getter original_quality;

static int
quality_prioritization(id self, SEL selector)
{
	int asked = original_quality(self, selector);

	return asked > 1 ? 1 : asked;
}

/*
 * A photograph's noise reduction and fusion scheme, 2 at the most: N104's plist says 4 (unified bracketing), and
 * the graph had FigCaptureStillImageUnifiedBracketingSinkPipeline make its BWUBNode, whose processor coordinator
 * is NRF's: NRF's DenoiseFusePipeline needs kernels with imageblock inputs (adjustEvmPyramidColor), which a GPU
 * without tile shaders has no way to run, so the coordinator failed when the graph went live, and every
 * photograph with it (-16808, "Processor coordinator setup previously failed"; logs/235342-run.log in
 * hakios-sm7325). Scheme 2 is what iOS 16.5 had for this phone (D22's plist): FigCaptureStillImageSinkPipeline,
 * whose noise reduction is BWGNRNode -- passed by below, as it was there.
 */
static int_getter original_scheme;

static int
fusion_scheme(id self, SEL selector)
{
	int asked = original_scheme(self, selector);
	static bool said;

	if (asked > 2 && !said) {
		said = true;
		say("hakios: cameracaptured: a photograph's noise reduction and fusion scheme %d taken as 2 (GNR, as on 16.5)\n",
		    asked);
	}
	return asked > 2 ? 2 : asked;
}

/*
 * N104's formats give their photographs as packed 10-bit buffers ('pf20', "UsesPacked10BitFirmwareStillImage
 * OutputPixelFormat"), which the camera's ISP here does not write (camera_device.c: 420f, 420v, BGRA): the
 * photograph's buffer stayed empty ("StillImage: 4224x2376 pf20 buffers are not for this ISP"). 8-bit stills.
 */
static BOOL
no_packed_stills(__unused id self, __unused SEL selector)
{
	static bool said;

	if (!said) {
		said = true;
		say("hakios: cameracaptured: a photograph's buffers are 8-bit, not packed 10-bit\n");
	}
	return NO;
}

/*
 * No HDR photographs: with scheme 2 the still image pipeline put a BWHDRNode before the noise reduction wherever
 * the format says HDR (N104's do), and the node's sample buffer processor is the iPhone's, which is not here:
 * -[BWHDRNode _setupSampleBufferProcessor] read through NULL when the graph went live, and cameracaptured died of
 * it at every start of the camera (SIGSEGV, far 8; logs/092322-run.log in hakios-sm7325). A bracket of exposures
 * has nothing to fuse it here anyway. (The pipeline's configuration takes it with a direct setter, -setHdrSupported:,
 * which the runtime does not see: the format's answer is where it comes from.)
 */
static BOOL
no_hdr(__unused id self, __unused SEL selector)
{
	static bool said;

	if (!said) {
		said = true;
		say("hakios: cameracaptured: no HDR photographs (no HDR processor here)\n");
	}
	return NO;
}

/* A photograph's noise reduction (BWGNRNode) is the iPhone's and never hands the picture back: passed by */
static void
gnr_render(id self, __unused SEL selector, void *sample_buffer, __unused id input)
{
	id output = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));

	if (output != nil) {
		((void (*)(id, SEL, void *))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), sample_buffer);
	}
}

/*
 * A photograph comes from our camera with the zoom already in it, and the graph crops it by the zoom once more:
 * expand FinalCropRect as large as it goes while keeping its aspect ratio (ported from melvincarroz/ios-hyper).
 */
static void (*original_scaler_render)(id, SEL, void *, id);

static void
photo_scaler_render(id self, SEL sel, void *sample_buffer, id input)
{
	CFStringRef *md = dlsym(RTLD_DEFAULT, "kFigCaptureSampleBufferAttachmentKey_MetadataDictionary");
	CFStringRef *key = dlsym(RTLD_DEFAULT, "kFigCaptureSampleBufferMetadata_FinalCropRect");
	CFTypeRef m = sample_buffer != NULL && md != NULL ? CMGetAttachment(sample_buffer, *md, NULL) : NULL;
	CGRect r;

	if (m != NULL && key != NULL && CFGetTypeID(m) == CFDictionaryGetTypeID()) {
		CFTypeRef was = CFDictionaryGetValue(m, *key);

		if (was != NULL && CFGetTypeID(was) == CFDictionaryGetTypeID() && CGRectMakeWithDictionaryRepresentation(was, &r) &&
		    r.size.width > 0 && r.size.height > 0 && r.size.width <= 1 && r.size.height <= 1) {
			double k = 1 / (r.size.width > r.size.height ? r.size.width : r.size.height);
			double w = r.size.width * k, h = r.size.height * k;
			CFDictionaryRef now = CGRectCreateDictionaryRepresentation(CGRectMake((1 - w) / 2, (1 - h) / 2, w, h));
			CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(NULL, 0, m);

			if (now != NULL && copy != NULL) {
				CFDictionarySetValue(copy, *key, now);
				CMSetAttachment(sample_buffer, *md, copy, kCMAttachmentMode_ShouldPropagate);
			}
			if (now != NULL) {
				CFRelease(now);
			}
			if (copy != NULL) {
				CFRelease(copy);
			}
		}
	}
	original_scaler_render(self, sel, sample_buffer, input);
}

/* No sample buffer at all (the silent audio source's) is not passed on: nodes take it into arrays and abort */
typedef void (*emit_fn)(id, SEL, void *);
static emit_fn original_emit;

static void
emit_sample_buffer(id self, SEL selector, void *sample_buffer)
{
	if (sample_buffer != NULL) {
		original_emit(self, selector, sample_buffer);
	}
}

/* The portrait filters' prewarming: nobody takes a portrait here */
static void
no_prewarm(__unused id self, __unused SEL selector, __unused unsigned version, __unused BOOL styles)
{
}

/*
 * The photograph's encoder: HEIC is HEVC, and VideoToolbox here has only the iPhone's hardware HEVC encoders.
 * Apple's software codec (VCPHEVC.videocodec) has an encoder its own registration leaves out; it is
 * registered here, as the codec registers its decoder.
 */
static void
register_hevc_encoder(void)
{
	void *codec = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_NOW | RTLD_LOCAL);
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
	void *create = codec != NULL ? dlsym(codec, "HEVCVideoEncoder_CreateInstance") : NULL;
	int (*register_encoder)(uint32_t, CFDictionaryRef, void *) = vt != NULL ? dlsym(vt, "VTRegisterVideoEncoderWithInfo") : NULL;
	CFStringRef *id_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderID") : NULL;
	CFStringRef *name_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderName") : NULL;
	CFStringRef *hardware_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated") : NULL;

	if (create == NULL || register_encoder == NULL || id_key == NULL || name_key == NULL || hardware_key == NULL) {
		say("hakios: cameracaptured: no software HEVC encoder to register\n");
		return;
	}
	const void *keys[] = { *id_key, *name_key, *hardware_key };
	const void *values[] = { CFSTR("com.apple.videotoolbox.videoencoder.hevc.vcp"), CFSTR("HEVC (VCPHEVC, software)"),
		kCFBooleanFalse };
	CFDictionaryRef info = CFDictionaryCreate(NULL, keys, values, 3, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	int status = register_encoder('hvc1', info, create);

	CFRelease(info);
	say("hakios: cameracaptured: the software HEVC encoder registered for 'hvc1' (%d)\n", status);
}

static bool
replace_class_method(const char *class_name, const char *selector, const char *types, IMP with, IMP *original)
{
	Class cls = objc_getClass(class_name);
	Method m = cls ? class_getClassMethod(cls, sel_registerName(selector)) : NULL;

	if (!types_are(m, types)) {
		say("hakios: cameracaptured: no +[%s %s] of type %s: left alone\n", class_name, selector, types);
		return false;
	}
	if (original != NULL) {
		*original = method_getImplementation(m);
	}
	method_setImplementation(m, with);
	return true;
}

/*
 * Video encoder hook (ported from melvincarroz/ios-hyper 2026-12-26):
 *  - When VTParavirtualizationIsRunningInGuest() is present and active, switch video recordings from
 *    HEVC ('hvc1') to H.264 ('avc1') so the paravirtual encoder handles them in real time.
 *  - Otherwise (software VCPHEVC only), disable B-frame reordering and enable RealTime mode with a
 *    bounded delay so 1080p video encoding does not build an unbounded queue that hits BWGraph stop:'s
 *    10-second timeout (SIGTRAP / StopTime) and loses the recording.
 * Still photographs do not pass through BWVideoCompressorNode and remain untouched.
 */
typedef id (*compressor_init_fn)(id, SEL, CFDictionaryRef, bool, bool, double, bool, int, id);
static compressor_init_fn original_compressor_init;

static CFDictionaryRef
video_settings_adjusted(CFDictionaryRef asked, bool *switched_h264)
{
	CFTypeRef codec = CFDictionaryGetValue(asked, CFSTR("AVVideoCodecKey")), inner;
	bool (*in_guest)(void) = (bool (*)(void))dlsym(RTLD_DEFAULT, "VTParavirtualizationIsRunningInGuest");
	bool use_h264 = in_guest != NULL && in_guest();

	*switched_h264 = false;
	if (codec == NULL || !CFEqual(codec, CFSTR("hvc1")) || access("/private/var/tmp/camera-hevc", F_OK) == 0) {
		return NULL;
	}
	CFMutableDictionaryRef settings = CFDictionaryCreateMutableCopy(NULL, 0, asked);
	if (settings == NULL) {
		return NULL;
	}
	if (use_h264) {
		CFDictionarySetValue(settings, CFSTR("AVVideoCodecKey"), CFSTR("avc1"));
		*switched_h264 = true;
	}
	inner = CFDictionaryGetValue(asked, CFSTR("AVVideoCompressionPropertiesKey"));
	CFMutableDictionaryRef properties = (inner != NULL && CFGetTypeID(inner) == CFDictionaryGetTypeID())
	    ? CFDictionaryCreateMutableCopy(NULL, 0, inner)
	    : CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	if (properties != NULL) {
		int32_t gop = 30, delay = 1;
		CFNumberRef n_gop = CFNumberCreate(NULL, kCFNumberSInt32Type, &gop);
		CFNumberRef n_delay = CFNumberCreate(NULL, kCFNumberSInt32Type, &delay);

		CFDictionarySetValue(properties, CFSTR("AllowFrameReordering"), kCFBooleanFalse);
		CFDictionarySetValue(properties, CFSTR("RealTime"), kCFBooleanTrue);
		if (n_gop != NULL) {
			CFDictionarySetValue(properties, CFSTR("MaxKeyFrameInterval"), n_gop);
			CFRelease(n_gop);
		}
		if (n_delay != NULL) {
			CFDictionarySetValue(properties, CFSTR("MaxFrameDelayCount"), n_delay);
			CFRelease(n_delay);
		}
		if (use_h264) {
			CFTypeRef rate = CFDictionaryGetValue(properties, CFSTR("AverageBitRate"));
			double bits;

			if (CFDictionaryContainsKey(properties, CFSTR("ProfileLevel"))) {
				CFDictionarySetValue(properties, CFSTR("ProfileLevel"), CFSTR("H264_High_AutoLevel"));
			}
			if (rate != NULL && CFGetTypeID(rate) == CFNumberGetTypeID() &&
			    CFNumberGetValue(rate, kCFNumberDoubleType, &bits)) {
				CFTypeRef w = CFDictionaryGetValue(settings, CFSTR("AVVideoWidthKey"));
				CFTypeRef h = CFDictionaryGetValue(settings, CFSTR("AVVideoHeightKey"));
				double width = 0, height = 0;

				bits *= 1.8;
				if (w != NULL && h != NULL && CFGetTypeID(w) == CFNumberGetTypeID() &&
				    CFGetTypeID(h) == CFNumberGetTypeID() &&
				    CFNumberGetValue(w, kCFNumberDoubleType, &width) &&
				    CFNumberGetValue(h, kCFNumberDoubleType, &height) &&
				    bits < width * height * 8) {
					bits = width * height * 8;
				}
				CFNumberRef more = CFNumberCreate(NULL, kCFNumberDoubleType, &bits);
				if (more != NULL) {
					CFDictionarySetValue(properties, CFSTR("AverageBitRate"), more);
					CFRelease(more);
				}
			}
		}
		CFDictionarySetValue(settings, CFSTR("AVVideoCompressionPropertiesKey"), properties);
		CFRelease(properties);
	}
	return settings;
}

static id
compressor_init(id self, SEL sel, CFDictionaryRef asked, bool over_capture, bool stereo, double rate, bool delayed, int lossy, id cameras)
{
	bool h264 = false;
	CFDictionaryRef settings = asked != NULL && CFGetTypeID(asked) == CFDictionaryGetTypeID()
	    ? video_settings_adjusted(asked, &h264) : NULL;
	id made = original_compressor_init(self, sel, settings != NULL ? settings : asked, over_capture, stereo, rate, delayed, lossy, cameras);

	if (settings != NULL) {
		say("hakios: cameracaptured: video encoder configured (%s, RealTime=1, AllowFrameReordering=0)\n",
		    h264 ? "H.264 paravirtual" : "HEVC low-latency");
		CFRelease(settings);
	}
	return made;
}

static void (*original_compressor_render)(id, SEL, void *, id);

static void
compressor_render(id self, SEL sel, void *sample_buffer, id input)
{
	CFTypeRef asked = sample_buffer != NULL ? CMGetAttachment(sample_buffer, CFSTR("RecordingVideoSettings"), NULL) : NULL;

	if (asked != NULL && CFGetTypeID(asked) == CFDictionaryGetTypeID()) {
		bool h264 = false;
		CFDictionaryRef settings = video_settings_adjusted(asked, &h264);

		if (settings != NULL) {
			CMSetAttachment(sample_buffer, CFSTR("RecordingVideoSettings"), settings, kCMAttachmentMode_ShouldPropagate);
			CFRelease(settings);
			say("hakios: cameracaptured: recording video encoder configured (%s, RealTime=1, AllowFrameReordering=0)\n",
			    h264 ? "H.264 paravirtual" : "HEVC low-latency");
		}
	}
	original_compressor_render(self, sel, sample_buffer, input);
}

static void
video_encoder(void)
{
	static const char name[] = "initWithCompressionSettings:overCaptureEnabled:stereoVideoCompressionEnabled:maxVideoFrameRate:"
	    "delayedCompressorCleanupEnabled:maxLossyCompressionLevel:cameraInfoByPortType:";
	static const char *const known[] = { "@@:@BBfBi@", "@@:@BBdBi@", "@@:@BBfBI@", "@@:@BBdBI@" };
	Class cls = objc_getClass("BWVideoCompressorNode");
	Method m = cls ? class_getInstanceMethod(cls, sel_registerName(name)) : NULL;
	IMP was;

	if (replace("BWVideoCompressorNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)compressor_render, &was)) {
		original_compressor_render = (void (*)(id, SEL, void *, id))was;
	}
	for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
		if (types_are(m, known[i])) {
			original_compressor_init = (compressor_init_fn)method_getImplementation(m);
			method_setImplementation(m, (IMP)compressor_init);
			return;
		}
	}
	say("hakios: cameracaptured: BWVideoCompressorNode init encoding %s (RecordingVideoSettings hook still active)\n",
	    m ? method_getTypeEncoding(m) : "not found");
}

/* Diagnostic: name any ACTIVE sink node before BWGraph stop:'s 10 s timeout traps */
static void (*original_log_active_sinks)(id, SEL);

static void
log_active_sinks(id self, SEL sel)
{
	say("hakios: cameracaptured: BWGraph stop timed out (10 s) — active sink nodes:\n");
	if (original_log_active_sinks != NULL) {
		original_log_active_sinks(self, sel);
	}
	Ivar sinks_iv = class_getInstanceVariable(object_getClass(self), "_sinkNodes");
	id sinks = sinks_iv != NULL ? object_getIvar(self, sinks_iv) : nil;
	if (sinks != nil && class_respondsToSelector(object_getClass(sinks), sel_registerName("count"))) {
		long n = ((long (*)(id, SEL))objc_msgSend)(sinks, sel_registerName("count"));
		for (long i = 0; i < n; i++) {
			id node = ((id (*)(id, SEL, long))objc_msgSend)(sinks, sel_registerName("objectAtIndex:"), i);
			id nm = node != nil && class_respondsToSelector(object_getClass(node), sel_registerName("name"))
			    ? ((id (*)(id, SEL))objc_msgSend)(node, sel_registerName("name")) : nil;
			char nbuf[96] = "?";
			if (nm != nil) {
				CFStringGetCString((CFStringRef)nm, nbuf, sizeof(nbuf), kCFStringEncodingUTF8);
			}
			say("hakios: cameracaptured:   sink[%ld]: %s (%s)\n", i, nbuf, node ? class_getName(object_getClass(node)) : "nil");
		}
	}
}

static void stitcher_render(id self, SEL selector, void *sample_buffer, id input);

static void
camera_init(void)
{
	IMP was;

	if (!replace_class_method("BWFigCaptureDeviceVendor", "sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:",
	    "@@:^?", (IMP)vendor_factory, &was)) {
		say("hakios: cameracaptured: the camera is left alone\n");
		return;
	}
	original_factory = (factory_fn)was;
	replace("FigVideoCaptureConnectionConfiguration", "videoStabilizationMethod", "i@:", (IMP)no_stabilization, NULL);
	replace("FigVideoCaptureConnectionConfiguration", "videoStabilizationType", "i@:", (IMP)no_stabilization, NULL);
	if (replace("BWAudioSourceNode", "start:", "B@:^@", (IMP)audio_source_start, &was)) {
		original_audio_start = (start_fn)was;
	}
	if (replace("FigCaptureStillImageSettings", "qualityPrioritization", "i@:", (IMP)quality_prioritization, &was)) {
		original_quality = (int_getter)was;
	}
	if (replace("FigCaptureSourceAttributes", "stillImageNoiseReductionAndFusionScheme", "i@:", (IMP)fusion_scheme, &was)) {
		original_scheme = (int_getter)was;
	}
	replace("FigCaptureSourceVideoFormat", "usesPacked10BitFirmwareStillImageOutputPixelFormat", "B@:",
	    (IMP)no_packed_stills, NULL);
	replace("FigCaptureSourceVideoFormat", "isHDRSupported", "B@:", (IMP)no_hdr, NULL);
	if (replace("BWStillImageScalerNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)photo_scaler_render, &was)) {
		original_scaler_render = (void (*)(id, SEL, void *, id))was;
	}
	replace("BWGNRNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)gnr_render, NULL);
	/*
	 * The preview stitcher joins the wide camera's preview with the ultra wide's (the frame's outside); there is
	 * one camera here, and its Core Image kernels gave pictures of zeros. Replace it with stitcher_render(), which
	 * preserves the stitcher's exact aspect-ratio geometry and front-camera mirroring flip before the Preview Scaler.
	 */
	replace("BWPreviewStitcherNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)stitcher_render, NULL);
	if (replace("BWNodeOutput", "emitSampleBuffer:", "v@:^{}", (IMP)emit_sample_buffer, &was)) {
		original_emit = (emit_fn)was;
	}
	replace_class_method("BWCoreImageFilterRenderer", "prewarmPortraitFilterVersion:semanticStyleFilters:", "v@:IB",
	    (IMP)no_prewarm, NULL);
	if (replace("BWGraph", "_logActiveSinkNodesAfterGraphStopTimeout", "v@:", (IMP)log_active_sinks, &was)) {
		original_log_active_sinks = (void (*)(id, SEL))was;
	}
	preview_path();
	register_hevc_encoder();
	video_encoder();
	say("hakios: cameracaptured: the camera is the kernel's (/dev/hakios-camera)\n");
}

/*
 * The Preview Scaler (a BWPixelTransferNode of the preview sink, crop mode 1) crops each buffer to the rect in its
 * metadata ("FinalCropRect"), which the preview stitcher wrote NaN (its camera information has no base zoom factor
 * here): the transfer from a NaN rect is -21774 and the preview stays dark. In crop mode 0 the node takes the whole
 * buffer.
 */
typedef void (*crop_mode_fn)(id, SEL, int);
static crop_mode_fn original_set_crop_mode;

/*
 * Stitcher geometry ported from melvincarroz/ios-hyper (popsicle, 2026-11-25):
 *  - outputDimensions (after turn), primaryCameraAspectRatio, primaryCaptureRectCenter: pad the camera's
 *    4:3 / 16:9 buffer into a canvas of the preview's proportions so the Preview Scaler scales isotropically
 *    instead of squeezing horizontally.
 *  - flipHorizontal / flipVertical: apply the mirror flip by reversing canvas rows and adjusting the quarter-turn
 *    rotation by 180 deg when needed, matching FigCaptureRotationDegreesWithMirroring (fixes inverted front preview).
 *  - Only touch the node named "Preview Scaler" (not "Movie File Scaler").
 */
struct dims {
	int             width, height;
};
struct point {
	double          x, y;
};

struct preview_geometry {
	struct dims     out;
	struct dims     before;
	struct point    centre;
	double          aspect;
	int             degrees;
	bool            flip_horizontal, flip_vertical;
	int             turn;
	bool            reversed;
};

typedef void (*rotation_fn)(id, SEL, int);
static rotation_fn original_stitcher_rotation;
static id preview_stitcher;
static pthread_mutex_t stitcher_lock = PTHREAD_MUTEX_INITIALIZER;
extern id objc_retain(id);
extern void objc_release(id);

static void
stitcher_set_rotation(id self, SEL sel, int degrees)
{
	id before;

	original_stitcher_rotation(self, sel, degrees);
	pthread_mutex_lock(&stitcher_lock);
	before = preview_stitcher;
	preview_stitcher = objc_retain(self);
	pthread_mutex_unlock(&stitcher_lock);
	if (before != nil) {
		objc_release(before);
	}
}

static bool
geometry(id stitcher, struct preview_geometry *g)
{
	bool one, quarter, horizontal_before;

	memset(g, 0, sizeof(*g));
	g->out = ((struct dims (*)(id, SEL))objc_msgSend)(stitcher, sel_registerName("outputDimensions"));
	g->degrees = ((int (*)(id, SEL))objc_msgSend)(stitcher, sel_registerName("rotationDegrees"));
	g->flip_horizontal = ((BOOL (*)(id, SEL))objc_msgSend)(stitcher, sel_registerName("flipHorizontal"));
	g->flip_vertical = ((BOOL (*)(id, SEL))objc_msgSend)(stitcher, sel_registerName("flipVertical"));
	g->centre = ((struct point (*)(id, SEL))objc_msgSend)(stitcher, sel_registerName("primaryCaptureRectCenter"));
	g->aspect = ((double (*)(id, SEL))objc_msgSend)(stitcher, sel_registerName("primaryCameraAspectRatio"));
	g->degrees = ((g->degrees % 360) + 360) % 360;
	quarter = g->degrees % 180 != 0;
	g->before.width = quarter ? g->out.height : g->out.width;
	g->before.height = quarter ? g->out.width : g->out.height;
	if (!isfinite(g->aspect) || g->aspect <= 0) {
		g->aspect = 0;
	} else if (g->aspect < 1) {
		g->aspect = 1 / g->aspect;
	}
	if (!(g->centre.x > 0 && g->centre.x < 1 && g->centre.y > 0 && g->centre.y < 1)) {
		g->centre.x = g->centre.y = 0.5;
	}
	one = g->flip_horizontal != g->flip_vertical;
	horizontal_before = one && (g->flip_horizontal != quarter);
	g->reversed = one;
	g->turn = (g->degrees + (horizontal_before || (g->flip_horizontal && g->flip_vertical) ? 180 : 0)) % 360;
	return g->out.width > 0 && g->out.height > 0;
}

static CVPixelBufferRef
composed(CVPixelBufferRef from, const struct preview_geometry *g)
{
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	static CVPixelBufferPoolRef pool;
	static size_t pool_w, pool_h;
	static OSType pool_format;
	static struct preview_geometry told;
	static long told_w, told_h;
	static unsigned lines;
	OSType format = CVPixelBufferGetPixelFormatType(from);
	long w = (long)CVPixelBufferGetWidth(from), h = (long)CVPixelBufferGetHeight(from), part = h, cw, ch, x, y;
	long bw = g->before.width, bh = g->before.height;
	CVPixelBufferRef to = NULL;

	if ((format != '420v' && format != '420f') || w < 16 || h < 16) {
		static bool said;

		if (!said) {
			said = true;
			say("hakios: cameracaptured: preview geometry: a %ldx%ld buffer of format 0x%08x is passed on as it is\n", w, h,
			    (unsigned)format);
		}
		return NULL;
	}
	if (bw >= bh && g->aspect * (double)h > (double)w * 1.01) {
		part = (long)((double)w / g->aspect) & ~1L;
	}
	if (bw * part >= bh * w) {
		ch = part;
		cw = (part * bw + bh / 2) / bh & ~1L;
	} else {
		cw = w;
		ch = (w * bh + bw / 2) / bw & ~1L;
	}
	if (cw < 16 || ch < 16 || cw > 8192 || ch > 8192) {
		return NULL;
	}
	x = (cw - w) / 2 + lround((g->centre.x - 0.5) * (double)cw);
	x = x >= 0 ? x & ~1L : -(-x & ~1L);
	y = (ch - h) / 2;
	y = y >= 0 ? y & ~1L : -(-y & ~1L);

	pthread_mutex_lock(&lock);
	if ((memcmp(&told, g, sizeof(told)) != 0 || told_w != w || told_h != h) && lines++ < 60) {
		bool quarter = g->degrees % 180 != 0;
		double sx = (double)bw / (double)cw, sy = (double)bh / (double)ch;

		told = *g;
		told_w = w;
		told_h = h;
		say("hakios: cameracaptured: preview geometry: the camera's %ldx%ld %s in %ldx%ld at %ld,%ld, turned %d%s -> %dx%d: on the "
		    "screen the picture is %.0fx%.0f, a circle %.3f as wide as high (stitcher: %d degrees, flips %d %d, aspect %.4f, "
		    "centre %.4f,%.4f)\n", w, h, format == '420v' ? "420v" : "420f", cw, ch, x, y, g->turn,
		    g->reversed ? ", rows reversed" : "", g->out.width, g->out.height, quarter ? h * sy : w * sx, quarter ? w * sx : h * sy,
		    quarter ? sy / sx : sx / sy, g->degrees, g->flip_horizontal, g->flip_vertical, g->aspect, g->centre.x, g->centre.y);
	}
	if (cw == w && ch == h && x == 0 && y == 0 && !g->reversed) {
		pthread_mutex_unlock(&lock);
		return NULL;
	}
	if (pool == NULL || pool_w != (size_t)cw || pool_h != (size_t)ch || pool_format != format) {
		int32_t wi = (int32_t)cw, hi = (int32_t)ch, fi = (int32_t)format;
		CFNumberRef nw = CFNumberCreate(NULL, kCFNumberSInt32Type, &wi), nh = CFNumberCreate(NULL, kCFNumberSInt32Type, &hi),
		    nf = CFNumberCreate(NULL, kCFNumberSInt32Type, &fi);
		CFDictionaryRef surface = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);
		const void *keys[] = { kCVPixelBufferWidthKey, kCVPixelBufferHeightKey, kCVPixelBufferPixelFormatTypeKey,
			kCVPixelBufferIOSurfacePropertiesKey };
		const void *values[] = { nw, nh, nf, surface };
		CFDictionaryRef want = CFDictionaryCreate(NULL, keys, values, 4, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);

		if (pool != NULL) {
			CVPixelBufferPoolRelease(pool);
			pool = NULL;
		}
		if (CVPixelBufferPoolCreate(NULL, NULL, want, &pool) != kCVReturnSuccess) {
			pool = NULL;
		}
		CFRelease(want);
		CFRelease(surface);
		CFRelease(nw);
		CFRelease(nh);
		CFRelease(nf);
		pool_w = (size_t)cw;
		pool_h = (size_t)ch;
		pool_format = format;
	}
	if (pool == NULL || CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &to) != kCVReturnSuccess) {
		to = NULL;
	}
	pthread_mutex_unlock(&lock);
	if (to == NULL) {
		return NULL;
	}
	if (CVPixelBufferLockBaseAddress(from, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
		CVPixelBufferRelease(to);
		return NULL;
	}
	if (CVPixelBufferLockBaseAddress(to, 0) != kCVReturnSuccess) {
		CVPixelBufferUnlockBaseAddress(from, kCVPixelBufferLock_ReadOnly);
		CVPixelBufferRelease(to);
		return NULL;
	}
	long left = x > 0 ? x : 0, right = x + (w & ~1L) < cw ? x + (w & ~1L) : cw, into = left - x;

	for (size_t plane = 0; plane < 2; plane++) {
		uint8_t *d = CVPixelBufferGetBaseAddressOfPlane(to, plane);
		const uint8_t *s = CVPixelBufferGetBaseAddressOfPlane(from, plane);
		size_t ds = CVPixelBufferGetBytesPerRowOfPlane(to, plane), ss = CVPixelBufferGetBytesPerRowOfPlane(from, plane);
		long rows = plane ? ch / 2 : ch, top = plane ? y / 2 : y, high = plane ? h / 2 : h;
		int black = plane ? 128 : format == '420v' ? 16 : 0;

		if (d == NULL || s == NULL) {
			break;
		}
		for (long r = 0; r < rows; r++) {
			uint8_t *line = d + (size_t)(g->reversed ? rows - 1 - r : r) * ds;

			if (r < top || r >= top + high || right <= left) {
				memset(line, black, (size_t)cw);
				continue;
			}
			memset(line, black, (size_t)left);
			memcpy(line + left, s + (size_t)(r - top) * ss + into, (size_t)(right - left));
			memset(line + right, black, (size_t)(cw - right));
		}
	}
	CVPixelBufferUnlockBaseAddress(to, 0);
	CVPixelBufferUnlockBaseAddress(from, kCVPixelBufferLock_ReadOnly);
	CVBufferPropagateAttachments(from, to);
	return to;
}

static void
stitcher_render(id self, SEL selector, void *sample_buffer, id input)
{
	CMSampleBufferRef sb = (CMSampleBufferRef)sample_buffer, made = NULL;
	CVPixelBufferRef from = sb != NULL ? (CVPixelBufferRef)CMSampleBufferGetImageBuffer(sb) : NULL, to = NULL;
	CMVideoFormatDescriptionRef description = NULL;
	CMSampleTimingInfo timing;
	struct preview_geometry g;

	if (from != NULL && geometry(self, &g)) {
		to = composed(from, &g);
	}
	if (to != NULL && CMSampleBufferGetSampleTimingInfo(sb, 0, &timing) == 0 &&
	    CMVideoFormatDescriptionCreateForImageBuffer(NULL, to, &description) == 0 &&
	    CMSampleBufferCreateReadyWithImageBuffer(NULL, to, description, &timing, &made) == 0) {
		for (uint32_t mode = 0; mode < 2; mode++) {
			CFDictionaryRef d = CMCopyDictionaryOfAttachments(NULL, sb, mode);

			if (d != NULL) {
				CMSetAttachments(made, d, mode);
				CFRelease(d);
			}
		}
	}
	gnr_render(self, selector, made != NULL ? (void *)made : sample_buffer, input);
	if (made != NULL) {
		CFRelease(made);
	}
	if (description != NULL) {
		CFRelease(description);
	}
	if (to != NULL) {
		CVPixelBufferRelease(to);
	}
}

static void
set_crop_mode(id self, SEL sel, int mode)
{
	struct preview_geometry g;
	CFStringRef name;
	id stitcher;
	long width;
	int degrees;

	original_set_crop_mode(self, sel, mode == 1 ? 0 : mode);
	if (mode != 1) {
		return;
	}
	name = (CFStringRef)((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("name"));
	if (name == NULL || !CFEqual(name, CFSTR("Preview Scaler"))) {
		return;
	}
	width = ((long (*)(id, SEL))objc_msgSend)(self, sel_registerName("outputWidth"));
	degrees = ((int (*)(id, SEL))objc_msgSend)(self, sel_registerName("rotationDegrees"));
	if (width != 0 || degrees != 0) {
		say("hakios: cameracaptured: a Preview Scaler without a stitcher: %ld wide, turned %d: left as the graph made it\n", width,
		    degrees);
		return;
	}
	pthread_mutex_lock(&stitcher_lock);
	stitcher = preview_stitcher != nil ? objc_retain(preview_stitcher) : nil;
	pthread_mutex_unlock(&stitcher_lock);
	if (stitcher == nil || !geometry(stitcher, &g)) {
		g.degrees = g.turn = 90;
		g.reversed = false;
	}
	if (stitcher != nil) {
		objc_release(stitcher);
	}
	((void (*)(id, SEL, int))objc_msgSend)(self, sel_registerName("setRotationDegrees:"), g.turn);
	say("hakios: cameracaptured: the Preview Scaler turns by %d (the stitcher's %d degrees%s)\n", g.turn, g.degrees,
	    g.reversed ? ", mirrored" : "");
}

static void
preview_path(void)
{
	IMP crop, rotation;

	if (replace("BWPreviewStitcherNode", "setRotationDegrees:", "v@:i", (IMP)stitcher_set_rotation, &rotation)) {
		original_stitcher_rotation = (rotation_fn)rotation;
	}

	if (replace("BWPixelTransferNode", "setCropMode:", "v@:i", (IMP)set_crop_mode, &crop)) {
		original_set_crop_mode = (crop_mode_fn)crop;
	}
}

/* CMCapture may come after this library: the methods are replaced once its classes are there */
static void
image_added(__unused const struct mach_header *header, __unused intptr_t slide)
{
	static bool done;

	if (done || objc_getClass("FigFlashlightLocal") == NULL || objc_getClass("BWFigCaptureDeviceVendor") == NULL) {
		return;
	}
	done = true;
	if (torch >= 0) {
		flashlight_init();
	}
	if (camera) {
		camera_init();
	}
}

__attribute__((constructor)) static void
capture_init(void)
{
	int saved = dup(2);
	if (saved >= 0) {
		fcntl(saved, F_SETFD, FD_CLOEXEC);
		hakios_camera_log = saved;
	}
	torch = open("/dev/hakios-torch", O_WRONLY);
	camera = access("/dev/hakios-camera", F_OK) == 0;
	if (torch < 0 && !camera) {
		return;                 /* neither a flashlight (torch=3) nor a camera (cam=5) in the kernel: Apple's code */
	}
	_dyld_register_func_for_add_image(image_added);
}

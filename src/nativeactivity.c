/* NativeActivity emulation for Angry Birds Go! 1.8.7.  1.8.7 is built on
 * android_native_app_glue: ANativeActivity_onCreate() starts the game's own thread
 * (android_main), which waits for commands on a pipe and for input on an AInputQueue, both
 * through an ALooper, and renders through EGL. This file provides those pieces: - in-
 * memory pipes behind fake file descriptors (pipe/read/write/close), - ALooper (polling
 * the pipes and the input queue), - AInputQueue + AInputEvent/AMotionEvent/AKeyEvent built
 * from Vita input, - AConfiguration (language from the Vita settings), dummy sensors, -
 * EGL on top of vitaGL: the thread that makes the window surface current becomes the
 * render thread, and eglSwapBuffers runs the loader's frame hook (texture queue, overlays,
 * timing) before vglSwapBuffers */
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/apputil.h>
#include <psp2/system_param.h>
#include <kubridge.h>
#include <vitaGL.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>

#include "config.h"
#include "util.h"
#include "so_util.h"
#include "FalsoJNI.h"

/* ---------------------------------------------------------------- pipes --- */
#define NA_FD_BASE 0x7F00
#define NA_PIPES 8
typedef struct { uint8_t buf[512]; int r, w, n, used; pthread_mutex_t m; pthread_cond_t c; } na_pipe_t;
static na_pipe_t pipes[NA_PIPES];
static pthread_mutex_t pipes_lock = PTHREAD_MUTEX_INITIALIZER;

static na_pipe_t *pipe_of(int fd) {
	if (fd < NA_FD_BASE || fd >= NA_FD_BASE + NA_PIPES * 2) return NULL;
	na_pipe_t *p = &pipes[(fd - NA_FD_BASE) / 2];
	return p->used ? p : NULL;
}
int na_pipe(int fds[2]) {
	pthread_mutex_lock(&pipes_lock);
	for (int i = 0; i < NA_PIPES; i++) {
		if (!pipes[i].used) {
			memset(&pipes[i], 0, sizeof(pipes[i]));
			pthread_mutex_init(&pipes[i].m, NULL);
			pthread_cond_init(&pipes[i].c, NULL);
			pipes[i].used = 1;
			fds[0] = NA_FD_BASE + i * 2;
			fds[1] = NA_FD_BASE + i * 2 + 1;
			pthread_mutex_unlock(&pipes_lock);
			L("NativeActivity: pipe -> %d/%d", fds[0], fds[1]);
			return 0;
		}
	}
	pthread_mutex_unlock(&pipes_lock);
	return -1;
}
static int pipe_ready(na_pipe_t *p) {
	pthread_mutex_lock(&p->m);
	int n = p->n;
	pthread_mutex_unlock(&p->m);
	return n > 0;
}
int na_read(int fd, void *buf, size_t len) {
	na_pipe_t *p = pipe_of(fd);
	if (!p) return read(fd, buf, len);
	pthread_mutex_lock(&p->m);
	while (p->n == 0) pthread_cond_wait(&p->c, &p->m);
	size_t k = 0;
	while (k < len && p->n > 0) {
		((uint8_t *)buf)[k++] = p->buf[p->r];
		p->r = (p->r + 1) % sizeof(p->buf);
		p->n--;
	}
	pthread_mutex_unlock(&p->m);
	return (int)k;
}
int na_write(int fd, const void *buf, size_t len) {
	na_pipe_t *p = pipe_of(fd);
	if (!p) return write(fd, buf, len);
	pthread_mutex_lock(&p->m);
	size_t k = 0;
	while (k < len && p->n < (int)sizeof(p->buf)) {
		p->buf[p->w] = ((const uint8_t *)buf)[k++];
		p->w = (p->w + 1) % sizeof(p->buf);
		p->n++;
	}
	pthread_cond_broadcast(&p->c);
	pthread_mutex_unlock(&p->m);
	return (int)k;
}
int na_close(int fd) {
	na_pipe_t *p = pipe_of(fd);
	if (!p) { extern void abgo_fd_closed(int); abgo_fd_closed(fd); return close(fd); }
	return 0;   /* pipes live for the whole run */
}

/* ----------------------------------------------------------- input queue -- */
typedef struct {
	int type, source, action, keycode, count;
	int ids[10];
	float x[10], y[10];
	int64_t down_time, event_time;
} na_event;

typedef struct ALooper ALooper;
typedef struct AInputQueue {
	na_event ev[128];
	int r, w;
	pthread_mutex_t m;
	ALooper *looper;
} AInputQueue;

static AInputQueue the_queue;

static int queue_has_events(AInputQueue *q) {
	pthread_mutex_lock(&q->m);
	int has = q->r != q->w;
	pthread_mutex_unlock(&q->m);
	return has;
}
static void queue_push(const na_event *e) {
	AInputQueue *q = &the_queue;
	pthread_mutex_lock(&q->m);
	int next = (q->w + 1) % 128;
	if (next != q->r) { q->ev[q->w] = *e; q->w = next; }
	pthread_mutex_unlock(&q->m);
}
int na_AInputQueue_getEvent(AInputQueue *q, na_event **out) {
	pthread_mutex_lock(&q->m);
	if (q->r == q->w) { pthread_mutex_unlock(&q->m); return -1; }
	na_event *e = malloc(sizeof(*e));
	*e = q->ev[q->r];
	q->r = (q->r + 1) % 128;
	pthread_mutex_unlock(&q->m);
	*out = e;
	return 0;
}
int na_AInputQueue_preDispatchEvent(AInputQueue *q, na_event *e) { (void)q; (void)e; return 0; }
void na_AInputQueue_finishEvent(AInputQueue *q, na_event *e, int handled) { (void)q; (void)handled; free(e); }
int na_AInputQueue_hasEvents(AInputQueue *q) { return queue_has_events(q) ? 1 : 0; }

int na_AInputEvent_getType(na_event *e) { return e->type; }
int na_AInputEvent_getSource(na_event *e) { return e->source; }
int na_AInputEvent_getDeviceId(na_event *e) { (void)e; return 1; }
int na_AKeyEvent_getAction(na_event *e) { return e->action; }
int na_AKeyEvent_getKeyCode(na_event *e) { return e->keycode; }
int na_AMotionEvent_getAction(na_event *e) { return e->action; }
int na_AMotionEvent_getFlags(na_event *e) { (void)e; return 0; }
int na_AMotionEvent_getMetaState(na_event *e) { (void)e; return 0; }
int na_AMotionEvent_getEdgeFlags(na_event *e) { (void)e; return 0; }
int64_t na_AMotionEvent_getDownTime(na_event *e) { return e->down_time; }
int64_t na_AMotionEvent_getEventTime(na_event *e) { return e->event_time; }
float na_AMotionEvent_getXPrecision(na_event *e) { (void)e; return 1.0f; }
float na_AMotionEvent_getYPrecision(na_event *e) { (void)e; return 1.0f; }
size_t na_AMotionEvent_getPointerCount(na_event *e) { return e->count; }
int na_AMotionEvent_getPointerId(na_event *e, size_t i) { return i < 10 ? e->ids[i] : 0; }
float na_AMotionEvent_getX(na_event *e, size_t i) { return i < 10 ? e->x[i] : 0; }
float na_AMotionEvent_getY(na_event *e, size_t i) { return i < 10 ? e->y[i] : 0; }
float na_AMotionEvent_getPressure(na_event *e, size_t i) { (void)e; (void)i; return 1.0f; }
float na_AMotionEvent_getSize(na_event *e, size_t i) { (void)e; (void)i; return 0.1f; }
float na_AMotionEvent_getTouchMajor(na_event *e, size_t i) { (void)e; (void)i; return 8.0f; }
float na_AMotionEvent_getTouchMinor(na_event *e, size_t i) { (void)e; (void)i; return 8.0f; }
float na_AMotionEvent_getToolMajor(na_event *e, size_t i) { (void)e; (void)i; return 8.0f; }
float na_AMotionEvent_getToolMinor(na_event *e, size_t i) { (void)e; (void)i; return 8.0f; }
float na_AMotionEvent_getOrientation(na_event *e, size_t i) { (void)e; (void)i; return 0.0f; }

/* ---------------------------------------------------------------- looper -- */
typedef struct { int fd, ident, events; void *data; } na_fdreg;
struct ALooper {
	na_fdreg fds[8];
	int nfds;
	AInputQueue *queue;
	int queue_ident;
	void *queue_data;
};
static __thread ALooper *tls_looper;

ALooper *na_ALooper_prepare(int opts) {
	(void)opts;
	if (!tls_looper) tls_looper = calloc(1, sizeof(ALooper));
	return tls_looper;
}
ALooper *na_ALooper_forThread(void) { return tls_looper; }
int na_ALooper_addFd(ALooper *l, int fd, int ident, int events, void *cb, void *data) {
	(void)cb;
	if (!l) return -1;
	for (int i = 0; i < l->nfds; i++)
		if (l->fds[i].fd == fd) { l->fds[i].ident = ident; l->fds[i].events = events; l->fds[i].data = data; return 1; }
	if (l->nfds >= 8) return -1;
	l->fds[l->nfds++] = (na_fdreg){ fd, ident, events, data };
	return 1;
}
void na_AInputQueue_attachLooper(AInputQueue *q, ALooper *l, int ident, void *cb, void *data) {
	(void)cb;
	q->looper = l;
	if (l) { l->queue = q; l->queue_ident = ident; l->queue_data = data; }
	L("NativeActivity: cola de entrada enganchada al looper (ident %d)", ident);
}
void na_AInputQueue_detachLooper(AInputQueue *q) {
	if (q->looper) q->looper->queue = NULL;
	q->looper = NULL;
}
/* ALOOPER_POLL_TIMEOUT = -3 */
int na_ALooper_pollAll(int timeout_ms, int *out_fd, int *out_events, void **out_data) {
	ALooper *l = tls_looper;
	if (!l) return -4;
	uint64_t start = sceKernelGetProcessTimeWide();
	for (;;) {
		for (int i = 0; i < l->nfds; i++) {
			na_pipe_t *p = pipe_of(l->fds[i].fd);
			if (p && pipe_ready(p)) {
				if (out_fd) *out_fd = l->fds[i].fd;
				if (out_events) *out_events = 1;   /* ALOOPER_EVENT_INPUT */
				if (out_data) *out_data = l->fds[i].data;
				return l->fds[i].ident;
			}
		}
		if (l->queue && queue_has_events(l->queue)) {
			if (out_fd) *out_fd = -1;
			if (out_events) *out_events = 1;
			if (out_data) *out_data = l->queue_data;
			return l->queue_ident;
		}
		if (timeout_ms == 0) return -3;
		if (timeout_ms > 0 && sceKernelGetProcessTimeWide() - start >= (uint64_t)timeout_ms * 1000) return -3;
		sceKernelDelayThread(1000);
	}
}
int na_ALooper_pollOnce(int t, int *fd, int *ev, void **d) { return na_ALooper_pollAll(t, fd, ev, d); }

/* --------------------------------------------------------- configuration -- */
typedef struct { char lang[2], country[2]; } AConfiguration;
static void system_locale(char lang[2], char country[2]) {
	int v = 1;
	sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_LANG, &v);
	static const char *map[][2] = {
		{ "ja", "JP" }, { "en", "US" }, { "fr", "FR" }, { "es", "ES" }, { "de", "DE" }, { "it", "IT" }, { "nl", "NL" },
		{ "pt", "PT" }, { "ru", "RU" }, { "ko", "KR" }, { "zh", "TW" }, { "zh", "CN" }, { "fi", "FI" }, { "sv", "SE" },
		{ "da", "DK" }, { "no", "NO" }, { "pl", "PL" }, { "pt", "BR" }, { "en", "GB" }, { "tr", "TR" },
	};
	if (v < 0 || v >= (int)(sizeof(map) / sizeof(map[0]))) v = 1;
	memcpy(lang, map[v][0], 2);
	memcpy(country, map[v][1], 2);
}
AConfiguration *na_AConfiguration_new(void) {
	AConfiguration *c = calloc(1, sizeof(*c));
	system_locale(c->lang, c->country);
	return c;
}
void na_AConfiguration_delete(AConfiguration *c) { free(c); }
void na_AConfiguration_fromAssetManager(AConfiguration *c, void *am) { (void)am; if (c) system_locale(c->lang, c->country); }
void na_AConfiguration_getLanguage(AConfiguration *c, char *out) { memcpy(out, c->lang, 2); }
void na_AConfiguration_getCountry(AConfiguration *c, char *out) { memcpy(out, c->country, 2); }

/* --------------------------------------------------------------- sensors -- */
/* No sensors are reported as available data: the queue never returns events. */
static int fake_sensor = 1, fake_manager = 1, fake_sensor_queue = 1;
void *na_ASensorManager_getInstance(void) { return &fake_manager; }
void *na_ASensorManager_getDefaultSensor(void *m, int type) { (void)m; (void)type; return &fake_sensor; }
int na_ASensorManager_getSensorList(void *m, void ***list) {
	(void)m;
	static void *one[1] = { &fake_sensor };
	if (list) *list = one;
	return 1;
}
void *na_ASensorManager_createEventQueue(void *m, ALooper *l, int ident, void *cb, void *data) {
	(void)m; (void)l; (void)ident; (void)cb; (void)data;
	return &fake_sensor_queue;
}
int na_ASensorManager_destroyEventQueue(void *m, void *q) { (void)m; (void)q; return 0; }
int na_ASensorEventQueue_enableSensor(void *q, void *s) { (void)q; (void)s; return 0; }
int na_ASensorEventQueue_disableSensor(void *q, void *s) { (void)q; (void)s; return 0; }
int na_ASensorEventQueue_setEventRate(void *q, void *s, int us) { (void)q; (void)s; (void)us; return 0; }
int na_ASensorEventQueue_getEvents(void *q, void *ev, size_t n) { (void)q; (void)ev; (void)n; return 0; }
int na_ASensor_getType(void *s) { (void)s; return 1; }   /* ASENSOR_TYPE_ACCELEROMETER */
int na_ASensor_getMinDelay(void *s) { (void)s; return 10000; }

/* -------------------------------------------------------- misc / bitmaps -- */
int na_AndroidBitmap_getInfo(void *env, void *bmp, void *info) { (void)env; (void)bmp; (void)info; return -1; }
int na_AndroidBitmap_lockPixels(void *env, void *bmp, void **px) { (void)env; (void)bmp; if (px) *px = NULL; return -1; }
void na_ANativeActivity_finish(void *a) {
	(void)a;
	L("NativeActivity: el juego pidio cerrarse (ANativeActivity_finish)");
	sceKernelExitProcess(0);
}
int na___srget(FILE *f) { return fgetc(f); }
void na_cacheflush(long start, long end, long flags) { (void)flags; kuKernelFlushCaches((void *)start, end - start); }
int na_sched_get_priority_max(int p) { (void)p; return 99; }
int na_sched_get_priority_min(int p) { (void)p; return 1; }
void na_glGetTexParameteriv(GLenum target, GLenum pname, GLint *params) { (void)target; (void)pname; if (params) *params = 0; }

/* ------------------------------------------------------------------- EGL -- */
#define NA_SURFACE ((void *)0x5F1)
static int ctx_count = 0;
static __thread void *tls_ctx = NULL, *tls_surf = NULL;
void *na_eglCreateContext(void *d, void *cfg, void *share, const int *attr) {
	(void)d; (void)cfg; (void)share; (void)attr;
	ctx_count++;
	L("NativeActivity: eglCreateContext #%d", ctx_count);
	return (void *)(uintptr_t)(0xC0 + ctx_count);
}
void *na_eglCreateWindowSurface(void *d, void *cfg, void *win, const int *attr) {
	(void)d; (void)cfg; (void)win; (void)attr;
	return NA_SURFACE;
}
extern void gl_threads_init(void);
int na_eglMakeCurrent(void *d, void *draw, void *read, void *ctx) {
	(void)d; (void)read;
	tls_ctx = ctx; tls_surf = draw;
	if (draw == NA_SURFACE && ctx) {
		gl_threads_init();   /* this thread now owns vitaGL */
		L("NativeActivity: hilo de dibujo = %08X", (unsigned)sceKernelGetThreadId());
	}
	return 1;
}
void *na_eglGetCurrentContext(void) { return tls_ctx; }
void *na_eglGetCurrentSurface(int which) { (void)which; return tls_surf; }
int na_eglBindAPI(int api) { (void)api; return 1; }
int na_eglTerminate(void *d) { (void)d; return 1; }
int na_eglDestroyContext(void *d, void *c) { (void)d; (void)c; return 1; }
int na_eglDestroySurface(void *d, void *s) { (void)d; (void)s; return 1; }
int na_eglSurfaceAttrib(void *d, void *s, int a, int v) { (void)d; (void)s; (void)a; (void)v; return 1; }
int na_eglSwapInterval(void *d, int i) { (void)d; (void)i; return 1; }
extern void frame_hook_187(void);
int na_eglSwapBuffers(void *d, void *s) {
	(void)d; (void)s;
	frame_hook_187();
	return 1;
}

/* ------------------------------------------------------------- activity -- */
typedef struct ANativeActivityCallbacks {
	void (*onStart)(void *);
	void (*onResume)(void *);
	void *(*onSaveInstanceState)(void *, size_t *);
	void (*onPause)(void *);
	void (*onStop)(void *);
	void (*onDestroy)(void *);
	void (*onWindowFocusChanged)(void *, int);
	void (*onNativeWindowCreated)(void *, void *);
	void (*onNativeWindowResized)(void *, void *);
	void (*onNativeWindowRedrawNeeded)(void *, void *);
	void (*onNativeWindowDestroyed)(void *, void *);
	void (*onInputQueueCreated)(void *, AInputQueue *);
	void (*onInputQueueDestroyed)(void *, AInputQueue *);
	void (*onContentRectChanged)(void *, const void *);
	void (*onConfigurationChanged)(void *);
	void (*onLowMemory)(void *);
} ANativeActivityCallbacks;

typedef struct ANativeActivity {
	ANativeActivityCallbacks *callbacks;
	void *vm;
	void *env;
	void *clazz;
	const char *internalDataPath;
	const char *externalDataPath;
	int32_t sdkVersion;
	void *instance;
	void *assetManager;
	const char *obbPath;
} ANativeActivity;

static ANativeActivityCallbacks callbacks;
static ANativeActivity activity;
static int fake_window = 0x77;

void na_start(so_module *mod) {
	void (*onCreate)(ANativeActivity *, void *, size_t) = (void *)so_symbol(mod, "ANativeActivity_onCreate");
	if (!onCreate) fatal_error("libABK.so no tiene ANativeActivity_onCreate");
	pthread_mutex_init(&the_queue.m, NULL);
	activity.callbacks = &callbacks;
	activity.vm = &jvm;
	activity.env = &jni;
	activity.clazz = (void *)0xAC71;            /* fake activity object (FalsoJNI) */
	activity.internalDataPath = FILES_PATH;
	activity.externalDataPath = EXTERN_PATH;
	activity.sdkVersion = 19;
	activity.assetManager = (void *)0xA55E7;    /* fake AssetManager (android.c) */
	activity.obbPath = DATA_PATH;
	L("NativeActivity: ANativeActivity_onCreate");
	onCreate(&activity, NULL, 0);
	L("NativeActivity: onStart");          if (callbacks.onStart) callbacks.onStart(&activity);
	L("NativeActivity: onResume");         if (callbacks.onResume) callbacks.onResume(&activity);
	L("NativeActivity: onInputQueueCreated");
	if (callbacks.onInputQueueCreated) callbacks.onInputQueueCreated(&activity, &the_queue);
	L("NativeActivity: onNativeWindowCreated");
	if (callbacks.onNativeWindowCreated) callbacks.onNativeWindowCreated(&activity, &fake_window);
	L("NativeActivity: onWindowFocusChanged");
	if (callbacks.onWindowFocusChanged) callbacks.onWindowFocusChanged(&activity, 1);
	L("NativeActivity: arrancado");
}

/* ---------------------------------------------------------- input events -- */
/* Called from the main thread with the current set of touches (ids/x/y). */
#define AINPUT_EVENT_TYPE_KEY 1
#define AINPUT_EVENT_TYPE_MOTION 2
#define AINPUT_SOURCE_TOUCHSCREEN 0x1002
#define AINPUT_SOURCE_KEYBOARD 0x101
static int prev_n = 0, prev_ids[10];
static float prev_x[10], prev_y[10];
static int64_t touch_down_time = 0;

static int64_t now_ns(void) { return (int64_t)sceKernelGetProcessTimeWide() * 1000; }
static void emit(int action, int n, const int *ids, const float *x, const float *y) {
	na_event e;
	memset(&e, 0, sizeof(e));
	e.type = AINPUT_EVENT_TYPE_MOTION;
	e.source = AINPUT_SOURCE_TOUCHSCREEN;
	e.action = action;
	e.count = n;
	for (int i = 0; i < n; i++) { e.ids[i] = ids[i]; e.x[i] = x[i]; e.y[i] = y[i]; }
	e.down_time = touch_down_time;
	e.event_time = now_ns();
	queue_push(&e);
}
void na_touch_frame(int n, const int *ids, const float *x, const float *y) {
	/* pointers that went up */
	for (int i = 0; i < prev_n; i++) {
		int still = 0;
		for (int j = 0; j < n; j++) if (ids[j] == prev_ids[i]) still = 1;
		if (!still) {
			int action = prev_n == 1 ? 1 /* UP */ : (6 /* POINTER_UP */ | (i << 8));
			emit(action, prev_n, prev_ids, prev_x, prev_y);
			for (int k = i; k < prev_n - 1; k++) { prev_ids[k] = prev_ids[k + 1]; prev_x[k] = prev_x[k + 1]; prev_y[k] = prev_y[k + 1]; }
			prev_n--; i--;
		}
	}
	/* movement of the pointers that stay */
	int moved = 0;
	for (int i = 0; i < prev_n; i++)
		for (int j = 0; j < n; j++)
			if (ids[j] == prev_ids[i] && (x[j] != prev_x[i] || y[j] != prev_y[i])) { prev_x[i] = x[j]; prev_y[i] = y[j]; moved = 1; }
	if (moved) emit(2 /* MOVE */, prev_n, prev_ids, prev_x, prev_y);
	/* new pointers */
	for (int j = 0; j < n && prev_n < 10; j++) {
		int known = 0;
		for (int i = 0; i < prev_n; i++) if (prev_ids[i] == ids[j]) known = 1;
		if (known) continue;
		if (prev_n == 0) touch_down_time = now_ns();
		prev_ids[prev_n] = ids[j]; prev_x[prev_n] = x[j]; prev_y[prev_n] = y[j]; prev_n++;
		int action = prev_n == 1 ? 0 /* DOWN */ : (5 /* POINTER_DOWN */ | ((prev_n - 1) << 8));
		emit(action, prev_n, prev_ids, prev_x, prev_y);
	}
}
void na_key(int keycode, int down) {
	na_event e;
	memset(&e, 0, sizeof(e));
	e.type = AINPUT_EVENT_TYPE_KEY;
	e.source = AINPUT_SOURCE_KEYBOARD;
	e.action = down ? 0 : 1;
	e.keycode = keycode;
	e.down_time = e.event_time = now_ns();
	queue_push(&e);
}

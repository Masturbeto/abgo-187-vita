#include <psp2/kernel/clib.h>
#include <kubridge.h>
/* Angry Birds Go! 1.8.7 loader for PS Vita. Loads libABK.so with so_util, emulates Java
 * with FalsoJNI and runs the game as an Android NativeActivity. */
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/io/stat.h>
#include <psp2/touch.h>
#include <psp2/ctrl.h>
#include <psp2/power.h>
#include <psp2/apputil.h>
#include <vitaGL.h>
#include <vitashark.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/rtc.h>
#include <strings.h>
#include <malloc.h>
#include <math.h>

#include "config.h"
#include "util.h"
#include "android.h"
#include "so_util.h"
#include "FalsoJNI.h"

int _newlib_heap_size_user = 248 * 1024 * 1024; /* needs ATTRIBUTE2=12 (extended memory) */
unsigned int sceUserMainThreadStackSize = 4 * 1024 * 1024;

extern so_default_dynlib default_dynlib[];
extern int default_dynlib_count;
void java_init(void);
void gl_threads_init(void);
void gl_process_queue(void);

static so_module abk_mod;
so_module *loaded_modules[1];
int loaded_modules_count = 0;

static void load_lib(so_module *mod, const char *name, uintptr_t addr) {
	char path[256];
	snprintf(path, sizeof(path), "%s/%s", LIB_PATH, name);
	L("Cargando %s en 0x%08X", name, (unsigned)addr);
	int r = so_file_load(mod, path, addr);
	if (r < 0)
		fatal_error("No se pudo cargar %s (0x%08X). Revisa que kubridge este instalado.", name, r);
	so_relocate(mod);
	so_resolve(mod, default_dynlib, default_dynlib_count * sizeof(so_default_dynlib), 0);
	loaded_modules[loaded_modules_count++] = mod;
}

static void call_jni_onload(so_module *mod, const char *name) {
	int (*onload)(JavaVM *, void *) = (void *)so_symbol(mod, "JNI_OnLoad");
	if (onload) {
		L("JNI_OnLoad(%s)", name);
		int v = onload(&jvm, NULL);
		L("JNI_OnLoad(%s) = 0x%X", name, v);
	}
}

/* ------------------------------------------------- physical buttons -- */
/* Buttons press the on-screen controls with extra pointers (ids 4..7), at 960x544 */
#define BTN_SLING 4
#define BTN_LEFT 5
#define BTN_RIGHT 6
#define BTN_ACTION 7
static int vbtn_down[8];
static float vbtn_x[8], vbtn_y[8];
/* NativeActivity: the input loop sends these fingers with the real ones */
extern void na_key(int keycode, int down);
static void vbtn(jclass clazz, int id, int want, float x, float y) {
	(void)clazz;
	vbtn_down[id] = want;
	vbtn_x[id] = x; vbtn_y[id] = y;
}
static void back_key(jclass clazz, int down) { (void)clazz; na_key(4 /* AKEYCODE_BACK */, down); }
#define HAVE_BACK 1
/* Two modes, picked from the current screen name: menu (cursor) and race. SELECT switches
 * by hand. */
static float cur_x = 480, cur_y = 272;
static uint64_t cur_until = 0;   
static int race_auto = 0, mode_flip = 0;
static int name_has(const char *s, const char *w) {   /* case-insensitive strstr */
	size_t n = strlen(w);
	for (; *s; s++) if (!strncasecmp(s, w, n)) return 1;
	return 0;
}
static int cursor_visible(void) { return !(race_auto ^ mode_flip); }

static void handle_buttons(jclass clazz) {
	SceCtrlData pad;
	if (sceCtrlPeekBufferPositive(0, &pad, 1) < 0) return;
	unsigned b = pad.buttons;
	static unsigned prev_b = 0;
	unsigned pressed = b & ~prev_b;
	prev_b = b;
	uint64_t now = sceKernelGetProcessTimeWide();
	if (pressed & SCE_CTRL_SELECT) {
		mode_flip ^= 1;
		L("controles: modo %s (cambiado con SELECT)", cursor_visible() ? "menu" : "carrera");
	}
	int was_visible = cursor_visible();
	float mx = 0, my = 0;
	if (was_visible) {
		int rx = (int)pad.rx - 128, ry = (int)pad.ry - 128;
		if (rx * rx + ry * ry > 35 * 35) { mx += rx * 0.09f; my += ry * 0.09f; }
		int lx = (int)pad.lx - 128, ly = (int)pad.ly - 128;
		if (lx * lx + ly * ly > 35 * 35) { mx += lx * 0.09f; my += ly * 0.09f; }
		if (b & SCE_CTRL_LEFT) mx -= 8;
		if (b & SCE_CTRL_RIGHT) mx += 8;
		if (b & SCE_CTRL_UP) my -= 8;
		if (b & SCE_CTRL_DOWN) my += 8;
	}
	if (mx != 0 || my != 0) {
		cur_x += mx; cur_y += my;
		if (cur_x < 0) cur_x = 0; if (cur_x > SCREEN_W - 1) cur_x = SCREEN_W - 1;
		if (cur_y < 0) cur_y = 0; if (cur_y > SCREEN_H - 1) cur_y = SCREEN_H - 1;
		cur_until = now + 4000000ULL;
	}
	int cursor = cursor_visible();
	/* menu mode: L / R swipe the page (finger drags across the screen) */
	static int swipe = 0, swipe_dir = 0;
	if (cursor && !swipe && (pressed & (SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER))) {
		swipe_dir = (pressed & SCE_CTRL_RTRIGGER) ? -1 : 1;   /* R = next page: drag to the left */
		swipe = 1;
		cur_until = now + 4000000ULL;
	}
	if (swipe) {
		float sx = 480 - swipe_dir * 220 + swipe_dir * swipe * 44;   /* 10 steps of 44 px */
		vbtn(clazz, BTN_SLING, swipe <= 10, sx, 272);
		if (++swipe > 11) swipe = 0;
		return;
	}
	/* circle: hold to pull the slingshot back, aim with left/right, release to launch */
	static int sling = 0;
	static float sling_x = 480;
	int aim = 0;
	if (b & (SCE_CTRL_LEFT)) aim = -1;
	if (b & (SCE_CTRL_RIGHT)) aim = 1;
	if (pad.lx < 64) aim = -1;
	if (pad.lx > 192) aim = 1;
	static int back_down = 0;
	if (cursor && HAVE_BACK) {
		int want = (b & SCE_CTRL_CIRCLE) != 0;
		if (want != back_down) { back_key(clazz, want); back_down = want; }
		if (want) cur_until = now + 4000000ULL;
	} else if (back_down && HAVE_BACK) { back_key(clazz, 0); back_down = 0; }
	if ((b & SCE_CTRL_CIRCLE) && !cursor && !back_down) {
		if (!sling) sling_x = 480;
		if (sling < 30) sling++;
		sling_x += aim * 6;
		if (sling_x < 200) sling_x = 200; if (sling_x > 760) sling_x = 760;
	} else sling = 0;
	vbtn(clazz, BTN_SLING, sling > 0, sling_x, 300 + sling * 7);
	/* steering (not while aiming the slingshot, not in menu/cursor mode) */
	int left = !sling && !cursor && ((b & (SCE_CTRL_LEFT | SCE_CTRL_LTRIGGER)) || pad.lx < 64);
	int right = !sling && !cursor && ((b & (SCE_CTRL_RIGHT | SCE_CTRL_RTRIGGER)) || pad.lx > 192);
	vbtn(clazz, BTN_LEFT, left && !right, 83, 346);
	vbtn(clazz, BTN_RIGHT, right && !left, 877, 346);
	/* one pointer for cursor tap, pause/resume and ability */
	static int pause_frames = 0, paused = 0;
	static float pause_x = 33, pause_y = 38;
	if ((pressed & SCE_CTRL_START) && !vbtn_down[BTN_ACTION] && !pause_frames) {
		pause_frames = 4;
		if (!paused) { pause_x = 33; pause_y = 38; } else { pause_x = 103; pause_y = 130; }
		paused = !paused;
	}
	if (pause_frames) { pause_frames--; vbtn(clazz, BTN_ACTION, pause_frames > 0, pause_x, pause_y); }
	else if (cursor) {
		int tap = (b & SCE_CTRL_CROSS) != 0;
		if (tap) cur_until = sceKernelGetProcessTimeWide() + 4000000ULL;
		vbtn(clazz, BTN_ACTION, tap, cur_x, cur_y);
	} else vbtn(clazz, BTN_ACTION, (b & (SCE_CTRL_CROSS | SCE_CTRL_SQUARE)) != 0, 885, 185);
}

/* draws the cursor (a small ring) over the finished frame, then puts the
 * game's GL state back */
static GLuint cur_prog = 0, cur_tex = 0, cur_vbo = 0;
static GLint cur_loc_pos = -1;
static void draw_cursor(void) {
	if (!cursor_visible()) return;
	if (!cur_prog) {
		static const char *vs_src =
			"attribute vec2 a_pos;\nattribute vec2 a_uv;\nuniform vec2 u_at;\nvarying vec2 v_uv;\n"
			"void main() { v_uv = a_uv; gl_Position = vec4(a_pos + u_at, 0.0, 1.0); }\n";
		static const char *fs_src =
			"precision mediump float;\nuniform sampler2D u_tex;\nvarying vec2 v_uv;\n"
			"void main() { vec4 c = texture2D(u_tex, v_uv); if (c.a < 0.5) discard; gl_FragColor = c; }\n";
		GLuint vs = glCreateShader(GL_VERTEX_SHADER), fs = glCreateShader(GL_FRAGMENT_SHADER);
		glShaderSource(vs, 1, &vs_src, NULL); glCompileShader(vs);
		glShaderSource(fs, 1, &fs_src, NULL); glCompileShader(fs);
		cur_prog = glCreateProgram();
		glAttachShader(cur_prog, vs); glAttachShader(cur_prog, fs);
		glBindAttribLocation(cur_prog, 0, "a_pos");
		glBindAttribLocation(cur_prog, 1, "a_uv");
		glLinkProgram(cur_prog);
		cur_loc_pos = glGetUniformLocation(cur_prog, "u_at");
		/* 32x32 ring: white with a dark outline and a centre dot */
		static uint8_t px[32 * 32 * 4];
		for (int y = 0; y < 32; y++)
			for (int x = 0; x < 32; x++) {
				float dx = x - 15.5f, dy = y - 15.5f, d = sqrtf(dx * dx + dy * dy);
				uint8_t *p = px + (y * 32 + x) * 4;
				int white = (d > 10 && d < 13) || d < 2.5f;
				int dark = (d >= 9 && d <= 10) || (d >= 13 && d <= 14.5f) || (d >= 2.5f && d < 3.5f);
				p[0] = p[1] = p[2] = white ? 255 : 20;
				p[3] = (white || dark) ? 255 : 0;
			}
		glGenTextures(1, &cur_tex);
		glBindTexture(GL_TEXTURE_2D, cur_tex);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 32, 32, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
		const float w = 32.0f / SCREEN_W, h = 32.0f / SCREEN_H;   /* half size in clip space x2 */
		const float quad[] = { -w, h, 0, 0,  w, h, 1, 0,  -w, -h, 0, 1,  w, -h, 1, 1 };
		glGenBuffers(1, &cur_vbo);
		glBindBuffer(GL_ARRAY_BUFFER, cur_vbo);
		glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
	}
	GLint old_prog = 0, old_fb = 0, old_unit = GL_TEXTURE0, old_tex = 0, vp[4];
	glGetIntegerv(GL_CURRENT_PROGRAM, &old_prog);
	glGetIntegerv(GL_FRAMEBUFFER_BINDING, &old_fb);
	glGetIntegerv(GL_ACTIVE_TEXTURE, &old_unit);
	glGetIntegerv(GL_VIEWPORT, vp);
	GLboolean depth = glIsEnabled(GL_DEPTH_TEST), blend = glIsEnabled(GL_BLEND), cull = glIsEnabled(GL_CULL_FACE), sc = glIsEnabled(GL_SCISSOR_TEST);
	glActiveTexture(GL_TEXTURE0);
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &old_tex);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glViewport(0, 0, SCREEN_W, SCREEN_H);
	glDisable(GL_DEPTH_TEST); glDisable(GL_BLEND); glDisable(GL_CULL_FACE); glDisable(GL_SCISSOR_TEST);
	glUseProgram(cur_prog);
	glUniform2f(cur_loc_pos, cur_x / SCREEN_W * 2.0f - 1.0f, 1.0f - cur_y / SCREEN_H * 2.0f);
	glBindTexture(GL_TEXTURE_2D, cur_tex);
	glBindBuffer(GL_ARRAY_BUFFER, cur_vbo);
	for (int i = 2; i < 8; i++) glDisableVertexAttribArray(i);
	glEnableVertexAttribArray(0); glEnableVertexAttribArray(1);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (const void *)0);
	glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (const void *)8);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	/* restore */
	extern void glwrap_restore_state(void);
	glwrap_restore_state();
	glBindTexture(GL_TEXTURE_2D, old_tex);
	glActiveTexture(old_unit);
	glUseProgram(old_prog);
	glBindFramebuffer(GL_FRAMEBUFFER, old_fb);
	glViewport(vp[0], vp[1], vp[2], vp[3]);
	if (depth) glEnable(GL_DEPTH_TEST);
	if (blend) glEnable(GL_BLEND);
	if (cull) glEnable(GL_CULL_FACE);
	if (sc) glEnable(GL_SCISSOR_TEST);
}

/* ------------------------------------------------------- LiveArea sync -- */
/* Updates the LiveArea images in ur0:appmeta/<TITLEID>/ when ours changed */
static int file_size_of(const char *p) {
	SceIoStat st;
	return sceIoGetstat(p, &st) < 0 ? -1 : (int)st.st_size;
}
static int copy_file(const char *src, const char *dst) {
	FILE *in = fopen(src, "rb");
	if (!in) return -1;
	FILE *out = fopen(dst, "wb");
	if (!out) { fclose(in); return -2; }
	char buf[16384];
	size_t n;
	int ok = 1;
	while ((n = fread(buf, 1, sizeof(buf), in)) > 0)
		if (fwrite(buf, 1, n, out) != n) { ok = 0; break; }
	fclose(in);
	fclose(out);
	return ok ? 0 : -3;
}
static void sync_livearea(void) {
	static const char *files[][2] = {
		{ "app0:sce_sys/icon0.png", "ur0:appmeta/" TITLE_ID "/icon0.png" },
		{ "app0:sce_sys/livearea/contents/bg.png", "ur0:appmeta/" TITLE_ID "/livearea/contents/bg.png" },
		{ "app0:sce_sys/livearea/contents/startup.png", "ur0:appmeta/" TITLE_ID "/livearea/contents/startup.png" },
	};
	for (int i = 0; i < 3; i++) {
		int a = file_size_of(files[i][0]), b = file_size_of(files[i][1]);
		if (a <= 0 || a == b) continue;
		int r = copy_file(files[i][0], files[i][1]);
		L("LiveArea: %s -> %s = %d", files[i][0], files[i][1], r);
	}
}

/* ------------------------------------------------------- loading screen -- */
/* Shows app0:loading.rgb while the game boots */
static void show_loading_screen(void) {
	FILE *f = fopen("app0:loading.rgb", "rb");
	if (!f) return;
	uint8_t *px = malloc(960 * 544 * 3);
	int ok = px && fread(px, 1, 960 * 544 * 3, f) == 960 * 544 * 3;
	fclose(f);
	if (!ok) { free(px); return; }
	GLuint tex;
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 960, 544, 0, GL_RGB, GL_UNSIGNED_BYTE, px);
	free(px);
	/* glBegin/glVertex crash here, use a small program + VBO */
	static const char *vs_src =
		"attribute vec2 a_pos;\nattribute vec2 a_uv;\nvarying vec2 v_uv;\n"
		"void main() { v_uv = a_uv; gl_Position = vec4(a_pos, 0.0, 1.0); }\n";
	static const char *fs_src =
		"precision mediump float;\nuniform sampler2D u_tex;\nvarying vec2 v_uv;\n"
		"void main() { gl_FragColor = texture2D(u_tex, v_uv); }\n";
	GLuint vs = glCreateShader(GL_VERTEX_SHADER), fs = glCreateShader(GL_FRAGMENT_SHADER);
	glShaderSource(vs, 1, &vs_src, NULL); glCompileShader(vs);
	glShaderSource(fs, 1, &fs_src, NULL); glCompileShader(fs);
	GLuint prog = glCreateProgram();
	glAttachShader(prog, vs); glAttachShader(prog, fs);
	glBindAttribLocation(prog, 0, "a_pos");
	glBindAttribLocation(prog, 1, "a_uv");
	glLinkProgram(prog);
	GLint linked = 0;
	glGetProgramiv(prog, GL_LINK_STATUS, &linked);
	if (linked) {
		static const float quad[] = {  /* x, y, u, v as a triangle strip */
			-1.0f,  1.0f, 0.0f, 0.0f,
			 1.0f,  1.0f, 1.0f, 0.0f,
			-1.0f, -1.0f, 0.0f, 1.0f,
			 1.0f, -1.0f, 1.0f, 1.0f,
		};
		GLuint vbo;
		glGenBuffers(1, &vbo);
		glBindBuffer(GL_ARRAY_BUFFER, vbo);
		glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
		glUseProgram(prog);
		glUniform1i(glGetUniformLocation(prog, "u_tex"), 0);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, tex);
		glEnableVertexAttribArray(0);
		glEnableVertexAttribArray(1);
		glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (const void *)0);
		glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (const void *)8);
		glViewport(0, 0, SCREEN_W, SCREEN_H);
		glDisable(GL_DEPTH_TEST);
		glDisable(GL_BLEND);
		for (int i = 0; i < 3; i++) {   /* fill all three display buffers */
			glClear(GL_COLOR_BUFFER_BIT);
			glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
			vglSwapBuffers(GL_FALSE);
		}
		glDisableVertexAttribArray(0);
		glDisableVertexAttribArray(1);
		glBindBuffer(GL_ARRAY_BUFFER, 0);
		glUseProgram(0);
		glDeleteBuffers(1, &vbo);
	} else {
		L("pantalla de carga: el shader no enlazo");
	}
	glDeleteProgram(prog);
	glDeleteShader(vs);
	glDeleteShader(fs);
	glBindTexture(GL_TEXTURE_2D, 0);
	glDeleteTextures(1, &tex);
}

/* ------------------------------------------------------- diagnostics -- */
/* L + R + SELECT: crash on purpose to get a core dump */
static volatile unsigned frame_counter = 0;

static int watchdog_thread(SceSize args, void *argp) {
	unsigned last_frame = 0, still = 0;
	while (1) {
		SceCtrlData pad;
		sceCtrlPeekBufferPositive(0, &pad, 1);
		unsigned want = SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER | SCE_CTRL_SELECT;
		if ((pad.buttons & want) == want) {
			L("Volcado manual pedido (L+R+SELECT) en frame %u", frame_counter);
			sceKernelDelayThread(200 * 1000);
			*(volatile int *)0 = 0xDEAD;
		}
		/* report if the render loop stops advancing */
		if (frame_counter == last_frame && frame_counter > 0) {
			if (++still == 50) L("El bucle de dibujado lleva 5 s sin avanzar (frame %u)", frame_counter);
		} else {
			still = 0;
		}
		last_frame = frame_counter;
		static unsigned tick = 0;
		if (++tick % 50 == 0) { extern void pthr_report_waits(unsigned); pthr_report_waits(8); }   /* every 5 s */
		if (tick % 50 == 25) {   /* file work of the last 5 s, when it was a lot */
			typedef struct { volatile unsigned n; volatile uint64_t us; } io_count;
			extern io_count io_cnt[5];
			extern const char *const io_names[5];
			extern char io_last[96];
			extern uint64_t vmap_read_us, asset_read_us;
			static unsigned pn[5]; static uint64_t pus[5], pvr, par;
			char line[400] = ""; int len = 0; uint64_t tot = 0;
			for (int k = 0; k < 5; k++) {
				unsigned n = io_cnt[k].n; uint64_t us = io_cnt[k].us;
				if (n != pn[k]) len += snprintf(line + len, sizeof(line) - len, " %s %u (%u ms)", io_names[k], n - pn[k], (unsigned)((us - pus[k]) / 1000));
				tot += us - pus[k]; pn[k] = n; pus[k] = us;
			}
			uint64_t vr = vmap_read_us, ar = asset_read_us;
			tot += (vr - pvr) + (ar - par);
			if (tot > 500000)
				L("archivos en 5 s:%s | mapeados %u ms, assets %u ms | ultimo %s", line, (unsigned)((vr - pvr) / 1000), (unsigned)((ar - par) / 1000), io_last);
			pvr = vr; par = ar;
		}
		sceKernelDelayThread(100 * 1000);
	}
	return 0;
}


/* ------------------------------------------------------ save throttle -- */
/* The game asks to save almost every frame and each save takes ~210 ms: limit them to one
 * per SAVE_GAP_US. */
/* pending saves are also written on every screen change */
#define SAVE_GAP_US 30000000ULL
static so_hook save_hook;
static void *save_pending_this = NULL;
static int save_pending_arg = 0;
static uint64_t save_last = 0;
static unsigned save_req = 0, save_ok = 0;
static uint32_t save_callers[8];
static unsigned save_caller_n[8];

static int save_call_orig(void *self, int arg) {
	/* SO_CONTINUE spelled out: C23 treats "int(*)()" as taking no arguments */
	typedef int (*fn_t)(void *, int);
	sceClibMemcpy((void *)save_hook.addr, save_hook.orig_instr, sizeof(save_hook.orig_instr));
	kuKernelFlushCaches((void *)save_hook.addr, sizeof(save_hook.orig_instr));
	int r = ((fn_t)save_hook.addr)(self, arg);
	sceClibMemcpy((void *)save_hook.addr, save_hook.patch_instr, sizeof(save_hook.patch_instr));
	kuKernelFlushCaches((void *)save_hook.addr, sizeof(save_hook.patch_instr));
	return r;
}

static int RequestSave_hook(void *self, int arg) {
	uint32_t lr = (uint32_t)__builtin_return_address(0) - abk_mod.text_base;
	for (int i = 0; i < 8; i++) {
		if (save_callers[i] == lr) { save_caller_n[i]++; break; }
		if (!save_callers[i]) { save_callers[i] = lr; save_caller_n[i] = 1; L("RequestSave llamado desde ABK+0x%X", lr); break; }
	}
	save_req++;
	if (arg) { save_ok++; return save_call_orig(self, arg); }   /* RequestSave(force=true): save now */
	uint64_t now = sceKernelGetProcessTimeWide();
	if (save_last && now - save_last < SAVE_GAP_US) {
		save_pending_this = self;
		save_pending_arg = arg;
		return 0;
	}
	save_last = now;
	save_ok++;
	save_pending_this = NULL;
	return save_call_orig(self, arg);
}
static void save_flush_pending(void) {
	if (!save_pending_this) return;
	void *self = save_pending_this;
	save_pending_this = NULL;
	save_last = sceKernelGetProcessTimeWide();
	save_ok++;
	save_call_orig(self, save_pending_arg);
}
static void save_throttle_tick(void) {
	if (save_pending_this && sceKernelGetProcessTimeWide() - save_last >= SAVE_GAP_US) {
		void *self = save_pending_this;
		save_pending_this = NULL;
		save_last = sceKernelGetProcessTimeWide();
		save_ok++;
		save_call_orig(self, save_pending_arg);
	}
}

/* ------------------------------------------------ Angry Birds Go! 1.8.7 -- */
/* NativeActivity game: the game's own thread renders (see nativeactivity.c); this thread
 * only feeds it input, like Android's UI thread */
extern void na_start(so_module *mod);
extern void na_touch_frame(int n, const int *ids, const float *x, const float *y);
extern void na_key(int keycode, int down);

static unsigned frame187 = 0;
static void rom_trace_dump(void);
static void mc_trace_dump(void);
/* runs on the game's render thread inside eglSwapBuffers */
void frame_hook_187(void) {
	static uint64_t last = 0, win_start = 0;
	static unsigned win_frames = 0, max_ms = 0, slow = 0;
	gl_process_queue();   /* textures/buffers uploaded from loader threads */
	save_throttle_tick();
	if ((frame187 & 15) == 0) {
		/* CXGSFE_BaseScreen::GetCurrentScreenName() of 1.8.7 returns this buffer */
		const char *scr = (const char *)(abk_mod.text_base + 0xA45688);
		static char last_scr[64];
		if (strncmp(scr, last_scr, sizeof(last_scr) - 1)) {
			strncpy(last_scr, scr, sizeof(last_scr) - 1);
			race_auto = (name_has(last_scr, "race") || name_has(last_scr, "ingame") ||
			             name_has(last_scr, "hud") || name_has(last_scr, "game")) && !name_has(last_scr, "frontend");
			mode_flip = 0;
			save_flush_pending();
			L("pantalla: '%s' -> controles de %s (%u s)", last_scr, race_auto ? "carrera" : "menu",
			  (unsigned)(sceKernelGetProcessTimeWide() / 1000000ULL));
		}
	}
	draw_cursor();
	vglSwapBuffers(GL_FALSE);
	uint64_t now = sceKernelGetProcessTimeWide();
	frame187++;
	frame_counter = frame187;
	{
		/* where the time of slow frames went: texture cache, file reads */
		extern uint64_t glwrap_tc_us(void), vmap_read_us, asset_read_us;
		static uint64_t tc0, vr0, ar0;
		uint64_t tc = glwrap_tc_us(), vr = vmap_read_us, ar = asset_read_us;
		if (last) {
			unsigned ms = (unsigned)((now - last) / 1000);
			if (ms > max_ms) max_ms = ms;
			if (ms > 50) slow++;
			static unsigned nlog = 0;
			if (ms > 120 && nlog < 150) {
				nlog++;
				L("frame lento %u ms (%s): cache texturas %u ms, lecturas de archivos mapeados %u ms, assets enteros %u ms",
				  ms, (const char *)(abk_mod.text_base + 0xA45688), (unsigned)((tc - tc0) / 1000), (unsigned)((vr - vr0) / 1000), (unsigned)((ar - ar0) / 1000));
			}
		}
		tc0 = tc; vr0 = vr; ar0 = ar;
	}
	last = now;
	if (!win_start) win_start = now;
	win_frames++;
	if (now - win_start >= 5000000) {
		L("tiempos: %u fps | peor %u ms | frames >50 ms: %u", (unsigned)(win_frames * 1000000ULL / (now - win_start)), max_ms, slow);
		win_start = now; win_frames = max_ms = slow = 0;
	}
	if (frame187 == 1 || frame187 == 60 || (frame187 % 600) == 0) {
		struct mallinfo mi = mallinfo();
		L("frame %u | heap usado %u KB libre %u KB | vitaGL libre: RAM %u KB VRAM %u KB", frame187,
		  (unsigned)(mi.uordblks / 1024), (unsigned)((_newlib_heap_size_user - mi.uordblks) / 1024),
		  (unsigned)(vglMemFree(VGL_MEM_RAM) / 1024), (unsigned)(vglMemFree(VGL_MEM_VRAM) / 1024));
	}
}

/* Replacement for 1.8.7's CXGSFile_ROM::Read(void *dst, long long n), same behaviour as
 * the original (copy from base+pos, clamp to size, advance pos); memory that android.c
 * mapped virtually is read with sceIoPread instead */
extern long long vmap_read(const void *src, void *dst, size_t n);
/* diagnostics: every CXGSFile_ROM read (which object, where in the mapped file, how much,
 * into which buffer, from which caller), dumped next to the frame capture as
 * capture/reads.bin so tools/reads.py can tell which read filled each GPU buffer */
typedef struct { uint32_t frame, tid, obj, base, pos, n, got, dst, ra; } rom_tr;
#define ROM_TR_MAX 65536
static rom_tr rom_trace[ROM_TR_MAX];
static volatile uint32_t rom_trace_n = 0;
static void rom_trace_add(void *obj, const uint8_t *base, long long pos, long long n, long long got, void *dst, uint32_t ra) {
	uint32_t i = __atomic_fetch_add(&rom_trace_n, 1, __ATOMIC_RELAXED);
	rom_tr *r = &rom_trace[i & (ROM_TR_MAX - 1)];
	extern volatile uint32_t g_trace_seq;
	r->frame = __atomic_fetch_add(&g_trace_seq, 1, __ATOMIC_RELAXED); r->tid = (uint32_t)sceKernelGetThreadId(); r->obj = (uint32_t)obj; r->base = (uint32_t)base;
	r->pos = (uint32_t)pos; r->n = (uint32_t)n; r->got = (uint32_t)got; r->dst = (uint32_t)dst; r->ra = ra;
}
static void rom_trace_dump(void) {
	FILE *f = fopen(DATA_PATH "/capture/reads.bin", "wb");
	if (!f) return;
	uint32_t n = rom_trace_n, first = n > ROM_TR_MAX ? n - ROM_TR_MAX : 0;
	uint32_t hdr[3] = { 0x32525452 /* 'RTR2': frame field holds g_trace_seq */, n - first, abk_mod.text_base };
	fwrite(hdr, 4, 3, f);
	for (uint32_t i = first; i < n; i++) fwrite(&rom_trace[i & (ROM_TR_MAX - 1)], sizeof(rom_tr), 1, f);
	fclose(f);
	L("RASTREO de lecturas guardado: %u lecturas (de %u en total)", n - first, n);
}

/* diagnostics: the game's memcpy/memmove of 2 KB or more (dynlib187 points them here), so
 * the analysis can tell who overwrote a model's data */
typedef struct { uint32_t seq, tid, dst, src, n, ra; } mc_tr;
#define MC_TR_MAX 131072
static mc_tr mc_trace[MC_TR_MAX];
static volatile uint32_t mc_trace_n = 0;
static inline void mc_add(void *d, const void *s, size_t n, uint32_t ra) {
	extern volatile uint32_t g_trace_seq;
	uint32_t i = __atomic_fetch_add(&mc_trace_n, 1, __ATOMIC_RELAXED);
	mc_tr *r = &mc_trace[i & (MC_TR_MAX - 1)];
	r->seq = __atomic_fetch_add(&g_trace_seq, 1, __ATOMIC_RELAXED);
	r->tid = (uint32_t)sceKernelGetThreadId(); r->dst = (uint32_t)d; r->src = (uint32_t)s; r->n = (uint32_t)n; r->ra = ra;
}
void *memcpy_trace(void *d, const void *s, size_t n) {
	if (n >= 2048) mc_add(d, s, n, (uint32_t)__builtin_return_address(0));
	return memcpy(d, s, n);
}
void *memmove_trace(void *d, const void *s, size_t n) {
	if (n >= 2048) mc_add(d, s, n, (uint32_t)__builtin_return_address(0));
	return memmove(d, s, n);
}
static void mc_trace_dump(void) {
	FILE *f = fopen(DATA_PATH "/capture/mc.bin", "wb");
	if (!f) return;
	uint32_t n = mc_trace_n, first = n > MC_TR_MAX ? n - MC_TR_MAX : 0;
	uint32_t hdr[3] = { 0x3154434D /* 'MCT1' */, n - first, abk_mod.text_base };
	fwrite(hdr, 4, 3, f);
	for (uint32_t i = first; i < n; i++) fwrite(&mc_trace[i & (MC_TR_MAX - 1)], sizeof(mc_tr), 1, f);
	fclose(f);
	L("RASTREO de memcpy guardado: %u copias (de %u en total)", n - first, n);
}

static long long rom_read_hook(void *self, void *dst, long long n) {
	uint8_t *o = (uint8_t *)self;
	uint8_t *base = *(uint8_t **)(o + 24);
	if (!base) return 0;
	long long pos = *(long long *)(o + 8);
	long long size = **(long long **)(o + 16);
	long long avail = size - pos;
	if (n > avail) n = avail;
	if (n <= 0) return 0;
	long long got = vmap_read(base + pos, dst, (size_t)n);
	if (got < 0) { memcpy(dst, base + pos, (size_t)n); got = n; }
	*(long long *)(o + 8) = pos + got;
	rom_trace_add(self, base, pos, n, got, dst, (uint32_t)__builtin_return_address(0));
	return got;
}

/* CXGSFile_ROM::GetMemoryMappedPos(): direct pointer into mapped memory */
extern int vmap_contains(const void *p);
static void *rom_mapped_pos_hook(void *self) {
	uint8_t *o = (uint8_t *)self;
	uint8_t *p = *(uint8_t **)(o + 24) + *(uint32_t *)(o + 8);
	return vmap_contains(p) ? NULL : p;
}

/* Replacement for 1.8.7's CXGSFile_AsyncImmediate::ReadAsync(file, dst, offset, size,
 * user, event): the original does file->Seek(offset) and then file->Read() as two steps on
 * the shared file object */
typedef struct { void *file; void *dst; long long offset, size; void *user; uint8_t flag; long long result; } rai_data;
static SceUID rai_lock = -1;   /* kernel mutex, created when the hook is installed */
static void (*rai_complete)(void *ev, const rai_data *d);
static int rai_hook(void *self, void *file, void *dst, long long offset, long long size, void *user, void *ev) {
	(void)self;
	void **vt = *(void ***)file;
	int open = ((int (*)(void *))vt[8])(file);              /* IsOpen */
	if (!open) return 0;
	rai_data d = { file, dst, offset, size, user, 0, 0 };
	if (size != 0) {
		sceKernelLockMutex(rai_lock, 1, NULL);
		long long pos = ((long long (*)(void *, long long, int))vt[5])(file, offset, 0);   /* Seek */
		if (pos == offset) d.result = ((long long (*)(void *, void *, long long))vt[2])(file, dst, size);   /* Read */
		else d.result = pos >= 0 ? -1 : pos;
		sceKernelUnlockMutex(rai_lock, 1);
	}
	rai_complete(ev, &d);
	return open;
}

/* Coins: every gain is 1.5x, so karts come sooner without it showing */
uint32_t coin_back_a, coin_back_p;
int coin_scale(int n) {
	static int carry = 0;
	if (n <= 0 || n > 1000000) return n;
	int t = n * 3 + carry;
	carry = t & 1;
	return t >> 1;
}
__asm__(
	".pushsection .text\n.arm\n.align 2\n"
	".global coin_tramp_a\n.type coin_tramp_a, %function\ncoin_tramp_a:\n"
	"push {r0, r2, r3, lr}\nmov r0, r1\nbl coin_scale\nmov r1, r0\npop {r0, r2, r3, lr}\n"
	"push {r4, r5, r6, r7, r8, r9, r10, r11, lr}\nmov r4, r0\n"   /* the two instructions replaced */
	"ldr ip, =coin_back_a\nldr pc, [ip]\n.ltorg\n"
	".global coin_tramp_p\n.type coin_tramp_p, %function\ncoin_tramp_p:\n"
	"push {r0, r2, r3, lr}\nmov r0, r1\nbl coin_scale\nmov r1, r0\npop {r0, r2, r3, lr}\n"
	"movw r3, #0x2698\npush {r4, lr}\n"
	"ldr ip, =coin_back_p\nldr pc, [ip]\n.ltorg\n"
	".thumb\n.popsection\n");
extern void coin_tramp_a(void), coin_tramp_p(void);

static void main_187(void) {
	/* the sounds (files/data/audio, ~830 WAV) never change: their sizes come from one folder
	 * listing instead of asking the card file by file */
	{ extern int snd_list_on; snd_list_on = 1; }
	load_lib(&abk_mod, "libABK.so", LOAD_ADDR_ABK);
	extern void na_patch_kuser(so_module *mod);
	na_patch_kuser(&abk_mod);   /* Linux kuser helpers -> our equivalents */
	/* CSaveManager::RequestSave(bool force) of 1.8.7: space out the non-forced saves */
	save_hook = hook_arm(abk_mod.text_base + 0x179774, (uintptr_t)&RequestSave_hook);
	L("Parche: guardado limitado a 1 cada %u s (los forzados pasan siempre)", (unsigned)(SAVE_GAP_US / 1000000));
	/* CBasicDownloadScreen::CheckComplete: offline the update check returns an error code and
	 * Process() shows "Download Failed" */
	{
		uint32_t *ins = (uint32_t *)(abk_mod.text_base + 0x26CE70);
		if (*ins == 0xE59D000C) {
			*ins = 0xE3A00000;
			L("Parche: comprobacion de actualizacion omitida (sin conexion)");
		} else {
			L("AVISO: CheckComplete no coincide (%08X), parche de actualizacion no aplicado", (unsigned)*ins);
		}
	}
	/* Energy: the shop, videos and Facebook refills don't exist offline, so an empty bird
	 * meant waiting hours */
	{
		uint32_t *t = (uint32_t *)(abk_mod.text_base + 0x1679F0), *c = (uint32_t *)(abk_mod.text_base + 0x16AEB0);
		if (t[0] == 0xAA000001 && t[5] == 0xE2622000 && c[0] == 0xE3A0000E) {
			t[0] = 0xEA000001;   /* b: always enough energy */
			t[5] = 0xE3A02000;   /* mov r2,#0: remove nothing */
			c[0] = 0xE3A00000; c[1] = 0xE12FFF1E;   /* return 0 */
			L("Parche: energia ilimitada (las carreras no gastan energia, recarga gratis)");
		} else {
			L("AVISO: codigo de energia no coincide, parche no aplicado");
		}
	}
	/* Worlds 2-6 are already on the card (files/data, from the APK's data.save) and listed in
	 * files/cache_assets.xal */
	{
		uint32_t *s = (uint32_t *)(abk_mod.text_base + 0x234DE0), *f = (uint32_t *)(abk_mod.text_base + 0x234E1C);
		if (s[0] == 0xE92D4070 && f[0] == 0xE92D4038) {
			s[0] = 0xE3A00001; s[1] = 0xE12FFF1E;   /* mov r0,#1; bx lr */
			f[0] = 0xE3A00000; f[1] = 0xE12FFF1E;   /* mov r0,#0; bx lr */
			L("Parche: mundos ya descargados (sin pantalla de descarga)");
		} else L("AVISO: codigo de descarga no coincide, parche no aplicado");
	}
	{
		uint32_t *a = (uint32_t *)(abk_mod.text_base + 0x1668A0), *p = (uint32_t *)(abk_mod.text_base + 0x166808);
		if (a[0] == 0xE92D4FF0 && a[1] == 0xE1A04000 && p[0] == 0xE3023698 && p[1] == 0xE92D4010) {
			coin_back_a = (uint32_t)(a + 2);
			coin_back_p = (uint32_t)(p + 2);
			a[0] = 0xE51FF004; a[1] = (uint32_t)&coin_tramp_a;   /* ldr pc, [pc, #-4] */
			p[0] = 0xE51FF004; p[1] = (uint32_t)&coin_tramp_p;
			L("Parche: monedas x1.5");
		} else L("AVISO: codigo de monedas no coincide, parche no aplicado");
	}
	/* CPlayerInfo::ProcessEpisodesUnlock has a game setting (byte +0xA595 of the config) that
	 * unlocks every episode once episode 1's boss is beaten */
	{
		uint32_t *u = (uint32_t *)(abk_mod.text_base + 0x16961C);
		if (u[0] == 0xE7D2C003 && u[1] == 0xE35C0000) {
			u[0] = 0xE3A0C001;   /* mov ip,#1 */
			L("Parche: todos los mundos se abren al terminar el capitulo 1");
		} else L("AVISO: codigo de desbloqueo no coincide, parche no aplicado");
	}
	/* CAnalyticsManager::Initialise reads Data/Analytics/eligo.xml (encrypted, not in the APK)
	 * with no existence check: a missing file gives a bogus size and new[] throws bad_alloc */
	{
		uint32_t *ins = (uint32_t *)(abk_mod.text_base + 0x2215B4);
		if (ins[0] == 0xEB08C349 && ins[3] == 0xE5903000) {
			ins[0] = 0xE3A08000;
			ins[3] = 0xEA0000BF;
			L("Parche: analiticas desactivadas (eligo.xml)");
		} else {
			L("AVISO: CAnalyticsManager::Initialise no coincide, parche no aplicado");
		}
	}
	/* GAME_Initialise sizes the engine's fixed heaps from a table in .data
	 * (CXGSMem_HeapSettings, 0x28 bytes each) */
	{
		uint32_t *scratch = (uint32_t *)(abk_mod.text_base + 0xA09000 + 6 * 0x28);
		if (scratch[0] == 0x00180000 && memcmp(&scratch[1], "ScratchTexture", 14) == 0) {
			scratch[0] = 0x00800000;
			L("Parche: heap ScratchTexture del juego 1.5 MB -> 8 MB");
		} else {
			L("AVISO: tabla de heaps no coincide, heap ScratchTexture sin cambiar");
		}
	}
	/* heap 7 "VBOs" (512 KB) holds the CPU copy of model vertex data; the real race track
	 * (read correctly from the expansion pack) does not fit and new[] returned NULL in
	 * CXGSModel::BuildRenderData */
	{
		uint32_t *vbos = (uint32_t *)(abk_mod.text_base + 0xA09000 + 7 * 0x28);
		if (vbos[0] == 0x00080000 && memcmp(&vbos[1], "VBOs", 4) == 0) {
			vbos[0] = 0x00C00000;
			L("Parche: heap VBOs del juego 512 KB -> 12 MB");
		} else {
			L("AVISO: tabla de heaps no coincide, heap VBOs sin cambiar");
		}
	}
	/* CXGSEnv::Platform_PostLoadAsset (race scenery sections): asks the stream for
	 * GetMemoryMappedPos and creates the section's vertex/index buffers with heap -2 ("no
	 * copy, point at the data"), uploading later in Bind() on the render thread */
	{
		uint32_t *vb = (uint32_t *)(abk_mod.text_base + 0x49050C);   /* mvn r3,#1 */
		uint32_t *ib = (uint32_t *)(abk_mod.text_base + 0x490704);   /* mvn ip,#1 */
		if (*vb == 0xE3E03001 && *ib == 0xE3E0C001) {
			*vb = 0xE3A03000;   /* mov r3,#0 */
			*ib = 0xE3A0C000;   /* mov ip,#0 */
			L("Parche: escenario de carrera copia sus vertices/indices (heap 0 en vez de puntero al temporal)");
		} else {
			L("AVISO: Platform_PostLoadAsset no coincide, escenario sin parchear");
		}
		uint32_t *mainh = (uint32_t *)(abk_mod.text_base + 0xA09000);
		if (mainh[0] == 0x02300000 && memcmp(&mainh[1], "Main_Heap", 9) == 0) {
			mainh[0] = 0x03300000;
			L("Parche: Main_Heap del juego 35 MB -> 51 MB (copias del escenario)");
		}
	}
	/* The game keeps its own memory-mapped reading of read-only files (CXGSFile_POSIXMemMap,
	 * as on Android) */
	{
		uint32_t *f = (uint32_t *)(abk_mod.text_base + 0x44E46C);
		if (f[0] == 0xE92D41F0 && f[1] == 0xE1A08000) {
			hook_arm(abk_mod.text_base + 0x44E46C, (uintptr_t)&rom_read_hook);
			L("Parche: CXGSFile_ROM::Read con lecturas posicionadas (paquete de expansion)");
		} else {
			L("AVISO: CXGSFile_ROM::Read no coincide, parche no aplicado");
		}
		uint32_t *ra = (uint32_t *)(abk_mod.text_base + 0x454D58);
		if (ra[0] == 0xE92D4730 && ra[1] == 0xE24DD030) {
			rai_complete = (void *)(abk_mod.text_base + 0x425394);   /* CXGSAsyncEvent::Complete */
			rai_lock = sceKernelCreateMutex("abgo_readasync", 0, 0, NULL);
			hook_arm(abk_mod.text_base + 0x454D58, (uintptr_t)&rai_hook);
			L("Parche: ReadAsync con Seek+Read atomico");
		} else {
			L("AVISO: CXGSFile_AsyncImmediate::ReadAsync no coincide");
		}
		uint32_t *g = (uint32_t *)(abk_mod.text_base + 0x4383B0);
		if (g[0] == 0xE5902018 && g[1] == 0xE5900008) {
			hook_arm(abk_mod.text_base + 0x4383B0, (uintptr_t)&rom_mapped_pos_hook);
			L("Parche: GetMemoryMappedPos devuelve NULL en mapas virtuales");
		} else {
			L("AVISO: GetMemoryMappedPos no coincide");
		}
	}
	for (int i = 0; i < loaded_modules_count; i++)
		so_flush_caches(loaded_modules[i]);
	L("Iniciando vitaGL");
	vglSetupRuntimeShaderCompiler(SHARK_OPT_UNSAFE, SHARK_ENABLE, SHARK_ENABLE, SHARK_ENABLE);
	vglSetCircularPoolSize(20 * 1024 * 1024);
	vglInitExtended(0, SCREEN_W, SCREEN_H, VGL_RAM_THRESHOLD, SCE_GXM_MULTISAMPLE_NONE);
	L("vitaGL listo");
	show_loading_screen();
	for (int i = 0; i < loaded_modules_count; i++)
		so_initialize(loaded_modules[i]);
	L("Constructores de la libreria ejecutados");
	gl_threads_init();   /* until the game's thread makes its window surface current */
	jni_init();
	java_init();
	call_jni_onload(&abk_mod, "ABK");

	SceUID wd = sceKernelCreateThread("abgo_watchdog", watchdog_thread, 0x10000100, 0x4000, 0, 0, NULL);
	if (wd >= 0) sceKernelStartThread(wd, 0, NULL);

	na_start(&abk_mod);

	/* input loop (Android's UI thread role): real fingers keep ids 0..3, the buttons press the
	 * screen with fingers 4..7 (handle_buttons) */
	while (1) {
		SceTouchData td;
		int n = 0, ids[10];
		float x[10], y[10];
		if (sceTouchPeek(SCE_TOUCH_PORT_FRONT, &td, 1) >= 0) {
			for (int i = 0; i < (int)td.reportNum && n < 4; i++) {
				ids[n] = td.report[i].id % 4;
				x[n] = td.report[i].x * (float)SCREEN_W / 1920.0f;
				y[n] = td.report[i].y * (float)SCREEN_H / 1088.0f;
				n++;
			}
		}
		handle_buttons(NULL);
		for (int id = 4; id < 8; id++)
			if (vbtn_down[id]) { ids[n] = id; x[n] = vbtn_x[id]; y[n] = vbtn_y[id]; n++; }
		na_touch_frame(n, ids, x, y);
		sceKernelDelayThread(16000);   /* one step per frame, as the button timings expect */
	}
}

/* -------------------------------------------------------------- main -- */
int main(void) {
	scePowerSetArmClockFrequency(444);
	scePowerSetBusClockFrequency(222);
	scePowerSetGpuClockFrequency(222);
	scePowerSetGpuXbarClockFrequency(166);

	sceIoMkdir(DATA_PATH, 0777);
	sceIoMkdir(FILES_PATH, 0777);
	sceIoMkdir(CACHE_PATH, 0777);
	sceIoMkdir(EXTERN_PATH, 0777);
	log_init();
	sync_livearea();
	L("abgo-vita loader iniciado");
	{
		SceKernelFreeMemorySizeInfo fm = { .size = sizeof(fm) };
		sceKernelGetFreeMemorySize(&fm);
		L("Memoria libre al arrancar: user %u KB, cdram %u KB, phycont %u KB (heap newlib %u KB ya reservado)",
		  (unsigned)(fm.size_user / 1024), (unsigned)(fm.size_cdram / 1024), (unsigned)(fm.size_phycont / 1024),
		  (unsigned)(_newlib_heap_size_user / 1024));
	}
	{ extern void big_asset_area_init(void); big_asset_area_init(); }   /* while the heap is still in one piece */

	SceAppUtilInitParam init_param = {0};
	SceAppUtilBootParam boot_param = {0};
	sceAppUtilInit(&init_param, &boot_param);

	sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
	sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);

	if (!file_exists("ur0:/data/libshacccg.suprx") && !file_exists("ur0:/data/external/libshacccg.suprx"))
		fatal_error("Falta libshacccg.suprx (instala ShaRKBR33D)");

	android_shims_init();

	extern void installer_run(void);
	installer_run();   /* first run: unpack the APK */
	main_187();   /* never returns */
	return 0;
}

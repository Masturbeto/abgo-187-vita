/* First-run installer: unpacks the APK found in DATA_PATH (libABK, assets, worlds 2-6
 * and the OBB). Runs before vitaGL, so it draws on its own framebuffer. */
#include <psp2/display.h>
#include <psp2/ctrl.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/io/dirent.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <zlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "config.h"
#include "util.h"

#define MARKER GAME_PATH "/.instalado"

/* ------------------------------------------------------------ screen --- */
static SceUID fb_block = -1;
static uint32_t *fb = NULL;
static uint8_t *bg = NULL;   /* 960x544 RGB background currently shown */

static int fb_init(void) {
	fb_block = sceKernelAllocMemBlock("abgo_installer_fb", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 2 * 1024 * 1024, NULL);
	if (fb_block < 0) return -1;
	sceKernelGetMemBlockBase(fb_block, (void **)&fb);
	memset(fb, 0, 960 * 544 * 4);
	SceDisplayFrameBuf p = { sizeof(p), fb, 960, SCE_DISPLAY_PIXELFORMAT_A8B8G8R8, 960, 544 };
	sceDisplaySetFrameBuf(&p, SCE_DISPLAY_SETBUF_NEXTFRAME);
	return 0;
}
static void fb_free(void) {
	if (fb_block >= 0) {
		sceDisplayWaitVblankStart();
		sceKernelFreeMemBlock(fb_block);
	}
	fb_block = -1; fb = NULL;
	free(bg); bg = NULL;
}
static void fb_background(const char *path) {
	if (!fb) return;
	if (!bg) bg = malloc(960 * 544 * 3);
	FILE *f = bg ? fopen(path, "rb") : NULL;
	int ok = f && fread(bg, 1, 960 * 544 * 3, f) == 960 * 544 * 3;
	if (f) fclose(f);
	for (int i = 0; i < 960 * 544; i++)
		fb[i] = ok ? (0xFF000000u | (bg[i * 3 + 2] << 16) | (bg[i * 3 + 1] << 8) | bg[i * 3]) : 0xFF261812u;
}
static void fb_rect(int x, int y, int w, int h, uint32_t abgr) {
	for (int j = y; j < y + h; j++)
		for (int i = x; i < x + w; i++) fb[j * 960 + i] = abgr;
}
static void fb_progress(float frac) {
	if (!fb) return;
	if (frac < 0) frac = 0;
	if (frac > 1) frac = 1;
	const int x = 130, y = 500, w = 700, h = 18;
	fb_rect(x - 3, y - 3, w + 6, h + 6, 0xFF000000u);
	fb_rect(x, y, w, h, 0xFF4A3A2Au);
	fb_rect(x, y, (int)(w * frac), h, 0xFF2FC7F5u);   /* orange-yellow */
}
/* shows a message screen until the player presses cross, then quits */
static void fb_message_and_exit(const char *rgb_path, const char *log_msg) {
	L("Instalador: %s", log_msg);
	if (!fb) fb_init();
	fb_background(rgb_path);
	SceCtrlData pad;
	do { sceCtrlPeekBufferPositive(0, &pad, 1); sceKernelDelayThread(50000); } while (pad.buttons & SCE_CTRL_CROSS);
	do { sceCtrlPeekBufferPositive(0, &pad, 1); sceKernelDelayThread(50000); } while (!(pad.buttons & SCE_CTRL_CROSS));
	fatal_error("Instalador detenido: %s", log_msg);
}

/* ------------------------------------------------------------- files --- */
static void mkdirs_for(const char *path) {
	char tmp[512];
	strncpy(tmp, path, sizeof(tmp) - 1); tmp[sizeof(tmp) - 1] = 0;
	for (char *p = strchr(tmp, '/'); p; p = strchr(p + 1, '/')) {
		*p = 0; sceIoMkdir(tmp, 0777); *p = '/';
	}
}
static int find_apk(char *out, size_t n) {
	/* the all-in-one APK (tools/make_apk187.py) goes first */
	snprintf(out, n, DATA_PATH "/abgo187.apk");
	if (file_exists(out)) return 0;
	SceUID d = sceIoDopen(DATA_PATH);
	if (d >= 0) {
		SceIoDirent e;
		while (sceIoDread(d, &e) > 0) {
			size_t l = strlen(e.d_name);
			if (l > 4 && !strcasecmp(e.d_name + l - 4, ".apk") && !SCE_S_ISDIR(e.d_stat.st_mode)) {
				snprintf(out, n, "%s/%s", DATA_PATH, e.d_name);
				sceIoDclose(d);
				return 0;
			}
		}
		sceIoDclose(d);
	}
	/* copied or unzipped one folder too high or too deep */
	static const char *const alt[] = { "ux0:data/abgo187.apk", DATA_PATH "/abgo187/abgo187.apk" };
	for (int i = 0; i < 2; i++) {
		snprintf(out, n, "%s", alt[i]);
		if (file_exists(out)) return 0;
	}
	/* personal builds may carry the APK inside the VPK */
	snprintf(out, n, "app0:game/original.apk");
	return file_exists(out) ? 0 : -1;
}

/* ---------------------------------------------------------- zip read --- */
typedef struct { char name[256]; uint32_t lho, csize, usize, crc; uint16_t method; } zentry;

static uint16_t rd16(const uint8_t *p) { return p[0] | (p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }

static int wanted(const char *n) {
	if (!strncmp(n, "assets/", 7)) return n[strlen(n) - 1] != '/';
	if (!strncmp(n, "lib/armeabi-v7a/", 16)) { size_t l = strlen(n); return l > 3 && !strcmp(n + l - 3, ".so"); }
	return 0;
}

/* reads the central directory: returns the entries we extract */
static zentry *zip_list(SceUID fd, int *count, uint64_t *total) {
	SceOff size = sceIoLseek(fd, 0, SCE_SEEK_END);
	int tail = size < 65557 ? (int)size : 65557;
	uint8_t *buf = malloc(tail);
	if (!buf) return NULL;
	sceIoLseek(fd, size - tail, SCE_SEEK_SET);
	sceIoRead(fd, buf, tail);
	int eocd = -1;
	for (int i = tail - 22; i >= 0; i--) if (rd32(buf + i) == 0x06054b50) { eocd = i; break; }
	if (eocd < 0) { free(buf); return NULL; }
	uint32_t n = rd16(buf + eocd + 10), cd_size = rd32(buf + eocd + 12), cd_off = rd32(buf + eocd + 16);
	free(buf);
	uint8_t *cd = malloc(cd_size);
	zentry *list = malloc(sizeof(zentry) * n);
	if (!cd || !list) { free(cd); free(list); return NULL; }
	sceIoLseek(fd, cd_off, SCE_SEEK_SET);
	if (sceIoRead(fd, cd, cd_size) != (int)cd_size) { free(cd); free(list); return NULL; }
	int k = 0;
	*total = 0;
	for (uint32_t i = 0, p = 0; i < n && p + 46 <= cd_size; i++) {
		if (rd32(cd + p) != 0x02014b50) break;
		uint16_t nl = rd16(cd + p + 28), el = rd16(cd + p + 30), cl = rd16(cd + p + 32);
		zentry *e = &list[k];
		int len = nl < 255 ? nl : 255;
		memcpy(e->name, cd + p + 46, len); e->name[len] = 0;
		e->method = rd16(cd + p + 10);
		e->crc = rd32(cd + p + 16);
		e->csize = rd32(cd + p + 20);
		e->usize = rd32(cd + p + 24);
		e->lho = rd32(cd + p + 42);
		if (wanted(e->name) && (e->method == 0 || e->method == 8)) { *total += e->usize; k++; }
		p += 46 + nl + el + cl;
	}
	free(cd);
	*count = k;
	return list;
}

#define CHUNK (256 * 1024)
static uint64_t done_bytes, total_bytes;
static uint64_t last_draw;

static void tick(void) {
	uint64_t now = sceKernelGetProcessTimeWide();
	if (now - last_draw > 100000) { fb_progress(total_bytes ? (float)done_bytes / total_bytes : 0); last_draw = now; }
}

static int zip_extract(SceUID fd, const zentry *e, const char *dst) {
	uint8_t lh[30];
	sceIoLseek(fd, e->lho, SCE_SEEK_SET);
	if (sceIoRead(fd, lh, 30) != 30 || rd32(lh) != 0x04034b50) return -1;
	sceIoLseek(fd, e->lho + 30 + rd16(lh + 26) + rd16(lh + 28), SCE_SEEK_SET);
	mkdirs_for(dst);
	SceUID out = sceIoOpen(dst, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
	if (out < 0) return -2;
	static uint8_t in[CHUNK], ob[CHUNK];
	uint32_t crc = crc32(0, NULL, 0), left = e->csize;
	int rc = 0;
	if (e->method == 0) {
		while (left && !rc) {
			int n = sceIoRead(fd, in, left < CHUNK ? left : CHUNK);
			if (n <= 0) { rc = -1; break; }
			if (sceIoWrite(out, in, n) != n) rc = -2;
			crc = crc32(crc, in, n); left -= n; done_bytes += n; tick();
		}
	} else {
		z_stream z; memset(&z, 0, sizeof(z));
		if (inflateInit2(&z, -MAX_WBITS) != Z_OK) { sceIoClose(out); return -1; }
		int zr = Z_OK;
		while (zr != Z_STREAM_END && !rc) {
			/* with all the input read, inflate may still have output to give */
			if (!z.avail_in && left) {
				int n = sceIoRead(fd, in, left < CHUNK ? left : CHUNK);
				if (n <= 0) { rc = -1; break; }
				left -= n; z.next_in = in; z.avail_in = n;
			}
			z.next_out = ob; z.avail_out = CHUNK;
			zr = inflate(&z, Z_NO_FLUSH);
			if (zr == Z_BUF_ERROR && (z.avail_in || left)) zr = Z_OK;   /* needs more input */
			if (zr != Z_OK && zr != Z_STREAM_END) { rc = -1; break; }
			int got = CHUNK - z.avail_out;
			if (got && sceIoWrite(out, ob, got) != got) rc = -2;
			crc = crc32(crc, ob, got); done_bytes += got; tick();
		}
		inflateEnd(&z);
	}
	sceIoClose(out);
	if (!rc && crc != e->crc) rc = -1;
	return rc;
}

/* ------------------------------------------------------------- entry --- */
void installer_run(void) {
	if (file_exists(MARKER)) return;
	char apk[256];
	if (find_apk(apk, sizeof(apk)) < 0)
		fb_message_and_exit("app0:msg_noapk.rgb", "no hay ningun .apk en " DATA_PATH);
	L("Instalador: usando %s", apk);
	fb_init();
	fb_background("app0:installing.rgb");
	fb_progress(0);
	SceUID fd = sceIoOpen(apk, SCE_O_RDONLY, 0);
	int count = 0;
	zentry *list = fd >= 0 ? zip_list(fd, &count, &total_bytes) : NULL;
	int has_abk = 0;
	for (int i = 0; i < count; i++) if (!strcmp(list[i].name, "lib/armeabi-v7a/libABK.so")) has_abk = 1;
	if (!list || !has_abk) {
		if (fd >= 0) sceIoClose(fd);
		fb_message_and_exit("app0:msg_badapk.rgb", "el APK no es un ZIP valido o no trae libABK.so");
	}
	L("Instalador: %d archivos, %u MB", count, (unsigned)(total_bytes >> 20));
	done_bytes = 0;
	for (int i = 0; i < count; i++) {
		char dst[512];
		/* all-in-one APK: downloaded content and the expansion file */
		if (!strncmp(list[i].name, "assets/files/", 13)) snprintf(dst, sizeof(dst), "%s/%s", FILES_PATH, list[i].name + 13);
		else if (!strncmp(list[i].name, "assets/obb/", 11)) snprintf(dst, sizeof(dst), "%s/%s", DATA_PATH, list[i].name + 11);
		else
		if (!strncmp(list[i].name, "assets/", 7)) snprintf(dst, sizeof(dst), "%s/%s", ASSETS_PATH, list[i].name + 7);
		else snprintf(dst, sizeof(dst), "%s/%s", LIB_PATH, list[i].name + 16);
		int r = zip_extract(fd, &list[i], dst);
		if (r == -2) { sceIoClose(fd); fb_message_and_exit("app0:msg_ioerror.rgb", "error de escritura (espacio?)"); }
		if (r < 0) { sceIoClose(fd); fb_message_and_exit("app0:msg_badapk.rgb", "APK danado (error de CRC)"); }
	}
	sceIoClose(fd);
	free(list);
	fb_progress(1);
	FILE *m = fopen(MARKER, "w");
	if (m) { fputs("ok\n", m); fclose(m); }
	L("Instalador: terminado");
	fb_free();
}

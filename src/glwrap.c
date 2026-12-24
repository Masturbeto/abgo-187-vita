/* GL wrappers to save GPU memory on the Vita */
#include <vitaGL.h>
#include <psp2/gxm.h>
#include <pthread.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#include "util.h"

#define TEX_MAX 1024  /* largest side kept on the GPU (big RGBA ones are stored as DXT instead) */
#define MAX_TEX_ID 16384

static uint8_t shifted[MAX_TEX_ID]; /* number of mip levels dropped for this texture */
static unsigned downscaled_count = 0;
/* State of each texture name: 1 image, 2 empty/render target, 4 attached to an FBO, 8
 * glCopyTexImage2D, 0x40 deleted */
static uint8_t tex_st[MAX_TEX_ID];
static uint16_t tex_w[MAX_TEX_ID], tex_h[MAX_TEX_ID];
static uint32_t tex_del_ra[MAX_TEX_ID];
static uint8_t tex_warned[MAX_TEX_ID];
static uint8_t tex_dirty[MAX_TEX_ID];   /* an upload changed it: re-checksum at next draw */
static unsigned diag_frame = 0;
static __thread int tc_src = 0;          /* last cache lookup: 1 RAM, 2 memory card */
static void tex_mark(GLint id, int bits, int w, int h) {
	if (id <= 0 || id >= MAX_TEX_ID) return;
	if (tex_st[id] & 0x40) {   /* the game re-used a deleted name without glGenTextures */
		static unsigned n = 0;
		if (n++ < 20) L("DIAG: el juego reutiliza el nombre borrado %d (%dx%d)", (int)id, w, h);
	}
	tex_st[id] = (bits == 1 ? 0 : (tex_st[id] & ~0x40)) | bits; tex_warned[id] = 0; tex_dirty[id] = 1;
	if (w) { tex_w[id] = w; tex_h[id] = h; }
}
/* Only accept a mip level if it matches the size of level 0 */
static unsigned mip_skipped = 0;
static int mip_upload_ok(GLint id, GLint level, int w, int h) {
	if (level <= 0 || id <= 0 || id >= MAX_TEX_ID) return 1;
	int ew = tex_w[id] >> level, eh = tex_h[id] >> level;
	if (ew < 1) ew = 1;
	if (eh < 1) eh = 1;
	if (!(tex_st[id] & 0x40) && tex_w[id] && w == ew && h == eh) return 1;
	if (mip_skipped++ < 30)
		L("DIAG: mipmap %d de %dx%d descartado: textura %d %s (nivel 0 %dx%d)", (int)level, w, h, (int)id,
		  (tex_st[id] & 0x40) ? "BORRADA" : !tex_w[id] ? "sin nivel 0" : "de otro tamano", tex_w[id], tex_h[id]);
	return 0;
}
static uint8_t dxt_mode[MAX_TEX_ID]; /* 0 = plain, 1 = stored as DXT1, 2 = stored as DXT5 */

/* Loader threads convert their textures themselves; the render thread only uploads the
 * result. */
typedef struct { int valid; GLint level; GLenum glfmt; int w, h, size; void *data; uint8_t dmode, shift, set_state; } tex_prep;
static __thread int tls_prep = 0;
static __thread GLuint tls_tex = 0;
static __thread tex_prep *tls_out = NULL;
static uint8_t w_shifted[MAX_TEX_ID], w_dxt_mode[MAX_TEX_ID];   /* worker copies of the tables */
#define SHIFTED (tls_prep ? w_shifted : shifted)
#define DXTMODE (tls_prep ? w_dxt_mode : dxt_mode)
static int on_render_thread_early(void);
static GLint bound_tex2d(void) {
	if (tls_prep) return (GLint)tls_tex;
	GLint id = 0;
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &id);
	return id;
}
/* final compressed upload: real GL call, or kept for the render thread */
/* vitaGL uploads DXT level 0 with an asynchronous transfer and does not wait for it, so a
 * later mip level can move the texture too early. */
static uint32_t morton_spread(uint32_t v) {   /* bit i -> bit 2i */
	v &= 0xFFFF;
	v = (v | (v << 8)) & 0x00FF00FF; v = (v | (v << 4)) & 0x0F0F0F0F;
	v = (v | (v << 2)) & 0x33333333; v = (v | (v << 1)) & 0x55555555;
	return v;
}
static unsigned ctex_cpu = 0;
/* Square DXT textures are swizzled and written by the CPU (4x4 blocks in Morton order). */
static int ctex_cpu_upload(GLenum target, GLint level, GLenum fmt, int w, int h, int border, int size, const void *data) {
	if (target != GL_TEXTURE_2D || !data || w != h || w < 1 || (w & (w - 1))) return 0;
	int bs;
	switch (fmt) {
	case GL_COMPRESSED_RGB_S3TC_DXT1_EXT: case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT: bs = 8; break;
	case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT: case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT: bs = 16; break;
	default: return 0;
	}
	int bw = (w + 3) / 4;
	if (size < bw * bw * bs) return 0;
	glCompressedTexImage2D(target, level, fmt, w, h, border, size, NULL);
	SceGxmTexture *g = vglGetGxmTexture(GL_TEXTURE_2D);
	uint8_t *base = g ? (uint8_t *)sceGxmTextureGetData(g) : NULL;
	if (!base) return 1;
	unsigned W = sceGxmTextureGetWidth(g), H = sceGxmTextureGetHeight(g);
	if (W != H || (W >> level) != (unsigned)w) {   /* unexpected layout: let vitaGL copy it */
		glCompressedTexImage2D(target, level, fmt, w, h, border, size, data);
		sceGxmTransferFinish();
		return 1;
	}
	size_t off = 0;
	for (int l = 0; l < level; l++) { unsigned lb = ((W >> l) + 3) / 4; off += (size_t)lb * lb * bs; }
	uint8_t *dst = base + off;
	const uint8_t *src = data;
	for (int y = 0; y < bw; y++) {
		uint32_t my = morton_spread(y);
		const uint8_t *row = src + (size_t)y * bw * bs;
		for (int x = 0; x < bw; x++) memcpy(dst + (size_t)(my | morton_spread(x) << 1) * bs, row + x * bs, bs);
	}
	if (ctex_cpu++ % 200 == 0) L("texturas DXT escritas por CPU (sin transferencia de vitaGL): %u", ctex_cpu);
	return 1;
}
static void ctex_upload(GLenum target, GLint level, GLenum fmt, int w, int h, int border, int size, const void *data) {
	if (level > 0) sceGxmTransferFinish();
	if (ctex_cpu_upload(target, level, fmt, w, h, border, size, data)) return;
	glCompressedTexImage2D(target, level, fmt, w, h, border, size, data);
	sceGxmTransferFinish();
}
static void submit_ctex(GLenum target, GLint level, GLenum glfmt, int w, int h, int size, void *owned) {
	if (tls_prep) {
		if (tls_out && !tls_out->valid) {
			tls_out->valid = 1; tls_out->level = level; tls_out->glfmt = glfmt;
			tls_out->w = w; tls_out->h = h; tls_out->size = size; tls_out->data = owned;
			return;
		}
		free(owned);
		return;
	}
	ctex_upload(target, level, glfmt, w, h, 0, size, owned);
	free(owned);
}
static unsigned dxt_count = 0;
static unsigned long long dxt_saved = 0;
extern void stb_compress_dxt_block(unsigned char *dest, const unsigned char *src_rgba, int alpha, int mode);


/* ------------------------------------------------ DXT disk cache -- */
/* Converted textures are cached on the card, keyed by a hash of the source pixels. */
#include <stdio.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/io/fcntl.h>
#include "config.h"
#define TEXCACHE_DIR DATA_PATH "/texcache"   
#define TEXCACHE_MIN 8192   /* smaller results are cheap to recompute */
static int texcache_ready = 0;
static unsigned tc_hits = 0, tc_miss = 0;
static unsigned long long tc_us_hit = 0, tc_us_miss = 0;

static unsigned long long tc_us_hash = 0, tc_us_read = 0;
static uint64_t fast_hash_raw(const void *p, size_t n, uint64_t seed);
static uint64_t fast_hash(const void *p, size_t n, uint64_t seed) {
	uint64_t t0 = sceKernelGetProcessTimeWide();
	uint64_t r = fast_hash_raw(p, n, seed);
	tc_us_hash += sceKernelGetProcessTimeWide() - t0;
	return r;
}
static uint64_t fast_hash_raw(const void *p, size_t n, uint64_t seed) {
	const uint32_t *w = p;
	uint64_t a = seed ^ 0x9E3779B97F4A7C15ULL, b = n * 0xC2B2AE3D27D4EB4FULL;
	size_t i, nw = n / 4;
	for (i = 0; i + 1 < nw; i += 2) {
		a = (a ^ w[i]) * 0x100000001B3ULL;
		b = (b ^ w[i + 1]) * 0x100000001B3ULL;
	}
	for (i *= 4; i < n; i++) a = (a ^ ((const uint8_t *)p)[i]) * 0x100000001B3ULL;
	a ^= b * 0x9E3779B97F4A7C15ULL;
	a ^= a >> 29;
	return a ? a : 1;
}
static void texcache_path(char *out, uint64_t key) {
	snprintf(out, 96, TEXCACHE_DIR "/%X/%016llX.dxt", (unsigned)(key >> 60), (unsigned long long)key);
}
static void texcache_init(void) {
	if (texcache_ready) return;
	texcache_ready = 1;
	sceIoMkdir(TEXCACHE_DIR, 0777);
	char d[64];
	for (int i = 0; i < 16; i++) { snprintf(d, sizeof(d), TEXCACHE_DIR "/%X", i); sceIoMkdir(d, 0777); }
}
/* In-memory copy of recent cache entries */
#define RAMC_MAX 0u   /* off: its 1 MB pieces fragmented the heap (assets failed to load) */
typedef struct ramc { uint64_t key; int size; uint32_t used; void *d; struct ramc *next; } ramc;
static ramc *ramc_head = NULL;
static unsigned ramc_bytes = 0, ramc_tick = 0, ramc_hits = 0;
static pthread_mutex_t ramc_lock = PTHREAD_MUTEX_INITIALIZER;
static void *ramc_get(uint64_t key, int size) {
	void *out = NULL;
	pthread_mutex_lock(&ramc_lock);
	for (ramc *e = ramc_head; e; e = e->next)
		if (e->key == key && e->size == size) {
			out = malloc(size);
			if (out) { memcpy(out, e->d, size); e->used = ++ramc_tick; ramc_hits++; }
			break;
		}
	pthread_mutex_unlock(&ramc_lock);
	return out;
}
static void ramc_put(uint64_t key, const void *d, int size) {
	if (!RAMC_MAX || (unsigned)size > RAMC_MAX / 4) return;
	ramc *e = malloc(sizeof(ramc));
	void *copy = malloc(size);
	if (!e || !copy) { free(e); free(copy); return; }
	memcpy(copy, d, size);
	pthread_mutex_lock(&ramc_lock);
	for (ramc *x = ramc_head; x; x = x->next)
		if (x->key == key && x->size == size) { pthread_mutex_unlock(&ramc_lock); free(e); free(copy); return; }
	e->key = key; e->size = size; e->d = copy; e->used = ++ramc_tick; e->next = ramc_head; ramc_head = e;
	ramc_bytes += size;
	while (ramc_bytes > RAMC_MAX) {   /* evict the least recently used */
		ramc **pp = &ramc_head, **victim = NULL;
		for (; *pp; pp = &(*pp)->next) if (!victim || (*pp)->used < (*victim)->used) victim = pp;
		if (!victim) break;
		ramc *v = *victim; *victim = v->next;
		ramc_bytes -= v->size; free(v->d); free(v);
	}
	pthread_mutex_unlock(&ramc_lock);
}
static void *texcache_get(uint64_t key, int size) {
	void *r = ramc_get(key, size);
	tc_src = r ? 1 : 0;
	if (r) return r;
	texcache_init();
	char path[96];
	texcache_path(path, key);
	/* one direct read: newlib's FILE splits it into small memory card reads */
	uint64_t tr0 = sceKernelGetProcessTimeWide();
	SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
	if (fd < 0) { tc_us_read += sceKernelGetProcessTimeWide() - tr0; return NULL; }
	void *d = malloc(size + 1);
	int ok = d && sceIoRead(fd, d, size + 1) == size;   /* exactly size bytes, no more */
	sceIoClose(fd);
	tc_us_read += sceKernelGetProcessTimeWide() - tr0;
	if (!ok) { free(d); return NULL; }
	ramc_put(key, d, size);
	tc_src = 2;
	return d;
}
static void texcache_put(uint64_t key, const void *d, int size) {
	ramc_put(key, d, size);
	char path[96];
	texcache_path(path, key);
	SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
	if (fd < 0) return;
	int ok = sceIoWrite(fd, d, size) == size;
	sceIoClose(fd);
	if (!ok) sceIoRemove(path);
}
uint64_t glwrap_tc_us(void) { return tc_us_hit + tc_us_miss; }
static void texcache_stats(int hit, uint64_t t0) {
	uint64_t dt = sceKernelGetProcessTimeWide() - t0;
	if (hit) { tc_hits++; tc_us_hit += dt; } else { tc_miss++; tc_us_miss += dt; }
	unsigned n = tc_hits + tc_miss;
	if (n <= 3 || n % 50 == 0)
		L("cache texturas: %u leidas (%u ms), %u convertidas (%u ms) | hash %u ms, lectura tarjeta %u ms, desde RAM %u, hilo %s", tc_hits,
		  (unsigned)(tc_us_hit / 1000), tc_miss, (unsigned)(tc_us_miss / 1000), (unsigned)(tc_us_hash / 1000),
		  (unsigned)(tc_us_read / 1000), ramc_hits, on_render_thread_early() ? "RENDER" : "carga");
}

/* RGBA8/RGB8 -> DXT1 (mode 1) or DXT5 (mode 2) */
static void *rgba_to_dxt(const uint8_t *src, int w, int h, int bpp, int mode, int *out_size) {
	int bw = (w + 3) / 4, bh = (h + 3) / 4, bs = mode == 1 ? 8 : 16;
	uint8_t *dst = malloc(bw * bh * bs);
	if (!dst) return NULL;
	uint8_t px[64];
	for (int by = 0; by < bh; by++)
		for (int bx = 0; bx < bw; bx++) {
			for (int y = 0; y < 4; y++) {
				int sy = by * 4 + y; if (sy >= h) sy = h - 1;
				for (int x = 0; x < 4; x++) {
					int sx = bx * 4 + x; if (sx >= w) sx = w - 1;
					const uint8_t *s = src + (sy * w + sx) * bpp;
					uint8_t *d = px + (y * 4 + x) * 4;
					d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = bpp == 4 ? s[3] : 255;
				}
			}
			stb_compress_dxt_block(dst + (by * bw + bx) * bs, px, mode == 2, 0);
		}
	*out_size = bw * bh * bs;
	return dst;
}

static int has_alpha(const uint8_t *p, int w, int h) {
	for (int i = 0, n = w * h; i < n; i++) if (p[i * 4 + 3] != 255) return 1;
	return 0;
}

/* Expand packed 16-bit texels to RGBA8 so they can be compressed too. */
static uint8_t *expand16(const uint16_t *s, int w, int h, GLenum type) {
	uint8_t *d = malloc((size_t)w * h * 4);
	if (!d) return NULL;
	for (int i = 0, n = w * h; i < n; i++) {
		uint16_t v = s[i];
		uint8_t *o = d + i * 4;
		if (type == GL_UNSIGNED_SHORT_4_4_4_4) {
			o[0] = ((v >> 12) & 15) * 17; o[1] = ((v >> 8) & 15) * 17; o[2] = ((v >> 4) & 15) * 17; o[3] = (v & 15) * 17;
		} else if (type == GL_UNSIGNED_SHORT_5_5_5_1) {
			int r = (v >> 11) & 31, g = (v >> 6) & 31, b = (v >> 1) & 31;
			o[0] = (r << 3) | (r >> 2); o[1] = (g << 3) | (g >> 2); o[2] = (b << 3) | (b >> 2); o[3] = (v & 1) ? 255 : 0;
		} else { /* 5_6_5 */
			int r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
			o[0] = (r << 3) | (r >> 2); o[1] = (g << 2) | (g >> 4); o[2] = (b << 3) | (b >> 2); o[3] = 255;
		}
	}
	return d;
}
static int is16(GLenum fmt, GLenum type) {
	return (type == GL_UNSIGNED_SHORT_4_4_4_4 || type == GL_UNSIGNED_SHORT_5_5_5_1) ? fmt == GL_RGBA :
	       (type == GL_UNSIGNED_SHORT_5_6_5 ? fmt == GL_RGB : 0);
}

static int bytes_per_pixel(GLenum fmt, GLenum type);
/* Census of big textures that stay uncompressed, to know what else eats memory. */
static unsigned plain_logged = 0;
static unsigned long long plain_bytes = 0;
static void note_plain(int id, int level, GLint ifmt, int w, int h, GLenum fmt, GLenum type, const void *data) {
	int bpp = bytes_per_pixel(fmt, type);
	unsigned sz = (unsigned)w * h * (bpp < 0 ? 2 : (bpp ? bpp : 4));
	if (level == 0) plain_bytes += sz;
	if (level == 0 && sz >= 128 * 1024 && plain_logged < 60) {
		plain_logged++;
		L("textura sin comprimir %d: %dx%d ifmt 0x%X fmt 0x%X tipo 0x%X %s | total sin comprimir %u KB", id, w, h, ifmt, fmt,
		  type, data ? "con datos" : "SIN datos (render target?)", (unsigned)(plain_bytes / 1024));
	}
}

static int dxt_eligible(GLint ifmt, GLenum fmt, GLenum type) {
	return type == GL_UNSIGNED_BYTE && (fmt == GL_RGBA || fmt == GL_RGB) && (GLenum)ifmt == fmt;
}

static int upload_dxt(GLenum target, GLint level, int mode, int w, int h, int bpp, const void *px) {
	int bs = mode == 1 ? 8 : 16, size = ((w + 3) / 4) * ((h + 3) / 4) * bs;
	void *d = NULL;
	uint64_t key = 0, t0 = sceKernelGetProcessTimeWide();
	if (size >= TEXCACHE_MIN) {
		uint32_t hdr[4] = { (uint32_t)w, (uint32_t)h, (uint32_t)bpp, (uint32_t)mode };
		key = fast_hash(px, (size_t)w * h * bpp, fast_hash(hdr, sizeof(hdr), 0x41424731));
		d = texcache_get(key, size);
	}
	if (d) texcache_stats(1, t0);
	else {
		tc_src = 0;
		d = rgba_to_dxt(px, w, h, bpp, mode, &size);
		if (!d) return 0;
		if (key) { texcache_put(key, d, size); texcache_stats(0, t0); }
	}
	if (size >= 256 * 1024) {
		static unsigned n = 0;
		if (n++ < 80) L("DIAG: subida DXT%d tex %d nivel %d %dx%d desde %s, clave %016llX, primeros bytes %08X %08X, hilo %s",
		                mode == 1 ? 1 : 5, (int)bound_tex2d(), (int)level, w, h, key && tc_src == 1 ? "RAM" : key && tc_src == 2 ? "tarjeta" : "conversion",
		                (unsigned long long)key, ((uint32_t *)d)[0], ((uint32_t *)d)[1], tls_prep ? "carga" : "render");
	}
	submit_ctex(target, level, mode == 1 ? GL_COMPRESSED_RGB_S3TC_DXT1_EXT : GL_COMPRESSED_RGBA_S3TC_DXT5_EXT, w, h, size, d);
	long long plain = (long long)w * h * 4;   /* vitaGL stores RGB as RGBA too */
	if (plain > size) dxt_saved += plain - size;
	return 1;
}

static int bound_tex_is_dxt(void) {
	GLint id = 0;
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &id);
	return id > 0 && id < MAX_TEX_ID && dxt_mode[id];
}

static int bytes_per_pixel(GLenum fmt, GLenum type) {
	if (type == GL_UNSIGNED_BYTE) {
		switch (fmt) {
		case GL_RGBA: return 4;
		case GL_RGB: return 3;
		case GL_LUMINANCE_ALPHA: return 2;
		case GL_LUMINANCE: case GL_ALPHA: return 1;
		}
		return 0;
	}
	if (type == GL_UNSIGNED_SHORT_5_6_5 || type == GL_UNSIGNED_SHORT_4_4_4_4 || type == GL_UNSIGNED_SHORT_5_5_5_1)
		return -2; /* packed 16-bit: nearest sampling */
	return 0;
}

static void *downscale(const void *src, int w, int h, int bpp) {
	int nw = w / 2, nh = h / 2;
	if (bpp < 0) {
		uint16_t *d = malloc(nw * nh * 2);
		if (!d) return NULL;
		const uint16_t *s = src;
		for (int y = 0; y < nh; y++)
			for (int x = 0; x < nw; x++)
				d[y * nw + x] = s[(y * 2) * w + x * 2];
		return d;
	}
	uint8_t *d = malloc(nw * nh * bpp);
	if (!d) return NULL;
	const uint8_t *s = src;
	int stride = w * bpp;
	for (int y = 0; y < nh; y++) {
		const uint8_t *r0 = s + (y * 2) * stride, *r1 = r0 + stride;
		uint8_t *o = d + y * nw * bpp;
		for (int x = 0; x < nw; x++)
			for (int c = 0; c < bpp; c++) {
				int i = x * 2 * bpp + c;
				o[x * bpp + c] = (r0[i] + r0[i + bpp] + r1[i] + r1[i + bpp] + 2) >> 2;
			}
	}
	return d;
}

void glTexImage2D_impl(GLenum target, GLint level, GLint ifmt, GLsizei w, GLsizei h,
                       GLint border, GLenum fmt, GLenum type, const void *data) {
	if (!tls_prep && target == GL_TEXTURE_2D && level == 0) tex_mark(bound_tex2d(), data ? 1 : 2, w, h);
	if (!tls_prep && target == GL_TEXTURE_2D && !mip_upload_ok(bound_tex2d(), level, w, h)) return;
	if (!tls_prep && target == GL_TEXTURE_2D) { GLint b = bound_tex2d(); if (b > 0 && b < MAX_TEX_ID) tex_dirty[b] = 1; }
	/* Empty 16-bit RGBA textures are render targets; vitaGL cannot draw into 4444/5551, use RGBA8 */
	if (!data && fmt == GL_RGB && type == GL_UNSIGNED_SHORT_5_6_5) {
		/* same for 565 render targets (the game's glow/blur passes) */
		/* RGBA8, the GPU has no 24-bit color surface */
		static unsigned n565 = 0;
		if (n565++ < 10) L("render target %dx%d RGB565 -> RGBA8", (int)w, (int)h);
		type = GL_UNSIGNED_BYTE;
		ifmt = GL_RGBA;
		fmt = GL_RGBA;
	}
	if (!data && fmt == GL_RGB && type == GL_UNSIGNED_BYTE) {   /* same reason: no 24-bit surface */
		ifmt = GL_RGBA;
		fmt = GL_RGBA;
	}
	if (!data && fmt == GL_RGBA && (type == GL_UNSIGNED_SHORT_4_4_4_4 || type == GL_UNSIGNED_SHORT_5_5_5_1)) {
		static unsigned n = 0;
		if (n++ < 10) L("render target %dx%d de 16 bits -> RGBA8", (int)w, (int)h);
		type = GL_UNSIGNED_BYTE;
		ifmt = GL_RGBA;
	}
	if (target == GL_TEXTURE_2D) {
		GLint id = bound_tex2d();
		if (id > 0 && id < MAX_TEX_ID) {
			int bpp = bytes_per_pixel(fmt, type);
			if (level == 0) {
				SHIFTED[id] = 0;
				DXTMODE[id] = 0;
				int cw = w, ch = h, k = 0;
				void *cur = (void *)data, *owned = NULL;
				if (data && bpp && (w > TEX_MAX || h > TEX_MAX)) {
					while ((cw > TEX_MAX || ch > TEX_MAX) && cw >= 2 && ch >= 2 && !(cw & 1) && !(ch & 1)) {
						void *small = downscale(cur, cw, ch, bpp);
						if (!small) break;
						free(owned);
						owned = cur = small;
						cw /= 2; ch /= 2; k++;
					}
					if (k && downscaled_count++ < 30)
						L("textura %d reducida %dx%d -> %dx%d", (int)id, (int)w, (int)h, cw, ch);
				}
				/* 16-bit textures: expand and compress as well */
				/* Small 16-bit textures are effects and particles, DXT5 looks bad on them */
				int fx16 = (type == GL_UNSIGNED_SHORT_4_4_4_4 || type == GL_UNSIGNED_SHORT_5_5_5_1) && cw <= 512 && ch <= 512;
				if (data && is16(fmt, type) && !fx16 && cw >= 64 && ch >= 64 && !(cw & 3) && !(ch & 3)) {
					uint8_t *rgba = expand16(cur, cw, ch, type);
					if (rgba) {
						int mode = type == GL_UNSIGNED_SHORT_5_6_5 ? 1 : 2;
						int ok = upload_dxt(target, 0, mode, cw, ch, 4, rgba);
						free(rgba);
						if (ok) {
							DXTMODE[id] = mode | 0x80;   /* 0x80: source is 16-bit */
							SHIFTED[id] = k;
							free(owned);
							dxt_count++;
							if (dxt_count <= 5 || dxt_count % 25 == 0)
								L("texturas ->DXT: %u (ultima %d %dx%d de 16 bits), ahorro total %u KB", dxt_count, (int)id, cw, ch,
								  (unsigned)(dxt_saved / 1024));
							return;
						}
					}
				}
				/* big RGBA/RGB textures: store compressed (4-8x less memory) */
				if (data && dxt_eligible(ifmt, fmt, type) && cw >= 128 && ch >= 128 && !(cw & 3) && !(ch & 3)) {
					int mode = (bpp == 3 || !has_alpha(cur, cw, ch)) ? 1 : 2;
					if (upload_dxt(target, 0, mode, cw, ch, bpp, cur)) {
						DXTMODE[id] = mode;
						SHIFTED[id] = k;
						free(owned);
						dxt_count++;
						if (dxt_count <= 5 || dxt_count % 25 == 0)
							L("texturas RGBA->DXT: %u (ultima %d %dx%d DXT%d), ahorro total %u KB",
							  dxt_count, (int)id, cw, ch, mode == 1 ? 1 : 5, (unsigned)(dxt_saved / 1024));
						return;
					}
				}
				if (!tls_prep) note_plain(id, 0, ifmt, cw, ch, fmt, type, cur);
				if (k) {
					if (!tls_prep) glTexImage2D(target, 0, ifmt, cw, ch, border, fmt, type, cur);
					free(owned);
					SHIFTED[id] = k;
					return;
				}
			} else if (SHIFTED[id] || DXTMODE[id]) {
				/* drop mip levels that are still bigger than what we kept */
				if (level < SHIFTED[id]) return;
				GLint lvl = level - SHIFTED[id];
				if (DXTMODE[id]) {
					int mode = DXTMODE[id] & 0x7F;
					if (data && (DXTMODE[id] & 0x80) && is16(fmt, type)) {
						uint8_t *rgba = expand16(data, w, h, type);
						if (rgba) { upload_dxt(target, lvl, mode, w, h, 4, rgba); free(rgba); }
					} else if (data && dxt_eligible(ifmt, fmt, type))
						upload_dxt(target, lvl, mode, w, h, bpp, data);
					return;
				}
				if (!tls_prep) glTexImage2D(target, lvl, ifmt, w, h, border, fmt, type, data);
				return;
			}
		}
	}
	if (!tls_prep) glTexImage2D(target, level, ifmt, w, h, border, fmt, type, data);
}

/* Not possible on a texture stored as DXT */
static void tex_sub_image(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, GLenum fmt, GLenum type, const void *data) {
	if (target == GL_TEXTURE_2D) {
		GLint id = 0;
		glGetIntegerv(GL_TEXTURE_BINDING_2D, &id);
		static unsigned n = 0;
		if (n++ < 40)
			L("glTexSubImage2D tex %d nivel %d en (%d,%d) %dx%d fmt 0x%X tipo 0x%X%s%s", (int)id, (int)level, (int)x, (int)y,
			  (int)w, (int)h, fmt, type, (id > 0 && id < MAX_TEX_ID && shifted[id]) ? " [REDUCIDA]" : "",
			  (id > 0 && id < MAX_TEX_ID && dxt_mode[id]) ? " [DXT, ignorado]" : "");
		if (id > 0 && id < MAX_TEX_ID && dxt_mode[id]) return;
	}
	glTexSubImage2D(target, level, x, y, w, h, fmt, type, data);
}
static void generate_mipmap(GLenum target) {
	if (target == GL_TEXTURE_2D && bound_tex_is_dxt()) return;
	glGenerateMipmap(target);
}

/* ------------------------------------------------ GPU memory accounting -- */
/* Logs what (besides textures) eats vitaGL memory, to find the VRAM hog. */
static unsigned long long buf_bytes = 0, ctex_bytes = 0, rb_bytes = 0;
static unsigned buf_calls = 0, ctex_calls = 0;

static void report(const char *what, unsigned size) {
	/* vglMemFree walks vitaGL's allocator without a lock: never from a loader thread */
	if (tls_prep || !on_render_thread_early()) return;
	static unsigned long long last_total = 0;
	unsigned long long total = buf_bytes + ctex_bytes + rb_bytes;
	if (size >= 4 * 1024 * 1024 || total - last_total >= 8 * 1024 * 1024) {
		L("GPU: %s de %u KB | acumulado buffers %u KB (%u), comprimidas %u KB (%u), renderbuffers %u KB | VRAM libre %u KB RAM libre %u KB",
		  what, size / 1024, (unsigned)(buf_bytes / 1024), buf_calls, (unsigned)(ctex_bytes / 1024), ctex_calls,
		  (unsigned)(rb_bytes / 1024), (unsigned)(vglMemFree(VGL_MEM_VRAM) / 1024), (unsigned)(vglMemFree(VGL_MEM_RAM) / 1024));
		last_total = total;
	}
}

/* Dynamic buffers are updated in place when they already fit, instead of a new allocation
 * per glBufferData. */
/* vitaGL does not report GL_*_BUFFER_BINDING, so bindings are tracked here */
static GLuint r_abuf = 0, r_ebuf = 0;
static void bind_buffer_tracked(GLenum target, GLuint buf);

/* vitaGL buffer names are addresses, so capacities go in a hash table */
#define BUF_HASH_SIZE 16384 /* power of two */
typedef struct { GLuint name; GLsizeiptr cap, used; } buf_slot;
static buf_slot buf_table[BUF_HASH_SIZE];
static unsigned long long buf_reused = 0;

static unsigned buf_hash(GLuint n) { n ^= n >> 16; n *= 0x45d9f3b; n ^= n >> 16; return n & (BUF_HASH_SIZE - 1); }

static buf_slot *buf_find(GLuint name, int create) {
	unsigned h = buf_hash(name);
	buf_slot *tomb = NULL;
	for (unsigned i = 0; i < BUF_HASH_SIZE; i++) {
		buf_slot *s = &buf_table[(h + i) & (BUF_HASH_SIZE - 1)];
		if (s->name == name) return s;
		if (s->name == 0) return create ? (tomb ? tomb : s) : NULL;
		if (s->name == 0xFFFFFFFFu && !tomb) tomb = s;
	}
	return create ? tomb : NULL;
}

/* debug: last writes/deletes of every buffer */
typedef struct { char op; uint8_t tgt; uint16_t frame; uint32_t vgl_bound, off, size, ptr; uint8_t head[8]; } bh_ev;
typedef struct { GLuint id; uint8_t n; bh_ev ev[8]; } bh_slot;
#define BH_SLOTS 8192
static bh_slot bh_table[BH_SLOTS];
static unsigned bh_frame = 0;
extern uint32_t vertex_array_unit;     /* vitaGL: bound GL_ARRAY_BUFFER */
static uint32_t vgl_bound_ebo(void);
static void buf_hist(char op, GLenum target, GLuint id, uint32_t off, uint32_t size, const void *data) {
	if (!id) return;
	unsigned h = (id * 2654435761u) >> 19;
	bh_slot *s = NULL;
	for (unsigned k = 0; k < 64; k++) {
		bh_slot *c = &bh_table[(h + k) & (BH_SLOTS - 1)];
		if (c->id == id || !c->id) { s = c; break; }
	}
	if (!s) s = &bh_table[h & (BH_SLOTS - 1)];
	if (s->id != id) { s->id = id; s->n = 0; }
	bh_ev *e = &s->ev[s->n++ & 7];
	e->op = op; e->tgt = target == GL_ARRAY_BUFFER ? 'A' : target == GL_ELEMENT_ARRAY_BUFFER ? 'E' : '?';
	e->frame = (uint16_t)bh_frame; e->off = off; e->size = size;
	e->vgl_bound = target == GL_ARRAY_BUFFER ? vertex_array_unit : target == GL_ELEMENT_ARRAY_BUFFER ? vgl_bound_ebo() : 0;
	e->ptr = (uint32_t)(uintptr_t)data;
	memset(e->head, 0, 8);
	if (data) memcpy(e->head, data, size < 8 ? size : 8);
}
static const bh_slot *buf_hist_get(GLuint id) {
	unsigned h = (id * 2654435761u) >> 19;
	for (unsigned k = 0; k < 64; k++) {
		const bh_slot *c = &bh_table[(h + k) & (BH_SLOTS - 1)];
		if (c->id == id) return c;
		if (!c->id) return NULL;
	}
	return NULL;
}

static void ib_forget(GLuint id);
static void buf_event(char op, GLenum t, GLuint id);
static void forget_buffers(GLsizei n, const GLuint *ids) {
	for (GLsizei i = 0; ids && i < n; i++) {
		buf_hist('D', 0, ids[i], 0, 0, NULL);
		buf_event(ids[i] == r_abuf ? 'D' : ids[i] == r_ebuf ? 'E' : 'd', 0, ids[i]);
		ib_forget(ids[i]);
		buf_slot *s = buf_find(ids[i], 0);
		if (s) { s->name = 0xFFFFFFFFu; s->cap = 0; } /* tombstone */
		if (ids[i] == r_abuf) r_abuf = 0;
		if (ids[i] == r_ebuf) r_ebuf = 0;
	}
}

static void buf_subdata(GLenum target, GLintptr off, GLsizeiptr size, const void *data);
static void ib_store(GLenum target, GLuint id, GLintptr off, GLsizeiptr size, const void *data, int realloc_all);
static unsigned long long bd_null = 0, bd_new = 0, bd_grow = 0, bd_noid = 0;

void glBufferData_impl(GLenum target, GLsizeiptr size, const void *data, GLenum usage) {
	GLuint id = (target == GL_ARRAY_BUFFER) ? r_abuf : r_ebuf;
	buf_hist(data ? 'B' : 'N', target, id, 0, (uint32_t)size, data);
	buf_slot *slot = id ? buf_find(id, 0) : NULL;
	/* 1.8.7 refills the same dynamic buffer several times per frame; updating in place
	 * overwrote vertices the GPU had not drawn yet (race geometry turned into spikes) */
	const int reuse_ok = 1;   /* in-place reuse was not the cause; without it memory piled up (GPU crash) */
	if (reuse_ok && slot && size > 0 && slot->cap >= size) {
		/* Enough storage already: update in place */
		slot->used = size;
		if (data)
			buf_subdata(target, 0, size, data);
		else
			bd_null++;
		if ((buf_reused++ % 20000) == 0)
			L("buffers reutilizados: %llu (huerfanos NULL %llu)", buf_reused, bd_null);
		return;
	}
	if (!id) { if (bd_noid < 5) L("glBufferData sin buffer vinculado: target 0x%X tam %d data %p", target, (int)size, data); bd_noid++; }
	else if (!slot) bd_new++;
	else bd_grow++;
	if (((bd_new + bd_grow + bd_noid) % 5000) == 1)
		L("glBufferData realoca: nuevos %llu, crecen %llu, sin id %llu, reutilizados %llu",
		  bd_new, bd_grow, bd_noid, buf_reused);
	buf_bytes += size; buf_calls++;
	glBufferData(target, size, data, usage);
	if (id) {
		buf_slot *s = slot ? slot : buf_find(id, 1);
		if (s) { s->name = id; s->cap = size; s->used = size; }
		ib_store(target, id, 0, size, data, 1);
	}
	report("glBufferData", size);
}

/* ------------------------------------------------------- ETC1 -> DXT1 -- */
/* ETC1 -> DXT1, block by block. The GPU has no ETC1 and vitaGL would expand it to RGBA. */
extern void stb_compress_dxt_block(unsigned char *dest, const unsigned char *src_rgba, int alpha, int mode);

static const int etc1_mod[8][4] = {
	{ 2, 8, -2, -8 }, { 5, 17, -5, -17 }, { 9, 29, -9, -29 }, { 13, 42, -13, -42 },
	{ 18, 60, -18, -60 }, { 24, 80, -24, -80 }, { 33, 106, -33, -106 }, { 47, 183, -47, -183 },
};

static inline uint8_t clamp255(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }

/* Decodes one 8-byte ETC1 block into 16 RGBA pixels (row-major 4x4). */
static void etc1_decode_block(const uint8_t *b, uint8_t out[64]) {
	uint32_t hi = (b[0] << 24) | (b[1] << 16) | (b[2] << 8) | b[3];
	uint32_t lo = (b[4] << 24) | (b[5] << 16) | (b[6] << 8) | b[7];
	int diff = (hi >> 1) & 1, flip = hi & 1;
	int r[2], g[2], bl[2];
	if (diff) {
		int r1 = (hi >> 27) & 31, g1 = (hi >> 19) & 31, b1 = (hi >> 11) & 31;
		int dr = (hi >> 24) & 7, dg = (hi >> 16) & 7, db = (hi >> 8) & 7;
		if (dr & 4) dr -= 8;
		if (dg & 4) dg -= 8;
		if (db & 4) db -= 8;
		int r2 = r1 + dr, g2 = g1 + dg, b2 = b1 + db;
		r[0] = (r1 << 3) | (r1 >> 2); g[0] = (g1 << 3) | (g1 >> 2); bl[0] = (b1 << 3) | (b1 >> 2);
		r[1] = ((r2 & 31) << 3) | ((r2 & 31) >> 2); g[1] = ((g2 & 31) << 3) | ((g2 & 31) >> 2); bl[1] = ((b2 & 31) << 3) | ((b2 & 31) >> 2);
	} else {
		r[0] = ((hi >> 28) & 15) * 17; r[1] = ((hi >> 24) & 15) * 17;
		g[0] = ((hi >> 20) & 15) * 17; g[1] = ((hi >> 16) & 15) * 17;
		bl[0] = ((hi >> 12) & 15) * 17; bl[1] = ((hi >> 8) & 15) * 17;
	}
	int table[2] = { (hi >> 5) & 7, (hi >> 2) & 7 };
	for (int x = 0; x < 4; x++) {
		for (int y = 0; y < 4; y++) {
			int sub = flip ? (y >= 2) : (x >= 2);
			int bit = x * 4 + y;
			int idx = ((lo >> bit) & 1) | (((lo >> (bit + 16)) & 1) << 1);
			int m = etc1_mod[table[sub]][idx];
			uint8_t *p = out + (y * 4 + x) * 4;
			p[0] = clamp255(r[sub] + m);
			p[1] = clamp255(g[sub] + m);
			p[2] = clamp255(bl[sub] + m);
			p[3] = 255;
		}
	}
}

static void *etc1_to_dxt1(const uint8_t *src, int w, int h, int *out_size) {
	int bw = (w + 3) / 4, bh = (h + 3) / 4;
	int size = bw * bh * 8;
	uint8_t *dst = malloc(size);
	if (!dst) return NULL;
	uint8_t px[64];
	for (int i = 0; i < bw * bh; i++) {
		etc1_decode_block(src + i * 8, px);
		stb_compress_dxt_block(dst + i * 8, px, 0, 0);
	}
	*out_size = size;
	return dst;
}

static unsigned etc1_converted = 0;

/* ---- ATC (Qualcomm) -> DXT -------------------------------------------- */
/* ATC -> DXT1 / DXT5. vitaGL's own ATC decoding is wrong. */
#define ATC_RGB 0x8C92
#define ATC_RGBA_EXPLICIT 0x8C93
#define ATC_RGBA_INTERP 0x87EE
static void atc_color(const uint8_t *b, uint8_t out[64]) {
	unsigned c0 = b[0] | (b[1] << 8), c1 = b[2] | (b[3] << 8);
	uint32_t idx = b[4] | (b[5] << 8) | (b[6] << 16) | ((uint32_t)b[7] << 24);
	int p[4][3];
	int r0 = (c0 >> 10) & 31, g0 = (c0 >> 5) & 31, b0 = c0 & 31;
	int r1 = (c1 >> 11) & 31, g1 = (c1 >> 5) & 63, b1 = c1 & 31;
	int C0[3] = { (r0 << 3) | (r0 >> 2), (g0 << 3) | (g0 >> 2), (b0 << 3) | (b0 >> 2) };
	int C1[3] = { (r1 << 3) | (r1 >> 2), (g1 << 2) | (g1 >> 4), (b1 << 3) | (b1 >> 2) };
	for (int k = 0; k < 3; k++) {
		if (!(c0 & 0x8000)) {
			p[0][k] = C0[k]; p[3][k] = C1[k];
			p[1][k] = (5 * C0[k] + 3 * C1[k]) / 8; p[2][k] = (3 * C0[k] + 5 * C1[k]) / 8;
		} else {
			p[0][k] = 0; p[2][k] = C0[k]; p[3][k] = C1[k];
			int v = C0[k] - C1[k] / 4; p[1][k] = v < 0 ? 0 : v;
		}
	}
	for (int i = 0; i < 16; i++) {
		int s = (idx >> (2 * i)) & 3;
		out[i * 4 + 0] = p[s][0]; out[i * 4 + 1] = p[s][1]; out[i * 4 + 2] = p[s][2]; out[i * 4 + 3] = 255;
	}
}
static void atc_alpha_interp(const uint8_t *b, uint8_t out[64]) {
	int a0 = b[0], a1 = b[1], a[8];
	a[0] = a0; a[1] = a1;
	if (a0 > a1) for (int i = 1; i < 7; i++) a[i + 1] = ((7 - i) * a0 + i * a1) / 7;
	else { for (int i = 1; i < 5; i++) a[i + 1] = ((5 - i) * a0 + i * a1) / 5; a[6] = 0; a[7] = 255; }
	uint64_t bits = 0;
	for (int i = 0; i < 6; i++) bits |= (uint64_t)b[2 + i] << (8 * i);
	for (int i = 0; i < 16; i++) out[i * 4 + 3] = a[(bits >> (3 * i)) & 7];
}
static void atc_alpha_explicit(const uint8_t *b, uint8_t out[64]) {
	for (int i = 0; i < 16; i++) { int v = (b[i / 2] >> ((i & 1) * 4)) & 15; out[i * 4 + 3] = v * 17; }
}
static void *atc_to_dxt(const uint8_t *src, GLenum fmt, int w, int h, int *out_size) {
	int bw = (w + 3) / 4, bh = (h + 3) / 4, in_bs = fmt == ATC_RGB ? 8 : 16, out_bs = fmt == ATC_RGB ? 8 : 16;
	uint8_t *dst = malloc((size_t)bw * bh * out_bs);
	if (!dst) return NULL;
	uint8_t px[64];
	for (int i = 0; i < bw * bh; i++) {
		const uint8_t *b = src + (size_t)i * in_bs;
		if (fmt == ATC_RGB) atc_color(b, px);
		else {
			atc_color(b + 8, px);
			if (fmt == ATC_RGBA_INTERP) atc_alpha_interp(b, px); else atc_alpha_explicit(b, px);
		}
		stb_compress_dxt_block(dst + (size_t)i * out_bs, px, fmt != ATC_RGB, 0);
	}
	*out_size = bw * bh * out_bs;
	return dst;
}
static unsigned atc_converted = 0;

void glCompressedTexImage2D_impl(GLenum target, GLint level, GLenum ifmt, GLsizei w, GLsizei h,
                                 GLint border, GLsizei size, const void *data) {
	if (!tls_prep && target == GL_TEXTURE_2D && level == 0) tex_mark(bound_tex2d(), data ? 1 : 2, w, h);
	if (!tls_prep && target == GL_TEXTURE_2D && !mip_upload_ok(bound_tex2d(), level, w, h)) return;
	if (!tls_prep && target == GL_TEXTURE_2D) { GLint b = bound_tex2d(); if (b > 0 && b < MAX_TEX_ID) tex_dirty[b] = 1; }
	if (target == GL_TEXTURE_2D && level == 0) {
		/* a reused texture name must not keep the flags of its previous owner */
		GLint id = bound_tex2d();
		if (id > 0 && id < MAX_TEX_ID) { DXTMODE[id] = 0; SHIFTED[id] = 0; }
	}
	ctex_bytes += size; ctex_calls++;
	if ((ifmt == ATC_RGB || ifmt == ATC_RGBA_EXPLICIT || ifmt == ATC_RGBA_INTERP) && data) {
		int osize = ((w + 3) / 4) * ((h + 3) / 4) * (ifmt == ATC_RGB ? 8 : 16);
		void *dxt = NULL;
		uint64_t key = 0, t0 = sceKernelGetProcessTimeWide();
		if (osize >= TEXCACHE_MIN) {
			uint32_t hdr[3] = { (uint32_t)w, (uint32_t)h, (uint32_t)ifmt };
			key = fast_hash(data, size, fast_hash(hdr, sizeof(hdr), 0x41544331));
			dxt = texcache_get(key, osize);
		}
		if (dxt) texcache_stats(1, t0);
		else {
			dxt = atc_to_dxt(data, ifmt, w, h, &osize);
			if (dxt && key) { texcache_put(key, dxt, osize); texcache_stats(0, t0); }
		}
		if (dxt) {
			submit_ctex(target, level, ifmt == ATC_RGB ? GL_COMPRESSED_RGB_S3TC_DXT1_EXT : GL_COMPRESSED_RGBA_S3TC_DXT5_EXT, w, h, osize, dxt);
			if (atc_converted++ < 5) L("textura ATC 0x%X %dx%d nivel %d convertida a DXT", ifmt, (int)w, (int)h, (int)level);
			return;
		}
	}
	if (ifmt == GL_ETC1_RGB8_OES && data) {
		int nsize = ((w + 3) / 4) * ((h + 3) / 4) * 8;
		void *dxt = NULL;
		uint64_t key = 0, t0 = sceKernelGetProcessTimeWide();
		if (nsize >= TEXCACHE_MIN) {
			uint32_t hdr[3] = { (uint32_t)w, (uint32_t)h, 0x45544331 };
			key = fast_hash(data, nsize, fast_hash(hdr, sizeof(hdr), 0x41424731));
			dxt = texcache_get(key, nsize);
		}
		if (dxt) texcache_stats(1, t0);
		else {
			dxt = etc1_to_dxt1(data, w, h, &nsize);
			if (dxt && key) { texcache_put(key, dxt, nsize); texcache_stats(0, t0); }
		}
		if (dxt) {
			submit_ctex(target, level, GL_COMPRESSED_RGB_S3TC_DXT1_EXT, w, h, nsize, dxt);
			if (etc1_converted++ < 5) L("textura ETC1 %dx%d nivel %d convertida a DXT1", (int)w, (int)h, (int)level);
			report("glCompressedTexImage2D(ETC1->DXT1)", size);
			return;
		}
	}
	if (ctex_calls <= 5) L("textura comprimida formato 0x%X %dx%d nivel %d", ifmt, (int)w, (int)h, (int)level);
	if (tls_prep) return;   /* native format: nothing to prepare, the render thread uploads it */
	ctex_upload(target, level, ifmt, w, h, border, size, data);
	report("glCompressedTexImage2D", size);
}

void glRenderbufferStorage_impl(GLenum target, GLenum ifmt, GLsizei w, GLsizei h) {
	rb_bytes += (unsigned long long)w * h * 4;
	L("renderbuffer 0x%X %dx%d", ifmt, (int)w, (int)h);
	/* Depth test does not work with GL_DEPTH_COMPONENT16 here, use packed depth/stencil */
	if (ifmt == 0x81A5 /* DEPTH_COMPONENT16 */ || ifmt == 0x81A6 /* DEPTH_COMPONENT24 */) {
		L("renderbuffer de profundidad 0x%X -> DEPTH24_STENCIL8", ifmt);
		ifmt = 0x88F0; /* GL_DEPTH24_STENCIL8_OES */
	}
	glRenderbufferStorage(target, ifmt, w, h);
	report("glRenderbufferStorage", w * h * 4);
}

/* ===================================================================== */
/* vitaGL has a single context and is not thread safe: GL calls from loader threads are
 * queued for the render thread. */
#include <pthread.h>
#include <psp2/kernel/threadmgr.h>

typedef enum {
	C_TEXIMAGE, C_CTEXIMAGE, C_TEXSUB, C_TEXPARAMI, C_TEXPARAMF, C_GENMIP, C_PIXELSTORE,
	C_BUFDATA, C_BUFSUB, C_DELTEX, C_DELBUF
} cmd_type;

typedef struct gl_cmd {
	struct gl_cmd *next;
	cmd_type type;
	GLuint obj;                 /* texture or buffer bound by the worker */
	GLenum target, e1, e2, e3;
	GLint i1, i2, i3, i4, i5, i6;
	GLfloat f;
	void *data;                 /* owned copy */
	GLsizeiptr size;
	tex_prep *prep;             /* texture already converted on the loader thread */
	volatile int ready;         /* 0 while the async loader is still preparing it */
	uint8_t rt;                 /* issued by the render thread (counted in tex_pending) */
	size_t abytes;
	struct gl_cmd *anext;
} gl_cmd;

static SceUID render_thid = -1;
static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;
static gl_cmd *q_head = NULL, *q_tail = NULL;
static __thread GLuint w_tex2d = 0, w_abuf = 0, w_ebuf = 0;
static unsigned queued_total = 0, prepared_uploads = 0;

/* runs the upload logic on the calling (loader) thread in prepare mode */
static void prepare_texture(gl_cmd *c) {
	if (c->obj == 0 || c->obj >= MAX_TEX_ID || !c->data) return;
	tex_prep *p = calloc(1, sizeof(*p));
	if (!p) return;
	tls_prep = 1; tls_tex = c->obj; tls_out = p;
	if (c->type == C_TEXIMAGE)
		glTexImage2D_impl(c->target, c->i1, c->i2, c->i3, c->i4, c->i5, c->e1, c->e2, c->data);
	else
		glCompressedTexImage2D_impl(c->target, c->i1, c->e1, c->i3, c->i4, c->i5, c->size, c->data);
	tls_prep = 0; tls_out = NULL;
	if (!p->valid) { free(p); return; }   /* plain upload: the render thread does it as before */
	p->set_state = (c->i1 == 0);
	p->dmode = w_dxt_mode[c->obj];
	p->shift = w_shifted[c->obj];
	free(c->data);
	c->data = NULL;
	c->prep = p;
}

static void *async_loader(void *arg);
static int on_render_thread(void) { return render_thid < 0 || sceKernelGetThreadId() == render_thid; }
static int on_render_thread_early(void) { return on_render_thread(); }

void gl_threads_init(void) {
	render_thid = sceKernelGetThreadId();
	/* stb_dxt builds its tables on first use, do it before the loader threads start */
	uint8_t px[64] = {0}, out[16];
	stb_compress_dxt_block(out, px, 1, 0);
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setstacksize(&at, 512 * 1024);
	pthread_t th;
	if (pthread_create(&th, &at, async_loader, NULL) == 0) L("hilo de carga de texturas en segundo plano iniciado");
	else L("no se pudo crear el hilo de carga de texturas");
	pthread_attr_destroy(&at);
}

static void note_worker(const char *fn) {
	static const char *seen[32]; static int n = 0;
	for (int i = 0; i < n; i++) if (seen[i] == fn) return;
	if (n < 32) { seen[n++] = fn; L("GL desde hilo secundario: %s (se ejecuta en el hilo de render)", fn); }
}

static void enqueue(gl_cmd *c) {
	c->next = NULL;
	pthread_mutex_lock(&q_lock);
	if (q_tail) q_tail->next = c; else q_head = c;
	q_tail = c;
	queued_total++;
	pthread_mutex_unlock(&q_lock);
}

static gl_cmd *new_cmd(cmd_type t) { gl_cmd *c = calloc(1, sizeof(gl_cmd)); c->type = t; c->ready = 1; return c; }

/* Background preparation of big textures uploaded by the render thread */
#define ASYNC_MIN (0x7FFFFFFF)   /* off for now: the replayed font updates lost GL_UNPACK_ALIGNMENT and a menu atlas got another image */
#define ASYNC_MAX_BYTES (40u * 1024 * 1024)   /* copies waiting in memory */
static uint16_t tex_pending[MAX_TEX_ID];
static unsigned pending_total = 0, async_count = 0;
static volatile unsigned async_bytes = 0;
static pthread_mutex_t aj_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t aj_cond = PTHREAD_COND_INITIALIZER;
static gl_cmd *aj_head = NULL, *aj_tail = NULL;
static void prepare_texture(gl_cmd *c);
static void *async_loader(void *arg) {
	(void)arg;
	for (;;) {
		pthread_mutex_lock(&aj_lock);
		while (!aj_head) pthread_cond_wait(&aj_cond, &aj_lock);
		gl_cmd *c = aj_head;
		aj_head = c->anext;
		if (!aj_head) aj_tail = NULL;
		pthread_mutex_unlock(&aj_lock);
		prepare_texture(c);
		__sync_fetch_and_sub(&async_bytes, c->abytes);
		__sync_synchronize();
		c->ready = 1;
	}
	return NULL;
}
static void rt_enqueue(gl_cmd *c) {
	c->rt = 1;
	if (c->obj > 0 && c->obj < MAX_TEX_ID) { tex_pending[c->obj]++; pending_total++; }
	enqueue(c);
}
static void async_push(gl_cmd *c, size_t bytes) {
	c->ready = 0; c->abytes = bytes;
	__sync_fetch_and_add(&async_bytes, bytes);
	rt_enqueue(c);
	pthread_mutex_lock(&aj_lock);
	c->anext = NULL;
	if (aj_tail) aj_tail->anext = c; else aj_head = c;
	aj_tail = c;
	pthread_cond_signal(&aj_cond);
	pthread_mutex_unlock(&aj_lock);
	if (async_count++ % 50 == 0) L("texturas cargadas en segundo plano: %u", async_count);
}
static void tex_placeholder(void) {
	static const uint32_t white = 0xFFFFFFFF;
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &white);
}
/* render thread: texture bound now, if it has queued work */
static GLuint rt_pending(GLenum target) {
	if (!pending_total || target != GL_TEXTURE_2D) return 0;
	GLint b = bound_tex2d();
	return (b > 0 && b < MAX_TEX_ID && tex_pending[b]) ? (GLuint)b : 0;
}
static void *dup_data(const void *p, size_t n) {
	if (!p || !n) return NULL;
	void *d = malloc(n);
	if (d) memcpy(d, p, n);
	return d;
}
static size_t image_bytes(GLsizei w, GLsizei h, GLenum fmt, GLenum type) {
	int bpp = bytes_per_pixel(fmt, type);
	if (bpp < 0) bpp = 2;
	if (!bpp) bpp = 4;
	size_t row = ((size_t)w * bpp + 3) & ~3;
	return row * h;
}

static void del_textures_locked(GLsizei n, const GLuint *ids);
static void del_buffers_locked(GLsizei n, const GLuint *ids);
/* Runs on the render thread: replay queued worker commands. */
void gl_process_queue(void) {
	diag_frame++;
	pthread_mutex_lock(&q_lock);
	gl_cmd *c = q_head;
	q_head = q_tail = NULL;
	pthread_mutex_unlock(&q_lock);
	if (!c) return;
	GLint saved_tex = 0, saved_ab = 0, saved_eb = 0;
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &saved_tex);
	saved_ab = r_abuf;
	saved_eb = r_ebuf;
	while (c && c->ready) {
		gl_cmd *n = c->next;
		if (c->rt && c->obj > 0 && c->obj < MAX_TEX_ID && tex_pending[c->obj]) { tex_pending[c->obj]--; pending_total--; }
		switch (c->type) {
		case C_TEXIMAGE:
		case C_CTEXIMAGE:
			glBindTexture(GL_TEXTURE_2D, c->obj);
			if (c->prep && !mip_upload_ok(c->obj, c->i1, c->i3, c->i4)) {
				free(c->prep->data); free(c->prep); c->prep = NULL;
				break;
			}
			if (c->obj > 0 && c->obj < MAX_TEX_ID) tex_dirty[c->obj] = 1;
			if (c->prep) {
				tex_prep *p = c->prep;
				ctex_upload(c->target, p->level, p->glfmt, p->w, p->h, 0, p->size, p->data);
				if (c->i1 == 0) tex_mark(c->obj, 1, c->i3, c->i4);   /* the game's size, not the reduced one */
				if (p->set_state && c->obj > 0 && c->obj < MAX_TEX_ID) { dxt_mode[c->obj] = p->dmode; shifted[c->obj] = p->shift; }
				free(p->data);
				free(p);
				if (prepared_uploads++ % 100 == 0) L("texturas preparadas en hilos de carga: %u", prepared_uploads);
			} else if (c->type == C_TEXIMAGE)
				glTexImage2D_impl(c->target, c->i1, c->i2, c->i3, c->i4, c->i5, c->e1, c->e2, c->data);
			else
				glCompressedTexImage2D_impl(c->target, c->i1, c->e1, c->i3, c->i4, c->i5, c->size, c->data);
			break;
		case C_TEXSUB:
			glBindTexture(GL_TEXTURE_2D, c->obj);
			tex_sub_image(c->target, c->i1, c->i2, c->i3, c->i4, c->i5, c->e1, c->e2, c->data);
			break;
		case C_TEXPARAMI:
			glBindTexture(GL_TEXTURE_2D, c->obj);
			glTexParameteri(c->target, c->e1, c->i1);
			break;
		case C_TEXPARAMF:
			glBindTexture(GL_TEXTURE_2D, c->obj);
			glTexParameterf(c->target, c->e1, c->f);
			break;
		case C_GENMIP:
			glBindTexture(GL_TEXTURE_2D, c->obj);
			generate_mipmap(c->target);
			break;
		case C_PIXELSTORE:
			glPixelStorei(c->e1, c->i1);
			break;
		case C_BUFDATA:
			bind_buffer_tracked(c->target, c->obj);
			glBufferData_impl(c->target, c->size, c->data, c->e1);
			break;
		case C_BUFSUB:
			bind_buffer_tracked(c->target, c->obj);
			buf_subdata(c->target, c->i1, c->size, c->data);
			break;
		case C_DELTEX:
			del_textures_locked(c->i1, c->data);
			break;
		case C_DELBUF:
			forget_buffers(c->i1, c->data);
			del_buffers_locked(c->i1, c->data);
			break;
		}
		free(c->data);
		free(c);
		c = n;
	}
	if (c) {   /* still being prepared: keep it and everything after it, in order */
		gl_cmd *t = c;
		while (t->next) t = t->next;
		pthread_mutex_lock(&q_lock);
		t->next = q_head;
		q_head = c;
		if (!q_tail) q_tail = t;
		pthread_mutex_unlock(&q_lock);
	}
	glBindTexture(GL_TEXTURE_2D, saved_tex);
	bind_buffer_tracked(GL_ARRAY_BUFFER, saved_ab);
	bind_buffer_tracked(GL_ELEMENT_ARRAY_BUFFER, saved_eb);
}

/* ---- wrappers given to the game (render thread passes straight through) -- */

void glBindTexture_w(GLenum target, GLuint tex) {
	if (tex == 0xFFFFFFFFu) tex = 0;   /* "unknown" mark */
	if (on_render_thread() || target != GL_TEXTURE_2D) { glBindTexture(target, tex); return; }
	note_worker("glBindTexture");
	w_tex2d = tex;
}
void glTexImage2D_w(GLenum target, GLint level, GLint ifmt, GLsizei w, GLsizei h, GLint border, GLenum fmt, GLenum type, const void *data) {
	if (on_render_thread() && target == GL_TEXTURE_2D) {
		GLint b = bound_tex2d();
		size_t nb = image_bytes(w, h, fmt, type);
		int pend = b > 0 && b < MAX_TEX_ID && tex_pending[b];
		int big = level == 0 && data && nb >= ASYNC_MIN && async_bytes + nb <= ASYNC_MAX_BYTES && b > 0 && b < MAX_TEX_ID;
		if (pend || big) {
			gl_cmd *c = new_cmd(C_TEXIMAGE);
			c->obj = b; c->target = target; c->i1 = level; c->i2 = ifmt; c->i3 = w; c->i4 = h; c->i5 = border;
			c->e1 = fmt; c->e2 = type; c->data = dup_data(data, nb);
			if (!data || c->data) {
				if (big && !pend) tex_placeholder();
				if (big) async_push(c, nb); else rt_enqueue(c);
				return;
			}
			free(c);
		}
	}
	if (on_render_thread() || target != GL_TEXTURE_2D) { glTexImage2D_impl(target, level, ifmt, w, h, border, fmt, type, data); return; }
	note_worker("glTexImage2D");
	gl_cmd *c = new_cmd(C_TEXIMAGE);
	c->obj = w_tex2d; c->target = target; c->i1 = level; c->i2 = ifmt; c->i3 = w; c->i4 = h; c->i5 = border;
	c->e1 = fmt; c->e2 = type; c->data = dup_data(data, image_bytes(w, h, fmt, type));
	prepare_texture(c);
	enqueue(c);
}
void glCompressedTexImage2D_w(GLenum target, GLint level, GLenum ifmt, GLsizei w, GLsizei h, GLint border, GLsizei size, const void *data) {
	if (on_render_thread() && target == GL_TEXTURE_2D) {
		GLint b = bound_tex2d();
		int pend = b > 0 && b < MAX_TEX_ID && tex_pending[b];
		int big = level == 0 && data && size >= ASYNC_MIN && async_bytes + size <= ASYNC_MAX_BYTES && b > 0 && b < MAX_TEX_ID;
		if (pend || big) {
			gl_cmd *c = new_cmd(C_CTEXIMAGE);
			c->obj = b; c->target = target; c->i1 = level; c->e1 = ifmt; c->i3 = w; c->i4 = h; c->i5 = border;
			c->size = size; c->data = dup_data(data, size);
			if (!data || c->data) {
				if (big && !pend) tex_placeholder();
				if (big) async_push(c, size); else rt_enqueue(c);
				return;
			}
			free(c);
		}
	}
	if (on_render_thread() || target != GL_TEXTURE_2D) { glCompressedTexImage2D_impl(target, level, ifmt, w, h, border, size, data); return; }
	note_worker("glCompressedTexImage2D");
	gl_cmd *c = new_cmd(C_CTEXIMAGE);
	c->obj = w_tex2d; c->target = target; c->i1 = level; c->e1 = ifmt; c->i3 = w; c->i4 = h; c->i5 = border;
	c->size = size; c->data = dup_data(data, size);
	prepare_texture(c);
	enqueue(c);
}
void glTexSubImage2D_w(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, GLenum fmt, GLenum type, const void *data) {
	if (on_render_thread()) {
		GLuint b = rt_pending(target);
		if (b) {
			gl_cmd *c = new_cmd(C_TEXSUB);
			c->obj = b; c->target = target; c->i1 = level; c->i2 = x; c->i3 = y; c->i4 = w; c->i5 = h;
			c->e1 = fmt; c->e2 = type; c->data = dup_data(data, image_bytes(w, h, fmt, type));
			rt_enqueue(c); return;
		}
	}
	if (on_render_thread() || target != GL_TEXTURE_2D) { tex_sub_image(target, level, x, y, w, h, fmt, type, data); return; }
	note_worker("glTexSubImage2D");
	gl_cmd *c = new_cmd(C_TEXSUB);
	c->obj = w_tex2d; c->target = target; c->i1 = level; c->i2 = x; c->i3 = y; c->i4 = w; c->i5 = h;
	c->e1 = fmt; c->e2 = type; c->data = dup_data(data, image_bytes(w, h, fmt, type));
	enqueue(c);
}
void glTexParameteri_w(GLenum target, GLenum pname, GLint param) {
	if (on_render_thread()) {
		GLuint b = rt_pending(target);
		if (b) { gl_cmd *c = new_cmd(C_TEXPARAMI); c->obj = b; c->target = target; c->e1 = pname; c->i1 = param; rt_enqueue(c); return; }
	}
	if (on_render_thread() || target != GL_TEXTURE_2D) { glTexParameteri(target, pname, param); return; }
	note_worker("glTexParameteri");
	gl_cmd *c = new_cmd(C_TEXPARAMI); c->obj = w_tex2d; c->target = target; c->e1 = pname; c->i1 = param; enqueue(c);
}
void glTexParameterf_w(GLenum target, GLenum pname, GLfloat param) {
	if (on_render_thread()) {
		GLuint b = rt_pending(target);
		if (b) { gl_cmd *c = new_cmd(C_TEXPARAMF); c->obj = b; c->target = target; c->e1 = pname; c->f = param; rt_enqueue(c); return; }
	}
	if (on_render_thread() || target != GL_TEXTURE_2D) { glTexParameterf(target, pname, param); return; }
	note_worker("glTexParameterf");
	gl_cmd *c = new_cmd(C_TEXPARAMF); c->obj = w_tex2d; c->target = target; c->e1 = pname; c->f = param; enqueue(c);
}
void glGenerateMipmap_w(GLenum target) {
	if (on_render_thread()) {
		GLuint b = rt_pending(target);
		if (b) { gl_cmd *c = new_cmd(C_GENMIP); c->obj = b; c->target = target; rt_enqueue(c); return; }
	}
	if (on_render_thread() || target != GL_TEXTURE_2D) { generate_mipmap(target); return; }
	note_worker("glGenerateMipmap");
	gl_cmd *c = new_cmd(C_GENMIP); c->obj = w_tex2d; c->target = target; enqueue(c);
}
void glPixelStorei_w(GLenum pname, GLint param) {
	if (on_render_thread()) { glPixelStorei(pname, param); return; }
	note_worker("glPixelStorei");
	gl_cmd *c = new_cmd(C_PIXELSTORE); c->e1 = pname; c->i1 = param; enqueue(c);
}
/* debug: last buffer events */
static struct { char op; GLenum t; GLuint id; } buf_ev[16];
static unsigned buf_ev_n = 0;
static void buf_event(char op, GLenum t, GLuint id) {
	buf_ev[buf_ev_n & 15].op = op; buf_ev[buf_ev_n & 15].t = t; buf_ev[buf_ev_n & 15].id = id; buf_ev_n++;
}
static void buf_events_dump(const char *why) {
	L("--- seguimiento de buffers perdido (%s); ultimos eventos:", why);
	for (unsigned i = buf_ev_n > 16 ? buf_ev_n - 16 : 0; i < buf_ev_n; i++)
		L("    %c 0x%X %u", buf_ev[i & 15].op, buf_ev[i & 15].t, buf_ev[i & 15].id);
}
static void bind_buffer_tracked(GLenum target, GLuint buf) {
	static int bind_log = 0;
	buf_event('B', target, buf);
	if (bind_log < 15) { bind_log++; L("glBindBuffer(0x%X, %u)", target, buf); }
	if (target == GL_ARRAY_BUFFER) r_abuf = buf; else if (target == GL_ELEMENT_ARRAY_BUFFER) r_ebuf = buf;
	glBindBuffer(target, buf);
}

void glBindBuffer_w(GLenum target, GLuint buf) {
	if (on_render_thread()) { bind_buffer_tracked(target, buf); return; }
	note_worker("glBindBuffer");
	if (target == GL_ARRAY_BUFFER) w_abuf = buf; else w_ebuf = buf;
}
/* debug: trace of glBufferData/glBufferSubData calls (capture/gb.bin) */
volatile uint32_t g_trace_seq = 0;
typedef struct { uint32_t seq, tid, op, target, buf, ptr, size, off, ra, render; uint8_t head[16]; } gb_tr;
#define GB_TR_MAX 16384
static gb_tr gb_trace[GB_TR_MAX];
static volatile uint32_t gb_trace_n = 0;
static void gb_add(uint32_t op, GLenum target, GLuint buf, const void *data, GLsizeiptr size, GLintptr off, uint32_t ra) {
	uint32_t i = __atomic_fetch_add(&gb_trace_n, 1, __ATOMIC_RELAXED);
	gb_tr *r = &gb_trace[i & (GB_TR_MAX - 1)];
	r->seq = __atomic_fetch_add(&g_trace_seq, 1, __ATOMIC_RELAXED);
	r->tid = (uint32_t)sceKernelGetThreadId(); r->op = op; r->target = target; r->buf = buf;
	r->ptr = (uint32_t)data; r->size = (uint32_t)size; r->off = (uint32_t)off; r->ra = ra; r->render = on_render_thread();
	memset(r->head, 0, 16);
	if (data && size > 0) memcpy(r->head, data, size < 16 ? (size_t)size : 16);
}
void glwrap_gb_dump(const char *path, uint32_t text_base) {
	FILE *f = fopen(path, "wb");
	if (!f) return;
	uint32_t n = gb_trace_n, first = n > GB_TR_MAX ? n - GB_TR_MAX : 0;
	uint32_t hdr[3] = { 0x31544247 /* 'GBT1' */, n - first, text_base };
	fwrite(hdr, 4, 3, f);
	for (uint32_t i = first; i < n; i++) fwrite(&gb_trace[i & (GB_TR_MAX - 1)], sizeof(gb_tr), 1, f);
	fclose(f);
	L("RASTREO de glBufferData guardado: %u llamadas", n - first);
}

void glBufferData_w(GLenum target, GLsizeiptr size, const void *data, GLenum usage) {
	gb_add('B', target, on_render_thread() ? (target == GL_ARRAY_BUFFER ? r_abuf : r_ebuf) : (target == GL_ARRAY_BUFFER ? w_abuf : w_ebuf),
	       data, size, 0, (uint32_t)__builtin_return_address(0));
	if (on_render_thread()) { glBufferData_impl(target, size, data, usage); return; }
	note_worker("glBufferData");
	gl_cmd *c = new_cmd(C_BUFDATA);
	c->obj = (target == GL_ARRAY_BUFFER) ? w_abuf : w_ebuf; c->target = target; c->size = size; c->e1 = usage;
	c->data = dup_data(data, size);
	enqueue(c);
}
/* GL_OES_mapbuffer / GL_EXT_map_buffer_range, through buf_subdata so the index copies stay
 * valid */
#define MAP_FLUSH_EXPLICIT 0x0010
typedef struct { GLuint id; uint8_t *p; GLintptr off; GLsizeiptr len; int explicit_flush; } map_state;
static map_state maps[2];   /* [0] GL_ARRAY_BUFFER, [1] GL_ELEMENT_ARRAY_BUFFER */
static map_state *map_of(GLenum target) {
	return target == GL_ARRAY_BUFFER ? &maps[0] : target == GL_ELEMENT_ARRAY_BUFFER ? &maps[1] : NULL;
}
static unsigned map_calls = 0, map_bad = 0;
static void *map_range(GLenum target, GLintptr off, GLsizeiptr len, GLbitfield access) {
	map_state *m = map_of(target);
	GLuint id = target == GL_ARRAY_BUFFER ? r_abuf : r_ebuf;
	if (!m || !id || len <= 0 || !on_render_thread()) {
		if (map_bad++ < 10) L("glMapBuffer no soportado: target 0x%X id %u len %d hilo_render %d", target, id, (int)len, on_render_thread());
		return NULL;
	}
	if (m->p) free(m->p);
	m->p = malloc(len);
	if (!m->p) return NULL;
	m->id = id; m->off = off; m->len = len; m->explicit_flush = (access & MAP_FLUSH_EXPLICIT) != 0;
	if (map_calls++ == 0) L("glMapBuffer propio activo (copias de indices al dia)");
	return m->p;
}
void *glMapBufferRangeEXT_w(GLenum target, GLintptr off, GLsizeiptr len, GLbitfield access) {
	return map_range(target, off, len, access);
}
void *glMapBufferOES_w(GLenum target, GLenum access) {
	(void)access;
	GLuint id = target == GL_ARRAY_BUFFER ? r_abuf : r_ebuf;
	buf_slot *s = id ? buf_find(id, 0) : NULL;
	GLsizeiptr len = s ? (s->used > 0 ? s->used : s->cap) : 0;
	return map_range(target, 0, len, 0);
}
void glFlushMappedBufferRangeEXT_w(GLenum target, GLintptr off, GLsizeiptr len) {
	map_state *m = map_of(target);
	if (!m || !m->p || off < 0 || off + len > m->len) return;
	buf_subdata(target, m->off + off, len, m->p + off);
}
GLboolean glUnmapBufferOES_w(GLenum target) {
	map_state *m = map_of(target);
	if (!m || !m->p) return GL_FALSE;
	if (!m->explicit_flush) buf_subdata(target, m->off, m->len, m->p);
	free(m->p);
	m->p = NULL;
	return GL_TRUE;
}

void glBufferSubData_w(GLenum target, GLintptr off, GLsizeiptr size, const void *data) {
	gb_add('S', target, on_render_thread() ? (target == GL_ARRAY_BUFFER ? r_abuf : r_ebuf) : (target == GL_ARRAY_BUFFER ? w_abuf : w_ebuf),
	       data, size, off, (uint32_t)__builtin_return_address(0));
	if (on_render_thread()) { buf_subdata(target, off, size, data); return; }
	note_worker("glBufferSubData");
	gl_cmd *c = new_cmd(C_BUFSUB);
	c->obj = (target == GL_ARRAY_BUFFER) ? w_abuf : w_ebuf; c->target = target; c->i1 = off; c->size = size;
	c->data = dup_data(data, size);
	enqueue(c);
}
/* glGenTextures/glGenBuffers are not thread safe in vitaGL */
static pthread_mutex_t id_lock = PTHREAD_MUTEX_INITIALIZER;
void glGenTextures_w(GLsizei n, GLuint *ids) {
	pthread_mutex_lock(&id_lock); glGenTextures(n, ids); pthread_mutex_unlock(&id_lock);
}
void glGenBuffers_w(GLsizei n, GLuint *ids) {
	pthread_mutex_lock(&id_lock); glGenBuffers(n, ids); pthread_mutex_unlock(&id_lock);
}
static uint32_t del_ra_cur = 0;
/* Keep deleted texture names out of use for a while; vitaGL would hand them out again at
 * once. */
#define TEX_QUAR 1024
static GLuint quar[TEX_QUAR];
static unsigned quar_head = 0, quar_n = 0;
static void del_textures_locked(GLsizei n, const GLuint *ids) {
	GLint saved = 0;
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &saved);
	static const uint8_t clear_px[4] = { 0, 0, 0, 0 };
	for (GLsizei i = 0; i < n; i++) {
		GLuint id = ids[i];
		if (!id || id >= MAX_TEX_ID) continue;
		tex_st[id] |= 0x40; tex_del_ra[id] = del_ra_cur;
		dxt_mode[id] = 0; shifted[id] = 0; tex_dirty[id] = 1;
		glBindTexture(GL_TEXTURE_2D, id);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, clear_px);   /* frees the image */
		if (quar_n == TEX_QUAR) {   /* oldest one: delete for real now */
			GLuint old = quar[quar_head];
			if (tex_st[old] & 0x40) {   /* still unused: delete for real (a re-used name stays alive) */
				pthread_mutex_lock(&id_lock); glDeleteTextures(1, &old); pthread_mutex_unlock(&id_lock);
				if (old == (GLuint)saved) saved = 0;
			}
			quar_n--;
			quar_head = (quar_head + 1) % TEX_QUAR;
		}
		quar[(quar_head + quar_n) % TEX_QUAR] = id;
		quar_n++;
		static unsigned dels = 0;
		if (++dels % 200 == 0) L("texturas borradas: %u (en cuarentena %u)", dels, quar_n);
	}
	glBindTexture(GL_TEXTURE_2D, saved);
}
void glCopyTexImage2D_w(GLenum target, GLint level, GLenum ifmt, GLint x, GLint y, GLsizei w, GLsizei h, GLint border) {
	if (target == GL_TEXTURE_2D && level == 0) {
		tex_mark(bound_tex2d(), 8, w, h);
		static unsigned n = 0; if (n++ < 10) L("glCopyTexImage2D tex %d %dx%d ifmt 0x%X", (int)bound_tex2d(), (int)w, (int)h, ifmt);
	}
	glCopyTexImage2D(target, level, ifmt, x, y, w, h, border);
}
/* render targets: which texture each framebuffer draws into (0x10 = drawn into) */
#define MAX_FBO 64
static GLuint cur_fbo = 0, fbo_key[MAX_FBO], fbo_tex[MAX_FBO];
static uint8_t fbo_checked[MAX_FBO];
static int fbo_slot(GLuint fb) {   /* vitaGL framebuffer names are pointers: small map */
	if (!fb) return -1;
	for (int i = 0; i < MAX_FBO; i++) if (fbo_key[i] == fb) return i;
	for (int i = 0; i < MAX_FBO; i++) if (!fbo_key[i]) { fbo_key[i] = fb; return i; }
	return -1;
}
void glBindFramebuffer_w(GLenum target, GLuint fb) {
	if (target == GL_FRAMEBUFFER) cur_fbo = fb;
	glBindFramebuffer(target, fb);
}
void glFramebufferTexture2D_w(GLenum target, GLenum att, GLenum textarget, GLuint tex, GLint level) {
	if (tex && tex < MAX_TEX_ID) tex_st[tex] |= 4;
	int k = fbo_slot(cur_fbo);
	if (att == GL_COLOR_ATTACHMENT0 && k >= 0) { fbo_tex[k] = tex; fbo_checked[k] = 0; }
	glFramebufferTexture2D(target, att, textarget, tex, level);
}
static void fbo_note_draw(const char *what) {
	int k = fbo_slot(cur_fbo);
	if (k < 0) return;
	GLuint t = fbo_tex[k];
	if (t && t < MAX_TEX_ID) tex_st[t] |= 0x10;
	if (!fbo_checked[k]) {
		fbo_checked[k] = 1;
		GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
		L("DIAG: FBO %08X (textura %u %dx%d) primer %s, estado 0x%X%s", cur_fbo, t, t < MAX_TEX_ID ? tex_w[t] : 0,
		  t < MAX_TEX_ID ? tex_h[t] : 0, what, st, st == GL_FRAMEBUFFER_COMPLETE ? " (completo)" : " INCOMPLETO");
	}
}
void glClear_w(GLbitfield mask) {
	fbo_note_draw("glClear");
	glClear(mask);
}
/* called before each draw on the render thread */
/* debug: find live textures that share memory */
static uint32_t tex_ptr[MAX_TEX_ID], tex_bytes[MAX_TEX_ID];
static void tex_check_storage(GLint id) {
	SceGxmTexture *g = vglGetGxmTexture(GL_TEXTURE_2D);
	if (!g) return;
	uint32_t p = (uint32_t)(uintptr_t)sceGxmTextureGetData(g);
	if (!p) return;
	if (p == tex_ptr[id]) {
		static uint32_t sum[MAX_TEX_ID], sum_frame[MAX_TEX_ID];
		if (tex_bytes[id] < 256 * 1024 || (tex_st[id] & 4)) return;   /* big ones only, not render targets */
		if (tex_dirty[id] || !sum_frame[id]) {
			tex_dirty[id] = 0;
			sum[id] = (uint32_t)fast_hash_raw((void *)p, tex_bytes[id], 1); sum_frame[id] = diag_frame | 1;
			L("DIAG: textura %d %08X+%u suma %08X tras subida (primeros bytes %08X %08X)", (int)id, p, tex_bytes[id], sum[id], ((uint32_t *)p)[0], ((uint32_t *)p)[1]);
		} else if (diag_frame - sum_frame[id] > 90) {
			uint32_t now = (uint32_t)fast_hash_raw((void *)p, tex_bytes[id], 1);
			sum_frame[id] = diag_frame | 1;
			if (now != sum[id]) {
				static unsigned n = 0;
				if (n++ < 30) L("DIAG: la memoria de la textura %d (%08X+%u) CAMBIO sin ninguna subida (suma %08X -> %08X, primeros bytes %08X %08X)",
				                (int)id, p, tex_bytes[id], sum[id], now, ((uint32_t *)p)[0], ((uint32_t *)p)[1]);
				sum[id] = now;
			}
		}
		return;
	}
	uint32_t w = sceGxmTextureGetWidth(g), h = sceGxmTextureGetHeight(g), base = sceGxmTextureGetFormat(g) & 0x9f000000, sz;
	if (base == SCE_GXM_TEXTURE_BASE_FORMAT_UBC1) sz = ((w + 3) / 4) * ((h + 3) / 4) * 8;
	else if (base == SCE_GXM_TEXTURE_BASE_FORMAT_UBC2 || base == SCE_GXM_TEXTURE_BASE_FORMAT_UBC3) sz = ((w + 3) / 4) * ((h + 3) / 4) * 16;
	else if (base == SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8) sz = w * h * 4;
	else if (base == SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8) sz = w * h * 3;
	else sz = w * h * 2;
	tex_ptr[id] = p; tex_bytes[id] = sz;
	static unsigned n = 0;
	for (int j = 1; j < MAX_TEX_ID; j++) {
		if (j == id || !tex_ptr[j] || (tex_st[j] & 0x40)) continue;
		if (tex_ptr[j] < p + sz && p < tex_ptr[j] + tex_bytes[j]) {
			if (n++ < 30)
				L("DIAG: textura %d (%ux%u, %08X+%u, dxt %d red %d) COMPARTE memoria con textura %d (%dx%d, %08X+%u, dxt %d red %d, estado 0x%X)",
				  (int)id, w, h, p, sz, dxt_mode[id], shifted[id], j, tex_w[j], tex_h[j], tex_ptr[j], tex_bytes[j], dxt_mode[j], shifted[j], tex_st[j]);
			tex_ptr[j] = 0;   /* report each pair once */
		}
	}
}
/* per-draw texture checks, slow */
#define DIAG_TEXCHECK 0
static void tex_check_draw(void) {
	if (!DIAG_TEXCHECK) return;
	GLint id = 0;
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &id);
	if (id > 0 && id < MAX_TEX_ID) tex_check_storage(id);
	if (id <= 0 || id >= MAX_TEX_ID || (tex_warned[id] & 1)) return;
	uint8_t st = tex_st[id];
	if ((st & 4) && !(st & 0x18) && !(st & 1)) {
		static unsigned n = 0;
		tex_warned[id] = 1;
		if (n++ < 40) L("DIAG: dibujo con render target %d %dx%d en el que NUNCA se dibujo (estado 0x%X)", (int)id, tex_w[id], tex_h[id], st);
		return;
	}
	if ((st & 4) && !(tex_warned[id] & 2)) {
		static unsigned n = 0;
		tex_warned[id] |= 2;
		if (n++ < 40) L("DIAG: se usa render target %d %dx%d (estado 0x%X)", (int)id, tex_w[id], tex_h[id], st);
	}
	if ((st & 0x40) || !(st & (1 | 4 | 8))) {
		static unsigned n = 0;
		tex_warned[id] = 1;
		if (n++ < 60) L("DIAG: dibujo con textura %d sin imagen (si dice BORRADA: el juego usa un nombre ya borrado): estado 0x%X (%s) %dx%d borrada desde %08X", (int)id, st,
		                (st & 0x40) ? "BORRADA" : st == 0 ? "nunca subida" : "vacia sin FBO", tex_w[id], tex_h[id], (unsigned)tex_del_ra[id]);
	}
}
static void del_buffers_locked(GLsizei n, const GLuint *ids) {
	pthread_mutex_lock(&id_lock); glDeleteBuffers(n, ids); pthread_mutex_unlock(&id_lock);
}
void glDeleteTextures_w(GLsizei n, const GLuint *ids) {
	del_ra_cur = (uint32_t)__builtin_return_address(0);
	if (on_render_thread()) {
		/* uploads still queued by loader threads must land before the delete,
		 * not after it on a name that is gone */
		gl_process_queue();
		if (pending_total) {   /* a texture still being prepared is deleted after its upload, in order */
			GLuint now[64]; int k = 0;
			for (GLsizei i = 0; i < n; i++) {
				GLuint id = ids[i];
				if (id > 0 && id < MAX_TEX_ID && tex_pending[id]) {
					gl_cmd *c = new_cmd(C_DELTEX); c->obj = id; c->i1 = 1; c->data = dup_data(&id, sizeof(GLuint)); rt_enqueue(c);
				} else {
					now[k++] = id;
					if (k == 64) { del_textures_locked(k, now); k = 0; }
				}
			}
			if (k) del_textures_locked(k, now);
			return;
		}
		del_textures_locked(n, ids);
		return;
	}
	note_worker("glDeleteTextures");
	gl_cmd *c = new_cmd(C_DELTEX); c->i1 = n; c->data = dup_data(ids, n * sizeof(GLuint)); enqueue(c);
}
void glDeleteBuffers_w(GLsizei n, const GLuint *ids) {
	if (on_render_thread()) { forget_buffers(n, ids); del_buffers_locked(n, ids); return; }
	note_worker("glDeleteBuffers");
	gl_cmd *c = new_cmd(C_DELBUF); c->i1 = n; c->data = dup_data(ids, n * sizeof(GLuint)); enqueue(c);
}

/* ------------------------------------------------------------------------- */
/* Shader cache (program level). The runtime compiler (SharK) is slow, which  */
/* freezes the game the first time each effect appears. After a successful   */
/* link we save vitaGL's program binary to the memory card, keyed by a hash   */
/* of both shader sources and the attribute bindings. On later runs the       */
/* shaders of a cached program are not compiled at all: glLinkProgram loads   */
/* the binary with glProgramBinary instead.                                   */
/* ------------------------------------------------------------------------- */
#include <stdio.h>
#include <psp2/io/stat.h>

#define SHADER_CACHE_DIR DATA_PATH "/shaders"   
#define SH_SLOTS 4096
#define PR_SLOTS 2048
#define KH_SLOTS 8192
#define FNV_BASIS 0xCBF29CE484222325ULL

typedef struct { GLuint name; uint64_t hash; uint8_t pending, compiled; } sh_slot;
typedef struct { GLuint name; GLuint vs, fs; uint64_t attr; } pr_slot;
static sh_slot sh_table[SH_SLOTS];
static pr_slot pr_table[PR_SLOTS];
static uint64_t kh_table[KH_SLOTS];
static int kh_ready = 0;
static unsigned c_hits = 0, c_saved = 0, c_deferred = 0, c_compiled = 0;

static uint64_t fnv1a(uint64_t h, const void *p, size_t n) {
	const uint8_t *b = p;
	while (n--) { h ^= *b++; h *= 0x100000001B3ULL; }
	return h;
}

static sh_slot *sh_find(GLuint name, int create) {
	if (!name) return NULL;
	unsigned i = (name * 2654435761u) & (SH_SLOTS - 1);
	for (unsigned n = 0; n < SH_SLOTS; n++, i = (i + 1) & (SH_SLOTS - 1)) {
		if (sh_table[i].name == name) return &sh_table[i];
		if (sh_table[i].name == 0) {
			if (!create) return NULL;
			memset(&sh_table[i], 0, sizeof(sh_slot));
			sh_table[i].name = name;
			return &sh_table[i];
		}
	}
	return NULL;
}

static pr_slot *pr_find(GLuint name, int create) {
	if (!name) return NULL;
	unsigned i = (name * 2654435761u) & (PR_SLOTS - 1);
	for (unsigned n = 0; n < PR_SLOTS; n++, i = (i + 1) & (PR_SLOTS - 1)) {
		if (pr_table[i].name == name) return &pr_table[i];
		if (pr_table[i].name == 0) {
			if (!create) return NULL;
			memset(&pr_table[i], 0, sizeof(pr_slot));
			pr_table[i].name = name;
			pr_table[i].attr = FNV_BASIS;
			return &pr_table[i];
		}
	}
	return NULL;
}

/* Set of shader hashes that belong to a cached program (index.bin). */
static int kh_has(uint64_t h) {
	unsigned i = (unsigned)(h ^ (h >> 32)) & (KH_SLOTS - 1);
	for (unsigned n = 0; n < KH_SLOTS; n++, i = (i + 1) & (KH_SLOTS - 1)) {
		if (kh_table[i] == h) return 1;
		if (kh_table[i] == 0) return 0;
	}
	return 0;
}
static int kh_insert(uint64_t h) {
	unsigned i = (unsigned)(h ^ (h >> 32)) & (KH_SLOTS - 1);
	for (unsigned n = 0; n < KH_SLOTS; n++, i = (i + 1) & (KH_SLOTS - 1)) {
		if (kh_table[i] == h) return 0;
		if (kh_table[i] == 0) { kh_table[i] = h; return 1; }
	}
	return 0;
}
static void kh_init(void) {
	if (kh_ready) return;
	kh_ready = 1;
	sceIoMkdir(SHADER_CACHE_DIR, 0777);
	FILE *f = fopen(SHADER_CACHE_DIR "/index.bin", "rb");
	if (!f) return;
	uint64_t h; unsigned n = 0;
	while (fread(&h, 8, 1, f) == 1) if (h && kh_insert(h)) n++;
	fclose(f);
	loader_log("shaders: indice de cache con %u shaders", n);
}
static void kh_add(uint64_t h) {
	if (!h || !kh_insert(h)) return;
	FILE *f = fopen(SHADER_CACHE_DIR "/index.bin", "ab");
	if (f) { fwrite(&h, 8, 1, f); fclose(f); }
}

/* vitaGL keeps its shader table static. We read its address from the       */
/* MOVW/MOVT pair at the start of vglGetShaderBinary, so we can check that a  */
/* shader really has a compiled GXP before asking vitaGL to serialize it      */
/* (serializing one without a GXP crashes inside memcpy).                     */
static void **vgl_shaders = NULL;
static int vgl_shaders_tried = 0;
static uint32_t thumb_imm16(const uint16_t *p) {
	uint16_t a = p[0], b = p[1];
	return ((a & 0xF) << 12) | (((a >> 10) & 1) << 11) | (((b >> 12) & 7) << 8) | (b & 0xFF);
}
static void find_vgl_shaders(void) {
	vgl_shaders_tried = 1;
	const uint16_t *p = (const uint16_t *)((uintptr_t)&vglGetShaderBinary & ~1u);
	uint32_t lo = 0, hi = 0; int rd = -1, got_lo = 0, got_hi = 0;
	for (int i = 0; i < 24; i++) {
		uint16_t a = p[i];
		if ((a & 0xFBF0) == 0xF240 && !got_lo) { lo = thumb_imm16(&p[i]); rd = (p[i + 1] >> 8) & 0xF; got_lo = 1; i++; }
		else if ((a & 0xFBF0) == 0xF2C0 && got_lo && ((p[i + 1] >> 8) & 0xF) == rd) { hi = thumb_imm16(&p[i]); got_hi = 1; break; }
	}
	if (got_lo && got_hi) vgl_shaders = (void **)((hi << 16) | lo);
	loader_log("shaders: tabla interna de vitaGL en %p", (void *)vgl_shaders);
}
static int shader_has_gxp(GLuint h) {
	if (!vgl_shaders_tried) find_vgl_shaders();
	if (!vgl_shaders || h == 0 || h > 8192) return 0;
	uint8_t *s = (uint8_t *)vgl_shaders[h - 1];
	return s && *(void **)(s + 796) != NULL;
}

static void compile_now(sh_slot *s, GLuint shader) {
	if (s && s->compiled) return;   /* recompiling frees vitaGL's copy of the source */
	glCompileShader(shader);
	c_compiled++;
	if (s) { s->compiled = 1; s->pending = 0; }
}

static void shader_source_hashed(GLuint shader, GLsizei count, const GLchar *const *string, const GLint *length) {
	uint64_t h = FNV_BASIS;
	for (GLsizei i = 0; i < count; i++) {
		if (!string[i]) continue;
		size_t n = (length && length[i] >= 0) ? (size_t)length[i] : strlen(string[i]);
		h = fnv1a(h, string[i], n);
	}
	sh_slot *s = sh_find(shader, 1);
	if (s) { s->hash = h; s->pending = 0; s->compiled = 0; }
	glShaderSource(shader, count, string, length);
}


void glShaderSource_impl(GLuint shader, GLsizei count, const GLchar *const *string, const GLint *length) {
	shader_source_hashed(shader, count, string, length);
}

void glCompileShader_impl(GLuint shader) {
	kh_init();
	sh_slot *s = sh_find(shader, 0);
	if (s && s->hash && kh_has(s->hash)) {
		/* part of a cached program: compile only if the link misses the cache */
		s->pending = 1;
		c_deferred++;
		return;
	}
	compile_now(s, shader);
}

void glGetShaderiv_impl(GLuint shader, GLenum pname, GLint *params) {
	sh_slot *s = sh_find(shader, 0);
	if (s && s->pending) {
		if (pname == GL_COMPILE_STATUS) { *params = GL_TRUE; return; }
		if (pname == GL_INFO_LOG_LENGTH) { *params = 0; return; }
	}
	glGetShaderiv(shader, pname, params);
}

void glAttachShader_impl(GLuint prog, GLuint shader) {
	pr_slot *p = pr_find(prog, 1);
	if (p) {
		GLint type = 0;
		glGetShaderiv(shader, GL_SHADER_TYPE, &type);
		if (type == GL_VERTEX_SHADER) p->vs = shader; else p->fs = shader;
	}
	glAttachShader(prog, shader);
}

void glBindAttribLocation_impl(GLuint prog, GLuint index, const GLchar *name) {
	pr_slot *p = pr_find(prog, 1);
	if (p && name) {
		p->attr = fnv1a(p->attr, &index, sizeof(index));
		p->attr = fnv1a(p->attr, name, strlen(name) + 1);
	}
	glBindAttribLocation(prog, index, name);
}

void glDeleteProgram_impl(GLuint prog) {
	pr_slot *p = pr_find(prog, 0);
	if (p) { p->vs = p->fs = 0; p->attr = FNV_BASIS; }   /* keep slot: names get reused */
	glDeleteProgram(prog);
}

void glLinkProgram_impl(GLuint prog) {
	kh_init();
	pr_slot *p = pr_find(prog, 0);
	sh_slot *vs = p ? sh_find(p->vs, 0) : NULL;
	sh_slot *fs = p ? sh_find(p->fs, 0) : NULL;
	uint64_t key = 0;
	char path[128];
	if (vs && fs && vs->hash && fs->hash) {
		key = fnv1a(FNV_BASIS, &vs->hash, 8);
		key = fnv1a(key, &fs->hash, 8);
		key = fnv1a(key, &p->attr, 8);
		snprintf(path, sizeof(path), SHADER_CACHE_DIR "/%016llX.bin", (unsigned long long)key);
		FILE *f = fopen(path, "rb");
		if (f) {
			fseek(f, 0, SEEK_END);
			long len = ftell(f);
			fseek(f, 0, SEEK_SET);
			uint8_t *buf = len > 8 ? malloc(len) : NULL;
			int ok_read = buf && fread(buf, 1, len, f) == (size_t)len;
			fclose(f);
			if (ok_read) {
				glProgramBinary(prog, 0, buf, (GLsizei)len);
				free(buf);
				GLint ok = 0;
				glGetProgramiv(prog, GL_LINK_STATUS, &ok);
				if (ok) {
					c_hits++;
					if (c_hits <= 3 || c_hits % 25 == 0)
						loader_log("shaders: %u programas desde cache (%u guardados, %u compilados, %u diferidos)",
							c_hits, c_saved, c_compiled, c_deferred);
					return;
				}
				loader_log("shaders: binario %s rechazado, enlazando normal", path);
			} else {
				free(buf);
			}
		}
	}
	/* cache miss: compile whatever was deferred, then link normally */
	if (vs && vs->pending) compile_now(vs, p->vs);
	if (fs && fs->pending) compile_now(fs, p->fs);
	glLinkProgram(prog);
	if (!key) return;
	GLint ok = 0;
	glGetProgramiv(prog, GL_LINK_STATUS, &ok);
	if (!ok || !shader_has_gxp(p->vs) || !shader_has_gxp(p->fs)) return;
	GLint blen = 0;
	glGetProgramiv(prog, GL_PROGRAM_BINARY_LENGTH, &blen);
	if (blen <= 0 || blen > 4 * 1024 * 1024) return;
	uint8_t *buf = malloc(blen + 65536);   /* vitaGL ignores bufSize: leave room */
	if (!buf) return;
	GLsizei out = 0; GLenum fmt = 0;
	glGetProgramBinary(prog, blen + 65536, &out, &fmt, buf);
	if (out <= 0 || out > blen + 65536) out = blen;
	FILE *f = fopen(path, "wb");
	if (f) {
		int good = fwrite(buf, 1, out, f) == (size_t)out;
		fclose(f);
		if (good) {
			kh_add(vs->hash);
			kh_add(fs->hash);
			c_saved++;
			if (c_saved <= 3 || c_saved % 25 == 0)
				loader_log("shaders: %u programas guardados en cache (%u KB el ultimo)", c_saved, (unsigned)(out / 1024));
		}
	}
	free(buf);
}

typedef struct { GLuint vbo; uintptr_t off; int stride, bytes; uint8_t on; GLint size; GLenum type; GLboolean norm; GLsizei rawstride; } attr_state;
#define MAX_ATTR 16   /* vitaGL / SceGxm allow 16 vertex attributes */
static attr_state attrs[MAX_ATTR];
static int type_bytes(GLenum t) { return (t == GL_FLOAT || t == GL_FIXED) ? 4 : (t == GL_SHORT || t == GL_UNSIGNED_SHORT || t == GL_HALF_FLOAT_OES) ? 2 : 1; }
void glEnableVertexAttribArray_impl(GLuint i) { if (i < MAX_ATTR) attrs[i].on = 1; glEnableVertexAttribArray(i); }
void glDisableVertexAttribArray_impl(GLuint i) { if (i < MAX_ATTR) attrs[i].on = 0; glDisableVertexAttribArray(i); }
void glVertexAttribPointer_impl(GLuint idx, GLint size, GLenum type, GLboolean norm, GLsizei stride, const void *ptr) {
	/* debug: vertex formats in use */
	{
		static uint32_t seen[40]; static int nseen = 0;
		uint32_t k = (idx << 24) ^ ((uint32_t)size << 20) ^ ((type & 0xFFFF) << 4) ^ (norm ? 1 : 0) ^ ((uint32_t)(r_abuf ? 0 : 2));
		int f = 0;
		for (int i = 0; i < nseen; i++) if (seen[i] == k) { f = 1; break; }
		if (!f && nseen < 40) {
			seen[nseen++] = k;
			L("formato de vertice: attr %u size %d type 0x%X norm %d stride %d %s off %u",
			  idx, size, type, norm, stride, r_abuf ? "VBO" : "CLIENTE", (unsigned)(uintptr_t)ptr);
		}
	}
	if (!r_abuf && (uintptr_t)ptr < 0x1000000) {
		static int lost = 0;
		if (lost++ < 4) {
			char why[96];
			snprintf(why, sizeof(why), "attr %u off %u sin VBO", idx, (unsigned)(uintptr_t)ptr);
			buf_events_dump(why);
		}
	}
	if (idx < MAX_ATTR) {
		int eb = size * type_bytes(type);
		attrs[idx].vbo = r_abuf; attrs[idx].off = (uintptr_t)ptr;
		attrs[idx].stride = stride ? stride : eb; attrs[idx].bytes = eb;
		attrs[idx].size = size; attrs[idx].type = type; attrs[idx].norm = norm; attrs[idx].rawstride = stride;
	}
	glVertexAttribPointer(idx, size, type, norm, stride, ptr);
}
typedef struct { GLuint name; uint8_t *p; GLsizeiptr size; uint32_t ver; } ib_slot;
static ib_slot *ib_find(GLuint name, int create);
static int rebase_attrs(void);
static void restore_attrs(void);
static int draw_rebased(GLenum mode, GLsizei count, GLenum type, const void *src, GLint first, int bv, uintptr_t src_off);
static unsigned big_off_failed = 0;
/* Debug modes (SELECT+TRIANGLE): 0 normal, 1 no 64 KB fix, 2 skip big-offset meshes, 3
 * skip 32-bit index draws */
int glwrap_dbg_mode = 0;

/* debug: saves every draw of one frame to DATA_PATH/capture/frame.bin */
typedef struct { uint16_t stream, offset; uint8_t fmt, comps; uint16_t reg; } cap_gxm_attr;
typedef struct {                       /* mirror of vitaGL's vao (no layout cache) */
	uint32_t index_array_unit;
	uint8_t attrib_size[16];
	uint32_t attrib_offsets[16];
	uint32_t attrib_vbo[16];
	uint32_t attrib_state;
	uint32_t attrib_divisor;
	float *attrib_value[16];
	cap_gxm_attr attrib_config[16];
	struct { uint16_t stride, index_source; } stream_config[16];
} cap_vao;
extern cap_vao *cur_vao;
static uint32_t vgl_bound_ebo(void) { return cur_vao ? cur_vao->index_array_unit : 0; }
static FILE *cap_f = NULL;
static int cap_state = 0;             /* 0 idle, 1 armed (next frame), 2 capturing */
static unsigned cap_draws = 0;
static size_t cap_bytes = 0;
#define CAP_MAX_DRAWS 1500
#define CAP_MAX_BLOB (512 * 1024)
#define CAP_MAX_TOTAL (48u * 1024 * 1024)
void glwrap_capture_arm(void) { if (!cap_state) cap_state = 1; }
int glwrap_capture_done(void) { return cap_state == 3; }
static void cap_dump_textures(void);
void glwrap_capture_frame_boundary(void) {
	bh_frame++;
	if (cap_state == 2) {
		if (cap_f) { fclose(cap_f); cap_f = NULL; }
		cap_dump_textures();
		L("CAPTURA terminada: %u dibujos, %u KB en %s", cap_draws, (unsigned)(cap_bytes / 1024), DATA_PATH "/capture/frame.bin");
		cap_state = 3;                  /* done: only one capture per run */
	} else if (cap_state == 1) {
		sceIoMkdir(DATA_PATH "/capture", 0777);
		cap_f = fopen(DATA_PATH "/capture/frame.bin", "wb");
		cap_draws = 0; cap_bytes = 0;
		cap_state = cap_f ? 2 : 3;
		if (cap_f) L("CAPTURA empezada");
	}
}
static void cap_w(const void *p, size_t n) { if (cap_f && n) { fwrite(p, 1, n, cap_f); cap_bytes += n; } }
static void cap_blob(uint32_t kind, uint32_t id, uint32_t start, uint32_t total_size, const void *data, uint32_t len) {
	if (len > CAP_MAX_BLOB) len = CAP_MAX_BLOB;
	if (cap_bytes + len > CAP_MAX_TOTAL) len = 0;
	uint32_t h[5] = { kind, id, start, total_size, data ? len : 0 };
	cap_w(h, sizeof(h));
	if (data && len) cap_w(data, len);
}
static GLuint cap_tex[96]; static int cap_ntex = 0;
/* level 0 of every texture the captured frame used, as stored by vitaGL */
static void cap_dump_textures(void) {
	FILE *f = fopen(DATA_PATH "/capture/tex.bin", "wb");
	if (!f) return;
	GLint saved = 0;
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &saved);
	unsigned n = 0;
	for (int i = 0; i < cap_ntex; i++) {
		GLuint id = cap_tex[i];
		glBindTexture(GL_TEXTURE_2D, id);
		SceGxmTexture *g = vglGetGxmTexture(GL_TEXTURE_2D);
		if (!g) continue;
		uint8_t *d = sceGxmTextureGetData(g);
		uint32_t w = sceGxmTextureGetWidth(g), h = sceGxmTextureGetHeight(g);
		uint32_t fmt = sceGxmTextureGetFormat(g), type = sceGxmTextureGetType(g);
		uint32_t base = fmt & 0x9f000000, sz;
		uint32_t aw = (w + 7) & ~7;
		if (base == SCE_GXM_TEXTURE_BASE_FORMAT_UBC1) sz = ((w + 3) / 4) * ((h + 3) / 4) * 8;
		else if (base == SCE_GXM_TEXTURE_BASE_FORMAT_UBC2 || base == SCE_GXM_TEXTURE_BASE_FORMAT_UBC3) sz = ((w + 3) / 4) * ((h + 3) / 4) * 16;
		else if (base == SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8) sz = aw * h * 4;
		else if (base == SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8) sz = aw * h * 3;
		else sz = aw * h * 2;
		if (!d || sz > 8 * 1024 * 1024) sz = 0;
		uint32_t hdr[12] = { 0x31584554 /* 'TEX1' */, id, w, h, fmt, type, sz, tex_st[id < MAX_TEX_ID ? id : 0],
		                     dxt_mode[id < MAX_TEX_ID ? id : 0], shifted[id < MAX_TEX_ID ? id : 0], (uint32_t)(uintptr_t)d,
		                     type == SCE_GXM_TEXTURE_LINEAR_STRIDED ? sceGxmTextureGetStride(g) : 0 };
		fwrite(hdr, 4, 12, f);
		if (sz) fwrite(d, 1, sz, f);
		n++;
	}
	glBindTexture(GL_TEXTURE_2D, saved);
	fclose(f);
	L("CAPTURA: %u texturas volcadas en capture/tex.bin", n);
}
static void cap_draw(int arrays, GLenum mode, GLsizei count, GLenum type, const void *ind, GLint first) {
	if (cap_state != 2 || !cap_f || cap_draws >= CAP_MAX_DRAWS) return;
	uint32_t hdr[12] = { 0x57415244 /* 'DRAW' */, cap_draws++, (uint32_t)arrays, mode, (uint32_t)count, type,
	                     (uint32_t)(uintptr_t)ind, (uint32_t)first, r_ebuf, cur_vao ? cur_vao->index_array_unit : 0,
	                     cur_vao ? cur_vao->attrib_state : 0, r_abuf };
	cap_w(hdr, sizeof(hdr));
	/* vitaGL's view of the 16 attributes */
	for (int i = 0; i < 16; i++) {
		uint32_t a[6] = { 0, 0, 0, 0, 0, 0 };
		if (cur_vao) {
			a[0] = cur_vao->attrib_offsets[i]; a[1] = cur_vao->attrib_vbo[i]; a[2] = cur_vao->attrib_size[i];
			a[3] = cur_vao->stream_config[i].stride; a[4] = cur_vao->attrib_config[i].fmt; a[5] = cur_vao->attrib_config[i].comps;
		}
		cap_w(a, sizeof(a));
	}
	/* our tracking */
	for (int i = 0; i < 16; i++) {
		uint32_t a[8] = { attrs[i].vbo, (uint32_t)attrs[i].off, (uint32_t)attrs[i].stride, (uint32_t)attrs[i].size,
		                  attrs[i].type, attrs[i].norm, attrs[i].on, (uint32_t)attrs[i].rawstride };
		cap_w(a, sizeof(a));
	}
	{
		GLint t = 0;
		glGetIntegerv(GL_TEXTURE_BINDING_2D, &t);
		int ok = t > 0 && t < MAX_TEX_ID;
		uint32_t ti[6] = { (uint32_t)t, ok ? tex_w[t] : 0, ok ? tex_h[t] : 0, ok ? tex_st[t] : 0, ok ? dxt_mode[t] : 0, ok ? shifted[t] : 0 };
		cap_blob(6, (uint32_t)t, 0, 0, ti, sizeof(ti));
		int seen = 0;
		for (int i = 0; i < cap_ntex; i++) if (cap_tex[i] == (GLuint)t) seen = 1;
		if (!seen && t > 0 && cap_ntex < 96) cap_tex[cap_ntex++] = t;
	}
	/* index bytes: as the GPU sees them, and our CPU copy */
	uint32_t isz = type == GL_UNSIGNED_INT ? 4 : type == GL_UNSIGNED_SHORT ? 2 : 1;
	uint32_t ibytes = arrays ? 0 : (uint32_t)count * isz;
	uint32_t minv = arrays ? (uint32_t)first : 0xFFFFFFFF, maxv = arrays ? (uint32_t)(first + count - 1) : 0;
	const uint8_t *gpu_idx = NULL;
	uint32_t gpu_ebo = cur_vao ? cur_vao->index_array_unit : 0;
	if (!arrays) {
		if (gpu_ebo) {
			uint8_t *base = *(uint8_t **)gpu_ebo; int32_t sz = ((int32_t *)gpu_ebo)[1];
			if (base && (uint32_t)(uintptr_t)ind + ibytes <= (uint32_t)sz) gpu_idx = base + (uintptr_t)ind;
			cap_blob(1, gpu_ebo, (uint32_t)(uintptr_t)ind, (uint32_t)sz, gpu_idx, ibytes);
		} else {
			gpu_idx = (const uint8_t *)ind;
			cap_blob(1, 0, 0, 0, gpu_idx, ibytes);
		}
		ib_slot *b = r_ebuf ? ib_find(r_ebuf, 0) : NULL;
		const uint8_t *cp = (b && b->p && (uintptr_t)ind + ibytes <= (uintptr_t)b->size) ? b->p + (uintptr_t)ind : NULL;
		cap_blob(2, r_ebuf, (uint32_t)(uintptr_t)ind, b ? (uint32_t)b->size : 0, cp, ibytes);
		if (gpu_idx) {
			for (GLsizei i = 0; i < count; i++) {
				uint32_t v = isz == 2 ? ((const uint16_t *)gpu_idx)[i] : isz == 4 ? ((const uint32_t *)gpu_idx)[i] : gpu_idx[i];
				if (v < minv) minv = v;
				if (v > maxv) maxv = v;
			}
		}
	}
	/* vertex bytes for each enabled attribute's VBO, covering the indexed range */
	if (cur_vao && minv <= maxv) {
		for (int i = 0; i < 16; i++) {
			if (!(cur_vao->attrib_state & (1u << i)) || !cur_vao->attrib_vbo[i]) continue;
			uint32_t vb = cur_vao->attrib_vbo[i], stride = cur_vao->stream_config[i].stride;
			uint8_t *base = *(uint8_t **)vb; int32_t sz = ((int32_t *)vb)[1];
			uint32_t start = cur_vao->attrib_offsets[i] + minv * stride;
			uint32_t len = (maxv - minv + 1) * (stride ? stride : 16);
			const uint8_t *data = NULL;
			if (base && start < (uint32_t)sz) { if (start + len > (uint32_t)sz) len = (uint32_t)sz - start; data = base + start; }
			cap_blob(3 + i * 0x100, vb, start, (uint32_t)sz, data, len);
		}
	}
	/* write history of the index buffer and of every vertex buffer used */
	{
		uint32_t ids[17]; int nid = 0;
		if (cur_vao && cur_vao->index_array_unit) ids[nid++] = cur_vao->index_array_unit;
		for (int i = 0; cur_vao && i < 16; i++)
			if ((cur_vao->attrib_state & (1u << i)) && cur_vao->attrib_vbo[i]) {
				int dup = 0;
				for (int k = 0; k < nid; k++) if (ids[k] == cur_vao->attrib_vbo[i]) dup = 1;
				if (!dup) ids[nid++] = cur_vao->attrib_vbo[i];
			}
		for (int k = 0; k < nid; k++) {
			const bh_slot *h = buf_hist_get(ids[k]);
			cap_blob(5, ids[k], h ? h->n : 0, sizeof(bh_slot), h, h ? sizeof(bh_slot) : 0);
		}
	}
	uint32_t end = 0x444E4521;   /* '!END' */
	cap_w(&end, 4);
}
static unsigned rb_wide_draws = 0, rb_narrow_draws = 0;
static int big_offset_draw(void) {
	for (int i = 0; i < MAX_ATTR; i++)
		if (attrs[i].on && attrs[i].vbo && attrs[i].off > 0xFFFF) return 1;
	return 0;
}
/* returns 1 when the draw must be skipped; sets *raw when it must not be rebased */
static int dbg_filter(int *raw) {
	*raw = 0;
	if (!glwrap_dbg_mode) return 0;
	int big = big_offset_draw();
	if (glwrap_dbg_mode == 1) { *raw = 1; return 0; }
	if (glwrap_dbg_mode == 2) return big;
	return 0;   /* mode 3 is decided in draw_rebased */
}
/* GLES3 treats index 0xFFFF as primitive restart, SceGxm does not: split those lists here. */
#define RS_SLOTS 4096
typedef struct { GLuint ebo, buf; uintptr_t off; GLsizei count, outn; GLenum mode; uint32_t hash; } rs_slot;
static rs_slot rs_table[RS_SLOTS];
static uint16_t *rs_tmp = NULL;
static size_t rs_cap = 0;
static unsigned rs_draws = 0, rs_built = 0;
static uint32_t idx_hash(const void *src, size_t bytes);
static int draw_restart(GLenum mode, GLsizei count, const uint16_t *src, uintptr_t src_off) {
	if (mode != GL_TRIANGLE_STRIP && mode != GL_TRIANGLES) return 0;
	int markers = 0;
	for (GLsizei i = 0; i < count; i++) if (src[i] == 0xFFFF) { markers++; break; }
	if (!markers) return 0;
	uint32_t h = idx_hash(src, (size_t)count * 2);
	uint32_t k = (r_ebuf * 2654435761u) ^ ((uint32_t)src_off * 40503u) ^ ((uint32_t)count * 97u) ^ mode;
	rs_slot *e = &rs_table[(k ^ (k >> 13)) & (RS_SLOTS - 1)];
	if (!(e->buf && e->ebo == r_ebuf && e->off == src_off && e->count == count && e->mode == mode && e->hash == h)) {
		size_t need = (size_t)count * 3 + 3;
		if (need > rs_cap) { free(rs_tmp); rs_tmp = malloc(need * 2); rs_cap = rs_tmp ? need : 0; }
		if (!rs_tmp) return 0;
		GLsizei n = 0, nm = 0;
		if (mode == GL_TRIANGLES) {
			for (GLsizei i = 0; i + 2 < count; i += 3) {
				if (src[i] == 0xFFFF || src[i + 1] == 0xFFFF || src[i + 2] == 0xFFFF) { nm++; continue; }
				rs_tmp[n++] = src[i]; rs_tmp[n++] = src[i + 1]; rs_tmp[n++] = src[i + 2];
			}
		} else {
			GLsizei start = 0;
			for (GLsizei i = 0; i <= count; i++) {
				if (i == count || src[i] == 0xFFFF) {
					for (GLsizei j = start + 2; j < i; j++) {
						uint16_t a = src[j - 2], b = src[j - 1], c = src[j];
						if (a == b || b == c || a == c) continue;   /* degenerate */
						if (((j - start) & 1) == 0) { rs_tmp[n++] = a; rs_tmp[n++] = b; }
						else { rs_tmp[n++] = b; rs_tmp[n++] = a; }
						rs_tmp[n++] = c;
					}
					start = i + 1;
					if (i < count) nm++;
				}
			}
		}
		if (e->buf) { del_buffers_locked(1, &e->buf); e->buf = 0; }
		if (n == 0) { e->outn = 0; e->ebo = r_ebuf; e->off = src_off; e->count = count; e->mode = mode; e->hash = h; return 1; }
		glGenBuffers_w(1, &e->buf);
		if (!e->buf) return 0;
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, e->buf);
		glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)n * 2, rs_tmp, GL_STATIC_DRAW);
		e->ebo = r_ebuf; e->off = src_off; e->count = count; e->mode = mode; e->hash = h; e->outn = n;
		if (rs_built++ < 8 || rs_built % 1000 == 0)
			L("indices 0xFFFF (reinicio de tira): modo %s, %d indices, %d marcas -> %d triangulos (%u mallas)",
			  mode == GL_TRIANGLE_STRIP ? "STRIP" : "TRIANGLES", count, nm, n / 3, rs_built);
	} else if (e->outn) {
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, e->buf);
	}
	if (e->outn) {
		glDrawElements(GL_TRIANGLES, e->outn, GL_UNSIGNED_SHORT, (const void *)0);
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, r_ebuf);
	}
	rs_draws++;
	return 1;
}

void glDrawElements_impl(GLenum mode, GLsizei count, GLenum type, const void *ind) {
	int raw;
	fbo_note_draw("glDrawElements");
	tex_check_draw();
	cap_draw(0, mode, count, type, ind, 0);
	if (dbg_filter(&raw)) return;
	if (raw) { glDrawElements(mode, count, type, ind); return; }
	if (type == GL_UNSIGNED_SHORT && count > 0) {
		const uint16_t *src = NULL;
		if (r_ebuf) {
			ib_slot *b = ib_find(r_ebuf, 0);
			if (b && b->p && (uintptr_t)ind + (uintptr_t)count * 2 <= (uintptr_t)b->size) src = (const uint16_t *)(b->p + (uintptr_t)ind);
		} else src = (const uint16_t *)ind;
		(void)src;   /* 0xFFFF conversion disabled: it caused GPU crashes and did not fix the scenery */
	}
	int bv = rebase_attrs();
	if (bv > 0) {
		/* offset over 64 KB: move it into the indices and draw from a CPU copy */
		const uint8_t *src = NULL;
		if (r_ebuf) { ib_slot *b = ib_find(r_ebuf, 0); if (b && b->p && (uintptr_t)ind + (uintptr_t)count * (type == GL_UNSIGNED_INT ? 4 : type == GL_UNSIGNED_SHORT ? 2 : 1) <= (uintptr_t)b->size) src = b->p + (uintptr_t)ind; }
		else src = ind;
		if (src && draw_rebased(mode, count, type, src, 0, bv, (uintptr_t)ind)) { restore_attrs(); return; }
		restore_attrs();
		if (big_off_failed++ % 2000 == 0) {
			ib_slot *b = r_ebuf ? ib_find(r_ebuf, 0) : NULL;
			L("offset >64KB SIN corregir: %u veces (ebo %u copia %s tam %d, ind %u count %d)", big_off_failed, r_ebuf,
			  b ? (b->p ? "si" : "vacia") : "no", b ? (int)b->size : -1, (unsigned)(uintptr_t)ind, count);
		}
	}
	glDrawElements(mode, count, type, ind);
}
void glDrawArrays_impl(GLenum mode, GLint first, GLsizei count) {
	int raw;
	fbo_note_draw("glDrawArrays");
	tex_check_draw();
	cap_draw(1, mode, count, 0, NULL, first);
	if (dbg_filter(&raw)) return;
	if (raw) { glDrawArrays(mode, first, count); return; }
	int bv = rebase_attrs();
	if (bv > 0) {
		if (draw_rebased(mode, count, 0, NULL, first, bv, 0)) { restore_attrs(); return; }
		restore_attrs();
		big_off_failed++;
	}
	glDrawArrays(mode, first, count);
}

/* ---- CPU copies of index buffers (needed by the 64 KB offset fix) ------ */
#define IB_SLOTS 16384
static ib_slot ib_table[IB_SLOTS];
static long long ib_bytes = 0;
static ib_slot *ib_find(GLuint name, int create) {
	unsigned h = buf_hash(name) & (IB_SLOTS - 1);
	for (unsigned n = 0; n < IB_SLOTS; n++, h = (h + 1) & (IB_SLOTS - 1)) {
		if (ib_table[h].name == name) return &ib_table[h];
		if (!ib_table[h].name) { if (!create) return NULL; ib_table[h].name = name; return &ib_table[h]; }
	}
	return NULL;
}
static void ib_store(GLenum target, GLuint id, GLintptr off, GLsizeiptr size, const void *data, int realloc_all) {
	if (target != GL_ELEMENT_ARRAY_BUFFER || !id) return;
	ib_slot *b = ib_find(id, 1);
	if (!b) return;
	if (realloc_all && b->size < size) {
		ib_bytes -= b->size;
		free(b->p); b->p = malloc(size); b->size = b->p ? size : 0;
		ib_bytes += b->size;
	}
	if (b->p && data && off >= 0 && off + size <= b->size) memcpy(b->p + off, data, size);
	b->ver++;
}
static void buf_subdata(GLenum target, GLintptr off, GLsizeiptr size, const void *data) {
	buf_hist('S', target, target == GL_ARRAY_BUFFER ? r_abuf : r_ebuf, (uint32_t)off, (uint32_t)size, data);
	ib_store(target, target == GL_ARRAY_BUFFER ? r_abuf : r_ebuf, off, size, data, 0);
	glBufferSubData(target, off, size, data);
}
/* ---- 64 KB vertex offset workaround ------------------------------------ */
/* SceGxmVertexAttribute.offset is 16 bits, so meshes past 64 KB in a VBO are read from the
 * wrong place. VitaKotor patches the same thing in vitaGL. */
static unsigned big_off_draws = 0, big_off_mixed = 0;
static GLuint rb_vbo = 0;
static int rebase_attrs(void) {
	return 0;   /* lib/vitagl_patched already handles offsets over 64 KB */
	uintptr_t maxoff = 0, minoff = (uintptr_t)-1;
	int stride = -1, mixed = 0;
	GLuint vbo = 0;
	for (int i = 0; i < MAX_ATTR; i++) {
		if (!attrs[i].on || !attrs[i].vbo) continue;
		if (stride < 0) { stride = attrs[i].stride; vbo = attrs[i].vbo; }
		else if (attrs[i].stride != stride || attrs[i].vbo != vbo) mixed = 1;
		if (attrs[i].off > maxoff) maxoff = attrs[i].off;
		if (attrs[i].off < minoff) minoff = attrs[i].off;
	}
	if (stride <= 0 || maxoff <= 0xFFFF) return 0;
	/* Smallest vertex shift that brings every offset under 64 KB (32-bit indices do not draw
	 * well) */
	int bv = (int)((maxoff - 0xFFFF + (uintptr_t)stride - 1) / stride);
	if (!mixed && (uintptr_t)bv * stride > minoff) bv = (int)(minoff / stride);
	if (mixed || bv <= 0 || maxoff - (uintptr_t)bv * stride > 0xFFFF) {
		if (big_off_mixed++ < 10) L("offset >64KB sin arreglo posible: max %u min %u stride %d mixto %d", (unsigned)maxoff, (unsigned)minoff, stride, mixed);
		return 0;
	}
	rb_vbo = vbo;
	glBindBuffer(GL_ARRAY_BUFFER, vbo);
	for (int i = 0; i < MAX_ATTR; i++)
		if (attrs[i].on && attrs[i].vbo)
			glVertexAttribPointer(i, attrs[i].size, attrs[i].type, attrs[i].norm, attrs[i].rawstride,
			                      (const void *)(attrs[i].off - (uintptr_t)bv * stride));
	glBindBuffer(GL_ARRAY_BUFFER, r_abuf);
	if (big_off_draws++ % 5000 == 0) L("offsets >64KB corregidos: %u dibujados (ultimo base %d vertices, offset %u)", big_off_draws, bv, (unsigned)maxoff);
	return bv;
}
static void restore_attrs(void) {
	glBindBuffer(GL_ARRAY_BUFFER, rb_vbo);
	for (int i = 0; i < MAX_ATTR; i++)
		if (attrs[i].on && attrs[i].vbo)
			glVertexAttribPointer(i, attrs[i].size, attrs[i].type, attrs[i].norm, attrs[i].rawstride, (const void *)attrs[i].off);
	glBindBuffer(GL_ARRAY_BUFFER, r_abuf);
}
/* Rebased index lists, cached per mesh in their own element buffers */
#define RB_SLOTS 8192
typedef struct { GLuint ebo, src; uint32_t ver; uintptr_t off; GLsizei count; GLenum type; int bv; GLint first; GLuint buf; GLenum otype; } rb_slot;
/* hash of the mesh's own indices, the shared buffer changes every frame */
static uint32_t idx_hash(const void *src, size_t bytes) {
	const uint32_t *w = (const uint32_t *)src;
	uint32_t h = 2166136261u ^ (uint32_t)bytes;
	size_t n = bytes / 4;
	for (size_t i = 0; i < n; i++) { h ^= w[i]; h *= 16777619u; }
	for (size_t i = n * 4; i < bytes; i++) { h ^= ((const uint8_t *)src)[i]; h *= 16777619u; }
	return h;
}
static rb_slot rb_table[RB_SLOTS];
static void *rb_tmp = NULL;
static size_t rb_tmp_cap = 0;
static unsigned rb_built = 0;
static int draw_rebased(GLenum mode, GLsizei count, GLenum type, const void *src, GLint first, int bv, uintptr_t src_off) {
	if (count <= 0) return 1;
	GLuint ebo = src ? r_ebuf : 0;
	uint32_t ver = src ? idx_hash(src, (size_t)count * (type == GL_UNSIGNED_INT ? 4 : type == GL_UNSIGNED_SHORT ? 2 : 1)) : 0;
	uint32_t h = (ebo * 2654435761u) ^ ((uint32_t)src_off * 40503u) ^ ((uint32_t)count * 97u) ^ ((uint32_t)bv * 7919u) ^ (uint32_t)first ^ (uint32_t)type;
	rb_slot *e = &rb_table[(h ^ (h >> 13)) & (RB_SLOTS - 1)];
	int hit = e->buf && e->src == ebo && e->ver == ver && e->off == src_off && e->count == count && e->type == type && e->bv == bv && e->first == first;
	if (!hit) {
		uint32_t maxv = 0;
		for (GLsizei i = 0; i < count; i++) {
			uint32_t v = !src ? (uint32_t)(first + i) : type == GL_UNSIGNED_SHORT ? ((const uint16_t *)src)[i] :
			             type == GL_UNSIGNED_INT ? ((const uint32_t *)src)[i] : ((const uint8_t *)src)[i];
			if (v > maxv) maxv = v;
		}
		int wide = maxv + (uint32_t)bv > 0xFFFF;
		if (wide) {
			/* 32-bit indices do not draw well in vitaGL, leave the mesh as it is */
			static unsigned wide_skip = 0;
			if (wide_skip++ % 2000 == 0) L("malla necesita indices de 32 bits (max %u + base %d): se dibuja sin rebase (%u)", maxv, bv, wide_skip);
			return 0;
		}
		size_t need = (size_t)count * (wide ? 4 : 2);
		if (need > rb_tmp_cap) { free(rb_tmp); rb_tmp = malloc(need); rb_tmp_cap = rb_tmp ? need : 0; }
		if (!rb_tmp) return 0;
		for (GLsizei i = 0; i < count; i++) {
			uint32_t v = !src ? (uint32_t)(first + i) : type == GL_UNSIGNED_SHORT ? ((const uint16_t *)src)[i] :
			             type == GL_UNSIGNED_INT ? ((const uint32_t *)src)[i] : ((const uint8_t *)src)[i];
			v += (uint32_t)bv;
			if (wide) ((uint32_t *)rb_tmp)[i] = v; else ((uint16_t *)rb_tmp)[i] = (uint16_t)v;
		}
		/* always a new buffer, the GPU may still be reading the old one */
		if (e->buf) { del_buffers_locked(1, &e->buf); e->buf = 0; }
		glGenBuffers_w(1, &e->buf);
		if (!e->buf) return 0;
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, e->buf);
		glBufferData(GL_ELEMENT_ARRAY_BUFFER, need, rb_tmp, GL_STATIC_DRAW);
		e->src = ebo; e->ver = ver; e->off = src_off; e->count = count; e->type = type; e->bv = bv; e->first = first;
		e->otype = wide ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT;
		if (rb_built++ % 500 == 0) L("indices rebasados en cache: %u construidos", rb_built);
	} else {
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, e->buf);
	}
	if (e->otype == GL_UNSIGNED_INT) rb_wide_draws++; else rb_narrow_draws++;
	if (((rb_wide_draws + rb_narrow_draws) % 20000) == 1)
		L("dibujos rebasados: %u con indices de 16 bits, %u con indices de 32 bits", rb_narrow_draws, rb_wide_draws);
	if (glwrap_dbg_mode == 3 && e->otype == GL_UNSIGNED_INT) {
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, r_ebuf);
		return 1;   /* diagnostics: skip draws that need 32-bit indices */
	}
	glDrawElements(mode, count, e->otype, (const void *)0);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, r_ebuf);
	return 1;
}


/* drop the CPU copy of the indices too */
static void ib_forget(GLuint id) {
	ib_slot *b = ib_find(id, 0);
	if (!b) return;
	ib_bytes -= b->size;
	free(b->p); b->p = NULL; b->size = 0; b->ver++;
}
long long glwrap_ib_bytes(void) { return ib_bytes; }

/* Restores the game's buffers and vertex attributes after drawing the cursor */
void glwrap_restore_state(void) {
	for (int i = 0; i < MAX_ATTR; i++) {
		if (attrs[i].vbo) {
			glBindBuffer(GL_ARRAY_BUFFER, attrs[i].vbo);
			glVertexAttribPointer(i, attrs[i].size, attrs[i].type, attrs[i].norm, attrs[i].rawstride, (const void *)attrs[i].off);
		}
		if (attrs[i].on) glEnableVertexAttribArray(i); else glDisableVertexAttribArray(i);
	}
	glBindBuffer(GL_ARRAY_BUFFER, r_abuf);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, r_ebuf);
}

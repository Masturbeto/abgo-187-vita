/* Android/bionic ABI shims: libc differences, libandroid (assets, log), EGL (handled by
 * vitaGL), network (disabled) and misc stubs */
#define _GNU_SOURCE   /* fopencookie */
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/io/dirent.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/sysmem.h>
#include <vitaGL.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <ctype.h>
#include <math.h>
#include <time.h>
#include <malloc.h>
#include <sys/stat.h>
#include <sys/time.h>

#include "config.h"
#include "util.h"
#include "so_util.h"
#include "android.h"

/* ------------------------------------------------------------ globals -- */

int __page_size = 4096;
unsigned int __stack_chk_guard = 0x2d5b3c4a;
static char *fake_env[] = { NULL };
char **fake_environ = fake_env;
static int fake_h_errno = 0;

void __stack_chk_fail_impl(void) { fatal_error("__stack_chk_fail (stack smashing detected)"); }
int *__get_h_errno_impl(void) { return &fake_h_errno; }

/* bionic ctype tables are pointers to (1 + 256)-entry arrays, index -1 = EOF */
static char ctype_tab[1 + 256];
static short tolower_tab[1 + 256];
static short toupper_tab[1 + 256];
const char *fake_ctype_ = ctype_tab;
const short *fake_tolower_tab_ = tolower_tab;
const short *fake_toupper_tab_ = toupper_tab;

static void init_ctype(void) {
	ctype_tab[0] = 0; tolower_tab[0] = -1; toupper_tab[0] = -1;
	for (int c = 0; c < 256; c++) {
		char f = 0;
		if (c < 128) {
			if (isupper(c)) f |= 0x01;
			if (islower(c)) f |= 0x02;
			if (isdigit(c)) f |= 0x04;
			if (isspace(c)) f |= 0x08;
			if (ispunct(c)) f |= 0x10;
			if (iscntrl(c)) f |= 0x20;
			if (isxdigit(c) && !isdigit(c)) f |= 0x40;
			if (c == ' ') f |= 0x80;
		}
		ctype_tab[c + 1] = f;
		tolower_tab[c + 1] = (c < 128) ? tolower(c) : c;
		toupper_tab[c + 1] = (c < 128) ? toupper(c) : c;
	}
}

/* ------------------------------------------------------------- stdio -- */

/* bionic FILE is 84 bytes; __sF[0..2] are stdin/stdout/stderr */
uint8_t fake_sF[3][0x54];

static int is_fake_std(void *f) {
	uintptr_t p = (uintptr_t)f, b = (uintptr_t)fake_sF;
	return p >= b && p < b + sizeof(fake_sF);
}

int vfprintf_impl(FILE *f, const char *fmt, va_list ap) {
	if (is_fake_std(f)) {
		loader_logv(fmt, ap);
		return 0;
	}
	return vfprintf(f, fmt, ap);
}
int fprintf_impl(FILE *f, const char *fmt, ...) {
	va_list ap; va_start(ap, fmt);
	int r = vfprintf_impl(f, fmt, ap);
	va_end(ap);
	return r;
}
int printf_impl(const char *fmt, ...) {
	va_list ap; va_start(ap, fmt);
	loader_logv(fmt, ap);
	va_end(ap);
	return 0;
}
int puts_impl(const char *s) { L("%s", s); return 0; }
int putchar_impl(int c) { (void)c; return c; }
int fputs_impl(const char *s, FILE *f) {
	if (is_fake_std(f)) { L("%s", s); return 0; }
	return fputs(s, f);
}
int fputc_impl(int c, FILE *f) { if (is_fake_std(f)) return c; return fputc(c, f); }
int putc_impl(int c, FILE *f) { if (is_fake_std(f)) return c; return putc(c, f); }
size_t fwrite_impl(const void *p, size_t s, size_t n, FILE *f) {
	if (is_fake_std(f)) {
		char buf[512];
		size_t len = s * n;
		if (len >= sizeof(buf)) len = sizeof(buf) - 1;
		memcpy(buf, p, len); buf[len] = 0;
		L("%s", buf);
		return n;
	}
	return fwrite(p, s, n, f);
}
int fflush_impl(FILE *f) { if (!f || is_fake_std(f)) return 0; return fflush(f); }
/* Files open through fopen. rename_impl waits for them: the Vita cannot rename over an
 * open file. */
#include <pthread.h>
#define OPEN_MAX_TRACK 64
static pthread_mutex_t open_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { FILE *f; char path[160]; } open_files[OPEN_MAX_TRACK];
static void open_track(FILE *f, const char *path) {
	if (!f || !path) return;
	for (int i = 0; i < OPEN_MAX_TRACK; i++)
		if (!open_files[i].f) { open_files[i].f = f; strncpy(open_files[i].path, path, sizeof(open_files[i].path) - 1); open_files[i].path[sizeof(open_files[i].path) - 1] = 0; return; }
}
static int open_is_open(const char *path) {
	for (int i = 0; i < OPEN_MAX_TRACK; i++)
		if (open_files[i].f && !strcasecmp(open_files[i].path, path)) return 1;
	return 0;
}
/* Read-only files keep one position per thread; seek + read is a single locked step. */
#define RO_MAX 32
#define RO_POS 128
static FILE *ro_files[RO_MAX];
static struct { FILE *f; SceUID th; long long pos; } ro_pos[RO_POS];
static pthread_mutex_t ro_lock = PTHREAD_MUTEX_INITIALIZER;
static int ro_is(FILE *f) { for (int i = 0; i < RO_MAX; i++) if (ro_files[i] == f) return 1; return 0; }
static void ro_add(FILE *f) {
	pthread_mutex_lock(&ro_lock);
	for (int i = 0; i < RO_MAX; i++) if (!ro_files[i]) { ro_files[i] = f; break; }
	pthread_mutex_unlock(&ro_lock);
}
static void ro_forget(FILE *f) {
	pthread_mutex_lock(&ro_lock);
	for (int i = 0; i < RO_MAX; i++) if (ro_files[i] == f) ro_files[i] = NULL;
	for (int i = 0; i < RO_POS; i++) if (ro_pos[i].f == f) ro_pos[i].f = NULL;
	pthread_mutex_unlock(&ro_lock);
}
/* caller holds ro_lock */
static long long *ro_slot(FILE *f, int create) {
	SceUID th = sceKernelGetThreadId();
	int free_i = -1;
	for (int i = 0; i < RO_POS; i++) {
		if (ro_pos[i].f == f && ro_pos[i].th == th) return &ro_pos[i].pos;
		if (!ro_pos[i].f && free_i < 0) free_i = i;
	}
	if (!create || free_i < 0) return NULL;
	ro_pos[free_i].f = f; ro_pos[free_i].th = th; ro_pos[free_i].pos = ftello(f);
	return &ro_pos[free_i].pos;
}
static unsigned ro_reads = 0;
static size_t fread_inner(void *p, size_t sz, size_t n, FILE *f);
/* ------------------------------------------------ file time accounting -- */
/* How many file operations of each kind and the time they took (all threads), logged every
 * 5 s by the watchdog when they added up to something: shows what a long loading screen is
 * waiting for */
typedef struct { volatile unsigned n; volatile uint64_t us; } io_count;
io_count io_cnt[5];
const char *const io_names[5] = { "open", "stat", "fopen", "asset", "fread" };
char io_last[96];
#define IOP_T0 uint64_t iop_t0 = sceKernelGetProcessTimeWide()
static void iop_add(int k, uint64_t t0, const char *path) {
	io_cnt[k].n++;
	io_cnt[k].us += sceKernelGetProcessTimeWide() - t0;
	if (path) { strncpy(io_last, path, sizeof(io_last) - 1); io_last[sizeof(io_last) - 1] = 0; }
}

size_t fread_impl(void *p, size_t sz, size_t n, FILE *f) {
	IOP_T0;
	size_t r = fread_inner(p, sz, n, f);
	iop_add(4, iop_t0, NULL);
	return r;
}
static size_t fread_inner(void *p, size_t sz, size_t n, FILE *f) {
	if (is_fake_std(f)) return 0;
	if (!ro_is(f)) return fread(p, sz, n, f);
	pthread_mutex_lock(&ro_lock);
	long long *pos = ro_slot(f, 1);
	if (pos) fseeko(f, *pos, SEEK_SET);
	size_t r = fread(p, sz, n, f);
	if (pos) *pos = ftello(f);
	pthread_mutex_unlock(&ro_lock);
	if (ro_reads++ == 0) L("lecturas de archivos con posicion por hilo activas");
	return r;
}
int fseek_impl(FILE *f, long off, int whence) {
	if (is_fake_std(f)) return 0;
	if (!ro_is(f)) return fseek(f, off, whence);
	pthread_mutex_lock(&ro_lock);
	long long *pos = ro_slot(f, 1);
	int r = 0;
	if (!pos) r = fseek(f, off, whence);
	else if (whence == SEEK_SET) *pos = off;
	else if (whence == SEEK_CUR) *pos += off;
	else { r = fseeko(f, off, SEEK_END); *pos = ftello(f); }
	pthread_mutex_unlock(&ro_lock);
	return r;
}
long ftell_impl(FILE *f) {
	if (is_fake_std(f)) return 0;
	if (!ro_is(f)) return ftell(f);
	pthread_mutex_lock(&ro_lock);
	long long *pos = ro_slot(f, 1);
	long r = pos ? (long)*pos : ftell(f);
	pthread_mutex_unlock(&ro_lock);
	return r;
}

static void memf_close(FILE *f);
int fclose_impl(FILE *f) {
	if (is_fake_std(f)) return 0;
	ro_forget(f);
	pthread_mutex_lock(&open_lock);
	for (int i = 0; i < OPEN_MAX_TRACK; i++) if (open_files[i].f == f) open_files[i].f = NULL;
	int r = fclose(f);
	memf_close(f);
	pthread_mutex_unlock(&open_lock);
	return r;
}
int ferror_impl(FILE *f) { if (is_fake_std(f)) return 0; return ferror(f); }
int setvbuf_impl(FILE *f, char *b, int m, size_t s) { if (is_fake_std(f)) return 0; return setvbuf(f, b, m, s); }
FILE *freopen_impl(const char *p, const char *m, FILE *f) { if (is_fake_std(f)) return f; return freopen(p, m, f); }
int fgetc_impl(FILE *f) { if (is_fake_std(f)) return EOF; return fgetc(f); }
int getc_impl(FILE *f) { if (is_fake_std(f)) return EOF; return getc(f); }
char *fgets_impl(char *s, int n, FILE *f) { if (is_fake_std(f)) return NULL; return fgets(s, n, f); }

/* Some engine code capitalises the first letter of absolute paths, which turns "ux0:" into
 * "Ux0:" (Vita device names are case sensitive) */
static const char *fix_path(const char *p, char *buf, size_t n) {
	if (!p) return p;
	/* The engine strips "ux0:" from some paths: put the device back. */
	const char *tail = DATA_PATH + 4;                 /* "data/abgo..." */
	size_t tl = strlen(tail);
	const char *s = (p[0] == '/') ? p + 1 : p;
	if (!strchr(p, ':') && strncmp(s, tail, tl) == 0 && (s[tl] == '/' || s[tl] == 0)) {
		snprintf(buf, n, "ux0:%s", s);
		return buf;
	}
	const char *c = strchr(p, ':');
	if (!c || c - p > 6 || c == p) return p;
	int changed = 0;
	for (const char *q = p; q < c; q++) if (*q >= 'A' && *q <= 'Z') changed = 1;
	if (!changed) return p;
	snprintf(buf, n, "%s", p);
	for (char *q = buf; *q && *q != ':'; q++) if (*q >= 'A' && *q <= 'Z') *q += 32;
	return buf;
}
#define FIXP(v) char v##_buf[512]; v = fix_path(v, v##_buf, sizeof(v##_buf))

static unsigned fileop_logged = 0;
#define FILEOP_LOG(...) do { if (fileop_logged < 60) { fileop_logged++; L(__VA_ARGS__); } } while (0)
/* A process gets ~64 descriptors and each playing sound keeps a FILE open, so sounds use a
 * FILE without one. */
#define MEMF_MAX 128
#define MEMF_FD_BASE 0x7000   /* FILE._file is a short; far above real descriptors */
#define MEMF_FILE_MAX (2 * 1024 * 1024)
#define MEMF_TOTAL_MAX (24 * 1024 * 1024)
typedef struct { FILE *f; char *path; char *buf; size_t size, pos; } MemFile;
static MemFile memf[MEMF_MAX];
static size_t memf_total = 0;   /* bytes loaded */
static MemFile *memf_by_fd(int fd) {
	if (fd < MEMF_FD_BASE || fd >= MEMF_FD_BASE + MEMF_MAX) return NULL;
	return memf[fd - MEMF_FD_BASE].f ? &memf[fd - MEMF_FD_BASE] : NULL;
}
/* reads through a descriptor that is only open during the call */
static int memf_read_at(const char *path, void *dst, size_t n, long long off) {
	SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
	if (fd < 0) { L("audio: no se pudo leer %s (0x%X)", path, fd); return -1; }
	size_t got = 0;
	while (got < n) {
		int r = sceIoPread(fd, (char *)dst + got, n - got, off + got);
		if (r <= 0) break;
		got += r;
	}
	sceIoClose(fd);
	return (int)got;
}
static ssize_t memf_read(void *c, char *dst, size_t n) {
	MemFile *m = c;
	if (m->pos >= m->size) return 0;
	if (n > m->size - m->pos) n = m->size - m->pos;
	if (!m->buf) {
		if (__atomic_add_fetch(&memf_total, m->size, __ATOMIC_RELAXED) <= MEMF_TOTAL_MAX) m->buf = malloc(m->size);
		if (m->buf && memf_read_at(m->path, m->buf, m->size, 0) != (int)m->size) { free(m->buf); m->buf = NULL; }
		if (!m->buf) {
			__atomic_sub_fetch(&memf_total, m->size, __ATOMIC_RELAXED);
			int r = memf_read_at(m->path, dst, n, m->pos);
			if (r > 0) m->pos += r;
			return r;
		}
	}
	memcpy(dst, m->buf + m->pos, n);
	m->pos += n;
	return n;
}
static int memf_seek(void *c, off_t *off, int whence) {
	MemFile *m = c;
	long long p = *off + (whence == SEEK_CUR ? (long long)m->pos : whence == SEEK_END ? (long long)m->size : 0);
	if (p < 0) { errno = EINVAL; return -1; }
	m->pos = (size_t)p;
	*off = p;
	return 0;
}
/* Sizes of the converted sounds, read one folder at a time (a stat per file is very slow). */
int snd_list_on = 0;
#define SNDL_N 4096   /* power of two, more than twice the files */
static struct { uint32_t h; uint32_t size; } sndl[SNDL_N];
static uint32_t sndl_dirs[64];
static int sndl_ndirs = 0, sndl_count = 0;
static uint32_t sndl_hash(const char *s, size_t n, uint32_t h) {
	for (size_t i = 0; i < n; i++) { uint8_t c = s[i]; if (c >= 'A' && c <= 'Z') c += 32; h = (h ^ c) * 16777619u; }
	return h ? h : 1;
}
static long long snd_size(const char *path) {   /* -1: not listed; caller holds open_lock */
	const char *sl = strrchr(path, '/');
	if (!snd_list_on || !sl || sl - path > 200) return -1;
	uint32_t dh = sndl_hash(path, sl - path + 1, 2166136261u);
	int known = 0;
	for (int i = 0; i < sndl_ndirs; i++) if (sndl_dirs[i] == dh) known = 1;
	if (!known) {
		if (sndl_ndirs >= 64) return -1;
		char dir[208];
		memcpy(dir, path, sl - path); dir[sl - path] = 0;
		SceUID d = sceIoDopen(dir);
		if (d < 0) return -1;
		sndl_dirs[sndl_ndirs++] = dh;
		SceIoDirent e;
		memset(&e, 0, sizeof(e));
		while (sceIoDread(d, &e) > 0) {
			if (!SCE_S_ISDIR(e.d_stat.st_mode) && e.d_stat.st_size > 0 && sndl_count < SNDL_N / 2) {
				uint32_t h = sndl_hash(e.d_name, strlen(e.d_name), dh), k = h & (SNDL_N - 1);
				while (sndl[k].h && sndl[k].h != h) k = (k + 1) & (SNDL_N - 1);
				sndl[k].h = h; sndl[k].size = (uint32_t)e.d_stat.st_size; sndl_count++;
			}
			memset(&e, 0, sizeof(e));
		}
		sceIoDclose(d);
	}
	uint32_t h = sndl_hash(sl + 1, strlen(sl + 1), dh);
	for (uint32_t k = h & (SNDL_N - 1); sndl[k].h; k = (k + 1) & (SNDL_N - 1)) if (sndl[k].h == h) return sndl[k].size;
	return -1;
}
static FILE *memf_open(const char *path, const char *mode) {   /* caller holds open_lock */
	if (!path || !mode || (strcmp(mode, "r") && strcmp(mode, "rb"))) return NULL;
	size_t l = strlen(path);
	if (l < 5 || strcasecmp(path + l - 4, ".wav") || !strstr(path, "/data/audio/")) return NULL;
	SceIoStat st;
	long long listed = snd_size(path);
	if (listed > 0) st.st_size = listed;
	else if (sceIoGetstat(path, &st) < 0) return NULL;
	if (st.st_size <= 0 || st.st_size > MEMF_FILE_MAX) return NULL;
	int slot = -1;
	for (int i = 0; i < MEMF_MAX; i++) if (!memf[i].f) { slot = i; break; }
	if (slot < 0) return NULL;
	MemFile *m = &memf[slot];
	m->path = strdup(path);
	if (!m->path) return NULL;
	m->buf = NULL; m->pos = 0; m->size = (size_t)st.st_size;
	cookie_io_functions_t io = { .read = memf_read, .seek = memf_seek };
	FILE *f = fopencookie(m, "rb", io);
	if (!f) { free(m->path); m->path = NULL; return NULL; }
	setvbuf(f, NULL, _IOFBF, 16 * 1024);   /* before _file is set: newlib would fstat it */
	f->_file = MEMF_FD_BASE + slot;
	m->f = f;
	static int said = 0;
	if (!said) { said = 1; L("audio: efectos sin descriptor activo"); }
	return f;
}
static int memf_fstat(int fd, struct stat *s) {
	MemFile *m = memf_by_fd(fd);
	if (!m) return -1;
	memset(s, 0, sizeof(*s));
	s->st_mode = S_IFREG | 0444;
	s->st_size = m->size;
	s->st_blksize = 512;
	return 0;
}
static void memf_close(FILE *f) {   /* caller holds open_lock */
	for (int i = 0; i < MEMF_MAX; i++)
		if (memf[i].f == f) {
			if (memf[i].buf) { free(memf[i].buf); __atomic_sub_fetch(&memf_total, memf[i].size, __ATOMIC_RELAXED); }
			free(memf[i].path);
			memf[i].buf = NULL; memf[i].path = NULL; memf[i].f = NULL;
			return;
		}
}

static FILE *fopen_inner(const char *path, const char *mode);
FILE *fopen_impl(const char *path, const char *mode) {
	IOP_T0;
	FILE *f = fopen_inner(path, mode);
	iop_add(2, iop_t0, path);
	return f;
}
static FILE *fopen_inner(const char *path, const char *mode) {
	/* Android device probes (cpuinfo, cpufreq, soc ids): they do not exist on the Vita and the
	 * game repeats them every few seconds */
	if (path && (!strncmp(path, "/proc/", 6) || !strncmp(path, "/sys/", 5))) {
		static int warned = 0;
		if (!warned) { warned = 1; L("fopen de /proc o /sys ignorado (ej. %s)", path); }
		errno = ENOENT;
		return NULL;
	}
	FIXP(path);
	pthread_mutex_lock(&open_lock);
	FILE *f = memf_open(path, mode);
	if (f) { pthread_mutex_unlock(&open_lock); return f; }
	f = fopen(path, mode);
	open_track(f, path);
	pthread_mutex_unlock(&open_lock);
	/* newlib's default 1 KB buffer is too slow for the memory card */
	if (f) setvbuf(f, NULL, _IOFBF, 64 * 1024);
	/* per-thread positions disabled: they broke async reads; the OBB now uses virtual mmap + sceIoPread */
	if (mode && (strchr(mode, 'w') || strchr(mode, 'a') || strchr(mode, '+')))
		FILEOP_LOG("fopen %s (%s) = %s", path, mode, f ? "ok" : "fallo");
	if (!f && path && !strchr(path, ':'))
		L("fopen sin dispositivo: %s (%s)", path, mode);
	return f;
}

/* ------------------------------------------------------- open / stat -- */

#define B_O_WRONLY    00000001
#define B_O_RDWR      00000002
#define B_O_CREAT     00000100
#define B_O_EXCL      00000200
#define B_O_TRUNC     00001000
#define B_O_APPEND    00002000
#define B_O_NONBLOCK  00004000
#define B_O_DIRECTORY 00040000

static int conv_oflags(int f) {
	int r = 0;
	if ((f & 3) == B_O_WRONLY) r |= O_WRONLY;
	else if ((f & 3) == B_O_RDWR) r |= O_RDWR;
	else r |= O_RDONLY;
	if (f & B_O_CREAT) r |= O_CREAT;
	if (f & B_O_EXCL) r |= O_EXCL;
	if (f & B_O_TRUNC) r |= O_TRUNC;
	if (f & B_O_APPEND) r |= O_APPEND;
	return r;
}

/* Path of each descriptor, so OpenSL can open what the game passes as an Android fd */
static const char *path_of_fd(int fd);
#define FDPATH_MAX 256
static char *fd_paths[FDPATH_MAX];
static void fd_path_set(int fd, const char *path) {
	if (fd < 0 || fd >= FDPATH_MAX) return;
	char *old = fd_paths[fd];
	fd_paths[fd] = strdup(path);
	free(old);
}
void abgo_fd_closed(int fd) {
	if (fd < 0 || fd >= FDPATH_MAX) return;
	char *old = fd_paths[fd]; fd_paths[fd] = NULL; free(old);
}
/* when an open fails although the file exists: which files hold descriptors */
static void fd_report(const char *what, const char *path) {
	static unsigned n = 0;
	if (n++ >= 3) return;
	int open_n = 0, files = 0;
	for (int i = 0; i < FDPATH_MAX; i++) if (fd_paths[i]) open_n++;
	for (int i = 0; i < OPEN_MAX_TRACK; i++) if (open_files[i].f) files++;
	L("DESCRIPTORES: no se pudo abrir %s (%s, errno %d); abiertos por open: %d, por fopen: %d", path, what, errno, open_n, files);
	/* group by path */
	for (int i = 0; i < FDPATH_MAX; i++) {
		if (!fd_paths[i]) continue;
		int dup = 0, cnt = 0;
		for (int j = 0; j < i; j++) if (fd_paths[j] && !strcmp(fd_paths[j], fd_paths[i])) dup = 1;
		if (dup) continue;
		for (int j = i; j < FDPATH_MAX; j++) if (fd_paths[j] && !strcmp(fd_paths[j], fd_paths[i])) cnt++;
		L("  %d x %s", cnt, fd_paths[i]);
	}
	for (int i = 0; i < OPEN_MAX_TRACK; i++) if (open_files[i].f) L("  fopen: %s", open_files[i].path);
}
const char *abgo_fd_path(int fd, long long offset, long long length) {
	const char *p = (fd >= 0 && fd < FDPATH_MAX) ? fd_paths[fd] : NULL;
	if (!p) p = path_of_fd(fd);
	static unsigned n = 0;
	if (!p) { if (n++ < 20) L("audio: fd %d sin ruta conocida", fd); return NULL; }
	SceIoStat st;
	if (offset != 0 || sceIoGetstat(p, &st) < 0 || (length > 0 && (long long)st.st_size != length)) {
		if (n++ < 20) L("audio: fd %d (%s) no coincide (offset %lld, largo %lld)", fd, p, offset, length);
		return NULL;
	}
	if (n++ < 20) L("audio: reproduciendo %s", p);
	return p;
}
int open_impl(const char *path, int flags, ...) {
	FIXP(path);
	va_list ap; va_start(ap, flags);
	int mode = va_arg(ap, int);
	va_end(ap);
	if (flags & B_O_DIRECTORY) {
		errno = EISDIR;
		return -1;
	}
	IOP_T0;
	int fd = open(path, conv_oflags(flags), mode ? mode : 0666);
	iop_add(0, iop_t0, path);
	if (fd >= 0) fd_path_set(fd, path);
	if (flags & 3) FILEOP_LOG("open %s flags 0x%X = %d", path, flags, fd);
	return fd;
}

int fcntl_impl(int fd, int cmd, ...) { (void)fd; (void)cmd; return 0; }

typedef struct {
	unsigned long long st_dev;
	unsigned char __pad0[4];
	unsigned long __st_ino;
	unsigned int st_mode;
	unsigned int st_nlink;
	unsigned long st_uid;
	unsigned long st_gid;
	unsigned long long st_rdev;
	unsigned char __pad3[4];
	long long st_size;
	unsigned long st_blksize;
	unsigned long long st_blocks;
	unsigned long st_atime_;
	unsigned long st_atime_nsec;
	unsigned long st_mtime_;
	unsigned long st_mtime_nsec;
	unsigned long st_ctime_;
	unsigned long st_ctime_nsec;
	unsigned long long st_ino;
} bionic_stat;

static void conv_stat(const struct stat *s, bionic_stat *b) {
	memset(b, 0, sizeof(*b));
	b->st_mode = s->st_mode;
	b->st_nlink = 1;
	b->st_size = s->st_size;
	b->st_blksize = 512;
	b->st_blocks = (s->st_size + 511) / 512;
	b->st_atime_ = s->st_atime;
	b->st_mtime_ = s->st_mtime;
	b->st_ctime_ = s->st_ctime;
}

int stat_impl(const char *path, bionic_stat *b) {
	FIXP(path);
	struct stat s;
	IOP_T0;
	int r = stat(path, &s);
	iop_add(1, iop_t0, path);
	if (r == 0) conv_stat(&s, b);
	return r;
}
int fstat_impl(int fd, bionic_stat *b) {
	struct stat s;
	int r = memf_fstat(fd, &s) == 0 ? 0 : fstat(fd, &s);
	if (r == 0) conv_stat(&s, b);
	return r;
}
int access_impl(const char *path, int mode) {
	FIXP(path);
	(void)mode;
	struct stat s;
	IOP_T0;
	int r = stat(path, &s);
	iop_add(1, iop_t0, path);
	return r;
}

/* File ops used by the save system. Android's rename() replaces the destination,
 * sceIoRename does not. */
int rename_impl(const char *from, const char *to) {
	FIXP(from);
	FIXP(to);
	pthread_mutex_lock(&open_lock);
	int r = rename(from, to);
	if (r != 0) {
		/* wait (up to ~1 s) until nobody has the destination open */
		for (int tries = 0; tries < 200 && open_is_open(to); tries++) {
			pthread_mutex_unlock(&open_lock);
			sceKernelDelayThread(5000);
			pthread_mutex_lock(&open_lock);
		}
		remove(to);
		r = rename(from, to);
	}
	pthread_mutex_unlock(&open_lock);
	FILEOP_LOG("rename %s -> %s = %d", from, to, r);
	return r;
}
int remove_impl(const char *path) {
	FIXP(path);
	int r = remove(path);
	FILEOP_LOG("remove %s = %d", path, r);
	return r;
}
int unlink_impl(const char *path) {
	FIXP(path);
	int r = unlink(path);
	FILEOP_LOG("unlink %s = %d", path, r);
	return r;
}
int ftruncate_impl(int fd, long len) {
	FILEOP_LOG("ftruncate fd %d a %ld (ignorado)", fd, len);
	return 0;
}
int mkdir_impl(const char *path, int mode) {
	FIXP(path);
	int r = mkdir(path, mode);
	if (r != 0 && errno != EEXIST) FILEOP_LOG("mkdir %s = %d", path, r);
	return r;
}

off_t lseek_impl(int fd, off_t off, int whence) { return lseek(fd, off, whence); }
long long lseek64_impl(int fd, long long off, int whence) { return lseek(fd, (off_t)off, whence); }

/* ------------------------------------------------------------ dirent -- */

typedef struct {
	unsigned long long d_ino;
	long long d_off;
	unsigned short d_reclen;
	unsigned char d_type;
	char d_name[256];
} bionic_dirent;

static __thread bionic_dirent dirent_buf;

bionic_dirent *readdir_impl(DIR *d) {
	struct dirent *e = readdir(d);
	if (!e) return NULL;
	memset(&dirent_buf, 0, sizeof(dirent_buf));
	dirent_buf.d_ino = 1;
	dirent_buf.d_reclen = sizeof(bionic_dirent);
	dirent_buf.d_type = SCE_S_ISDIR(e->d_stat.st_mode) ? 4 : 8;
	strncpy(dirent_buf.d_name, e->d_name, 255);
	return &dirent_buf;
}
int readdir_r_impl(DIR *d, bionic_dirent *entry, bionic_dirent **result) {
	bionic_dirent *e = readdir_impl(d);
	if (!e) { *result = NULL; return 0; }
	memcpy(entry, e, sizeof(*entry));
	*result = entry;
	return 0;
}

/* -------------------------------------------------------------- mmap -- */

#define B_MAP_ANONYMOUS 0x20
#define B_MAP_FAILED ((void *)-1)

/* Virtual file mappings: big read-only maps get an address in an unmapped range and are
 * read from the card through CXGSFile_ROM::Read. */
/* Window with no real memory in it; freed ranges are reused. */
#define VMAP_BASE 0x20000000u
#define VMAP_END  0x40000000u
#define VMAP_MAX 160
#define VMAP_MIN_LEN (64 * 1024)   /* smaller maps of files also needed one heap block each and failed silently when the heap was fragmented */
/* Only VMAP_OPEN maps keep a descriptor; the least recently used one is closed. */
#define VMAP_OPEN 4
static struct { uintptr_t base; size_t len, span; SceUID fd; long long off; char *path; unsigned used, id; char *ram; } vmaps[VMAP_MAX];
static SceUID vmap_lock = -1;
static unsigned vmap_clock = 0;
static SceUID vmap_fd(int i) {   /* caller holds vmap_lock */
	vmaps[i].used = ++vmap_clock;
	if (vmaps[i].fd >= 0) return vmaps[i].fd;
	int open = 0, lru = -1;
	for (int j = 0; j < VMAP_MAX; j++)
		if (vmaps[j].base && vmaps[j].fd >= 0) { open++; if (lru < 0 || vmaps[j].used < vmaps[lru].used) lru = j; }
	if (open >= VMAP_OPEN && lru >= 0) { sceIoClose(vmaps[lru].fd); vmaps[lru].fd = -1; }
	vmaps[i].fd = sceIoOpen(vmaps[i].path, SCE_O_RDONLY, 0);
	if (vmaps[i].fd < 0) { L("mmap virtual: no se pudo reabrir %s (0x%X)", vmaps[i].path, vmaps[i].fd); vmaps[i].fd = -1; return -1; }
	return vmaps[i].fd;
}
static uintptr_t vmap_find_range(size_t span) {   /* first fit; caller holds vmap_lock */
	uintptr_t a = VMAP_BASE;
	for (;;) {
		int moved = 0;
		for (int i = 0; i < VMAP_MAX; i++)
			if (vmaps[i].base && a < vmaps[i].base + vmaps[i].span && vmaps[i].base < a + span) { a = vmaps[i].base + vmaps[i].span; moved = 1; }
		if (!moved) break;
	}
	return a + span <= VMAP_END ? a : 0;
}
static const char *path_of_fd(int fd) {
	MemFile *m = memf_by_fd(fd);
	if (m) return m->path;
	for (int i = 0; i < OPEN_MAX_TRACK; i++)
		if (open_files[i].f && fileno(open_files[i].f) == fd) return open_files[i].path;
	return NULL;
}
static void *vmap_create_path(const char *path, size_t len, off_t off);
static void *vmap_create(size_t len, int fd, off_t off) {
	const char *path = path_of_fd(fd);
	if (!path) { L("mmap: no se encontro la ruta del fd %d", fd); return NULL; }
	return vmap_create_path(path, len, off);
}
static unsigned vmap_next_id = 0;
static void *vmap_create_path(const char *path, size_t len, off_t off) {
	char *pcopy = strdup(path);
	if (!pcopy) return NULL;
	if (vmap_lock < 0) vmap_lock = sceKernelCreateMutex("abgo_vmap", 0, 0, NULL);
	sceKernelLockMutex(vmap_lock, 1, NULL);
	size_t span = (len + 0xFFFFF) & ~0xFFFFFu;
	uintptr_t a = vmap_find_range(span);
	for (int i = 0; a && i < VMAP_MAX; i++) {
		if (vmaps[i].base) continue;
		vmaps[i].len = len; vmaps[i].span = span; vmaps[i].fd = -1; vmaps[i].off = off; vmaps[i].path = pcopy; vmaps[i].id = ++vmap_next_id; vmaps[i].ram = NULL;
		vmaps[i].base = a;
		sceKernelUnlockMutex(vmap_lock, 1);
		static unsigned n = 0;
		if (n++ < 20) L("mmap virtual: %s (%u KB) en 0x%08X, lecturas con sceIoPread", path, (unsigned)(len / 1024), (unsigned)a);
		return (void *)a;
	}
	sceKernelUnlockMutex(vmap_lock, 1);
	L("mmap virtual: sin hueco para %s (%u KB)", path, (unsigned)(len / 1024));
	free(pcopy);
	return NULL;
}
/* returns -1 when the address is not a virtual mapping */
uint64_t vmap_read_us = 0, asset_read_us = 0;   /* time spent, for the slow-frame log (all threads) */
static long long vmap_read2(const void *src, void *dst, size_t n);
long long vmap_read(const void *src, void *dst, size_t n) {
	uintptr_t a = (uintptr_t)src;
	if (a < VMAP_BASE || a >= VMAP_END || vmap_lock < 0) return -1;
	uint64_t t0 = sceKernelGetProcessTimeWide();
	long long r = vmap_read2(src, dst, n);
	vmap_read_us += sceKernelGetProcessTimeWide() - t0;
	return r;
}
/* The OBB pack (105 MB, read-only) are read in pieces from the card */
#define RC_BLOCK (64 * 1024)
#define RC_N 24
static struct { unsigned id, used; long long block; int len; } rc[RC_N];
static uint8_t *rc_mem = NULL;
static unsigned rc_clock = 0, rc_hits = 0, rc_miss = 0;
static int vmap_index(uintptr_t a) {
	for (int i = 0; i < VMAP_MAX; i++)
		if (vmaps[i].base && a >= vmaps[i].base && a < vmaps[i].base + vmaps[i].len) return i;
	return -1;
}
/* caller holds vmap_lock; copies what one block has, 0 at the end or on error */
static int rc_read(int i, long long pos, void *dst, size_t n) {
	long long block = pos & ~(long long)(RC_BLOCK - 1);
	int slot = -1, old = 0;
	for (int k = 0; k < RC_N; k++) {
		if (rc[k].id == vmaps[i].id && rc[k].block == block) { slot = k; break; }
		if (rc[k].used < rc[old].used) old = k;
	}
	if (slot < 0) {
		SceUID fd = vmap_fd(i);
		if (fd < 0) return 0;
		slot = old;
		rc[slot].id = 0;
		int r = sceIoPread(fd, rc_mem + slot * RC_BLOCK, RC_BLOCK, block);
		if (r <= 0) { L("lectura fallida: %s pos %u KB (0x%X)", vmaps[i].path, (unsigned)(block / 1024), r); return 0; }
		rc[slot].id = vmaps[i].id; rc[slot].block = block; rc[slot].len = r;
		rc_miss++;
	} else rc_hits++;
	rc[slot].used = ++rc_clock;
	if ((rc_hits + rc_miss) % 20000 == 0) L("cache de paquetes: %u aciertos, %u lecturas", rc_hits, rc_miss);
	int in = (int)(pos - block), have = rc[slot].len - in;
	if (have <= 0) return 0;
	if ((size_t)have > n) have = (int)n;
	memcpy(dst, rc_mem + slot * RC_BLOCK + in, have);
	return have;
}
static long long vmap_read2(const void *src, void *dst, size_t n) {
	uintptr_t a = (uintptr_t)src;
	size_t done = 0;
	unsigned id = 0;
	while (done < n) {
		sceKernelLockMutex(vmap_lock, 1, NULL);
		int i = vmap_index(a);
		if (i < 0 || (id && vmaps[i].id != id)) { sceKernelUnlockMutex(vmap_lock, 1); return id ? (long long)done : -1; }
		id = vmaps[i].id;
		if (vmaps[i].ram) {
			size_t in = (a - vmaps[i].base) + done, m = in < vmaps[i].len ? vmaps[i].len - in : 0;
			if (m > n - done) m = n - done;
			memcpy((char *)dst + done, vmaps[i].ram + in, m);
			sceKernelUnlockMutex(vmap_lock, 1);
			return (long long)(done + m);
		}
		if (!rc_mem) rc_mem = memalign(64, RC_N * RC_BLOCK);
		long long pos = vmaps[i].off + (long long)(a - vmaps[i].base) + done;
		size_t left = n - done;
		int r;
		if (rc_mem && left < RC_BLOCK / 2) r = rc_read(i, pos, (char *)dst + done, left);
		else {
			SceUID fd = vmap_fd(i);
			size_t want = left > 256 * 1024 ? 256 * 1024 : left;
			if (rc_mem) want &= ~(size_t)4095;   /* the odd tail comes from a cached block */
			r = fd >= 0 ? sceIoPread(fd, (char *)dst + done, want, pos) : 0;
			if (r < 0) L("lectura fallida: %s pos %u KB (0x%X)", vmaps[i].path, (unsigned)(pos / 1024), r);
		}
		sceKernelUnlockMutex(vmap_lock, 1);
		if (r <= 0) break;
		done += r;
	}
	return (long long)done;
}
/* Loads a sound whole when it is about to play, so the mixer never waits for the card. */
#define VMAP_RAM_MAX (2 * 1024 * 1024)
void *vmap_ram(const void *p) {
	uintptr_t a = (uintptr_t)p;
	if (vmap_lock < 0) return NULL;
	sceKernelLockMutex(vmap_lock, 1, NULL);
	int i = vmap_index(a);
	char *ram = i >= 0 ? vmaps[i].ram : NULL;
	size_t in = i >= 0 ? a - vmaps[i].base : 0;
	char path[256];
	unsigned id = 0;
	size_t len = 0;
	long long off = 0;
	if (i >= 0 && !ram && vmaps[i].len <= VMAP_RAM_MAX) {
		size_t l = strlen(vmaps[i].path);
		if (l > 4 && l < sizeof(path) && !strcasecmp(vmaps[i].path + l - 4, ".wav")) {
			strcpy(path, vmaps[i].path);
			id = vmaps[i].id; len = vmaps[i].len; off = vmaps[i].off;
		}
	}
	sceKernelUnlockMutex(vmap_lock, 1);
	if (ram) return ram + in;
	if (!id) return NULL;
	char *buf = memalign(64, len);   /* read without the lock: other threads keep loading */
	if (!buf) return NULL;
	if (memf_read_at(path, buf, len, off) != (int)len) { free(buf); return NULL; }
	sceKernelLockMutex(vmap_lock, 1, NULL);
	i = vmap_index(a);
	if (i >= 0 && vmaps[i].id == id) {
		if (vmaps[i].ram) free(buf); else vmaps[i].ram = buf;
		ram = vmaps[i].ram;
	} else free(buf);
	sceKernelUnlockMutex(vmap_lock, 1);
	return ram ? ram + in : NULL;
}
int vmap_contains(const void *p) {
	uintptr_t a = (uintptr_t)p;
	for (int i = 0; i < VMAP_MAX; i++)
		if (vmaps[i].base && a >= vmaps[i].base && a < vmaps[i].base + vmaps[i].len) return 1;
	return 0;
}
static int vmap_free(void *addr) {
	if ((uintptr_t)addr < VMAP_BASE || (uintptr_t)addr >= VMAP_END) return 0;
	if (vmap_lock >= 0) sceKernelLockMutex(vmap_lock, 1, NULL);
	int found = 0;
	for (int i = 0; i < VMAP_MAX; i++)
		if (vmaps[i].base == (uintptr_t)addr) {
			if (vmaps[i].fd >= 0) sceIoClose(vmaps[i].fd);
			vmaps[i].fd = -1; free(vmaps[i].path); vmaps[i].path = NULL; free(vmaps[i].ram); vmaps[i].ram = NULL; vmaps[i].base = 0; found = 1; break;
		}
	if (vmap_lock >= 0) sceKernelUnlockMutex(vmap_lock, 1);
	return found;
}

#define VMAP_BIG_LEN (4 * 1024 * 1024)
void *mmap_impl(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
	(void)addr; (void)prot;
	/* Only CXGSFile_POSIXMemMap goes through CXGSFile_ROM::Read; other readers need real memory. */
	uint32_t ra = (uint32_t)__builtin_return_address(0) - 0x9A000000u;
	int posix_memmap = ra >= 0x470138 && ra < 0x4705C4;
	/* Sounds (WAV) are given real memory: the engine reads their header and samples straight
	 * from the map (CXGSSound_PatchBankPatch); from a virtual map it read zeros, 0 channels at
	 * 0 Hz, and no effect played */
	int wav_map = !(flags & B_MAP_ANONYMOUS) && fd >= 0 && memf_by_fd(fd) && len < VMAP_BIG_LEN;
	if (wav_map) {
		static int said = 0;
		if (!said) { said = 1; L("audio: efectos en memoria real (%u KB el primero)", (unsigned)(len / 1024)); }
		posix_memmap = 0;
	}
	if (!(flags & B_MAP_ANONYMOUS) && fd >= 0 && (len >= VMAP_BIG_LEN || (posix_memmap && (len >= VMAP_MIN_LEN || memf_by_fd(fd))))) {
		void *v = vmap_create(len, fd, off);
		if (v) return v;
	}
	void *p = memalign(4096, (len + 4095) & ~4095);
	if (!p) { L("mmap: sin memoria para %u KB (fd %d)", (unsigned)(len / 1024), fd); errno = ENOMEM; return B_MAP_FAILED; }
	memset(p, 0, len);
	MemFile *m = (flags & B_MAP_ANONYMOUS) ? NULL : memf_by_fd(fd);
	if (m) {
		memf_read_at(m->path, p, len, off);
	} else if (!(flags & B_MAP_ANONYMOUS) && fd >= 0) {
		off_t cur = lseek(fd, 0, SEEK_CUR);
		lseek(fd, off, SEEK_SET);
		size_t got = 0;
		while (got < len) {
			int r = read(fd, (char *)p + got, len - got);
			if (r <= 0) break;
			got += r;
		}
		lseek(fd, cur, SEEK_SET);
	}
	return p;
}
void *mmap2_impl(void *addr, size_t len, int prot, int flags, int fd, off_t pgoff) {
	return mmap_impl(addr, len, prot, flags, fd, pgoff * 4096);
}
int munmap_impl(void *addr, size_t len) { (void)len; if (!vmap_free(addr)) free(addr); return 0; }
void *mremap_impl(void *a, size_t o, size_t n, int f) { (void)a; (void)o; (void)n; (void)f; errno = ENOMEM; return B_MAP_FAILED; }
int msync_impl(void *a, size_t l, int f) { (void)a; (void)l; (void)f; return 0; }

struct b_iovec { void *base; size_t len; };
int writev_impl(int fd, const struct b_iovec *iov, int cnt) {
	int total = 0;
	for (int i = 0; i < cnt; i++) {
		int r = write(fd, iov[i].base, iov[i].len);
		if (r < 0) return total ? total : r;
		total += r;
	}
	return total;
}

void glCompressedTexSubImage2D_impl(void) {
	static int warned = 0;
	if (!warned++) L("glCompressedTexSubImage2D no soportado por vitaGL (ignorado)");
}

/* -------------------------------------------------------- misc libc -- */

void *__aeabi_memcpy_impl(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
void *__aeabi_memmove_impl(void *d, const void *s, size_t n) { return memmove(d, s, n); }
void *__aeabi_memset_impl(void *d, size_t n, int c) { return memset(d, c, n); }

void *memrchr_impl(const void *s, int c, size_t n) {
	const unsigned char *p = (const unsigned char *)s + n;
	while (n--) if (*--p == (unsigned char)c) return (void *)p;
	return NULL;
}

int __isinf_impl(double x) { return isinf(x); }

void __assert2_impl(const char *file, int line, const char *func, const char *expr) {
	fatal_error("assert: %s:%d %s: %s", file, line, func, expr);
}

/* bionic time structs use 32-bit fields, newlib's time_t is 64-bit */
typedef struct { int32_t tv_sec, tv_nsec; } b_timespec;
typedef struct { int32_t tv_sec, tv_usec; } b_timeval;
#define B_CLOCK_REALTIME 0
int clock_gettime_impl(int clk, b_timespec *ts) {
	if (clk == B_CLOCK_REALTIME) {
		struct timespec t;
		int r = clock_gettime(CLOCK_REALTIME, &t);
		ts->tv_sec = (int32_t)t.tv_sec; ts->tv_nsec = (int32_t)t.tv_nsec;
		return r;
	}
	uint64_t us = sceKernelGetProcessTimeWide();
	ts->tv_sec = (int32_t)(us / 1000000ULL);
	ts->tv_nsec = (int32_t)((us % 1000000ULL) * 1000);
	return 0;
}
int gettimeofday_impl(b_timeval *tv, void *tz) {
	(void)tz;
	if (!tv) return 0;
	struct timespec t;
	clock_gettime(CLOCK_REALTIME, &t);
	tv->tv_sec = (int32_t)t.tv_sec; tv->tv_usec = (int32_t)(t.tv_nsec / 1000);
	return 0;
}
/* time_t is 32-bit on bionic: these take a pointer to 4 bytes */
struct tm *localtime_impl(const int32_t *t) { time_t v = t ? *t : 0; return localtime(&v); }
struct tm *gmtime_impl(const int32_t *t) { time_t v = t ? *t : 0; return gmtime(&v); }
struct tm *localtime_r_impl(const int32_t *t, struct tm *out) { time_t v = t ? *t : 0; return localtime_r(&v, out); }
struct tm *gmtime_r_impl(const int32_t *t, struct tm *out) { time_t v = t ? *t : 0; return gmtime_r(&v, out); }
double difftime_impl(int32_t a, int32_t b) { return (double)a - (double)b; }
int32_t time_impl(int32_t *t) { int32_t v = (int32_t)time(NULL); if (t) *t = v; return v; }

int nanosleep_impl(const b_timespec *req, b_timespec *rem) {
	uint64_t us = (uint64_t)(uint32_t)req->tv_sec * 1000000ULL + (uint32_t)req->tv_nsec / 1000;
	if (us) sceKernelDelayThread(us > 0x7FFFFFFF ? 0x7FFFFFFF : (SceUInt)us);
	if (rem) { rem->tv_sec = 0; rem->tv_nsec = 0; }
	return 0;
}
int usleep_impl(unsigned int us) { sceKernelDelayThread(us); return 0; }
int sched_yield_impl(void) { sceKernelDelayThread(0); return 0; }

long sysconf_impl(int name) {
	switch (name) {
	case 0x27: case 0x28: return 4096;   /* _SC_PAGESIZE / _SC_PAGE_SIZE */
	case 0x60: case 0x61: return 3;      /* _SC_NPROCESSORS_CONF / ONLN */
	case 0x06: return 100;               /* _SC_CLK_TCK */
	default: return 0;
	}
}

int syscall_impl(int n, ...) {
	if (n == 224) return sceKernelGetThreadId(); /* gettid */
	errno = ENOSYS;
	return -1;
}

unsigned long getauxval_impl(unsigned long t) { (void)t; return 0; }

int __system_property_get_impl(const char *name, char *value) {
	const char *v = "";
	if (!strcmp(name, "ro.build.version.sdk")) v = "19";
	else if (!strcmp(name, "ro.build.version.release")) v = "4.4.2";
	/* Report a Galaxy S2: the game picks a medium/low quality profile for it */
	else if (!strcmp(name, "ro.product.model")) v = "GT-I9100";
	else if (!strcmp(name, "ro.product.manufacturer")) v = "samsung";
	else if (!strcmp(name, "ro.product.brand")) v = "samsung";
	else if (!strcmp(name, "ro.product.device")) v = "GT-I9100";
	else if (!strcmp(name, "ro.product.name")) v = "GT-I9100";
	else if (!strcmp(name, "ro.board.platform")) v = "exynos4";
	strcpy(value, v);
	return strlen(v);
}

char *setlocale_impl(int c, const char *l) { (void)c; (void)l; return "C"; }

int fnmatch_impl(const char *pat, const char *str, int flags) {
	(void)flags;
	if (!*pat) return *str ? 1 : 0;
	if (*pat == '*') {
		for (const char *s = str; ; s++) {
			if (!fnmatch_impl(pat + 1, s, 0)) return 0;
			if (!*s) return 1;
		}
	}
	if (!*str) return 1;
	if (*pat == '?' || *pat == *str) return fnmatch_impl(pat + 1, str + 1, 0);
	return 1;
}

char *getcwd_impl(char *buf, size_t size) {
	if (!buf) buf = malloc(size ? size : 256);
	strncpy(buf, DATA_PATH, size ? size : 256);
	return buf;
}

int gethostname_impl(char *n, size_t l) { strncpy(n, "vita", l); return 0; }

typedef struct { char s[6][65]; } bionic_utsname;
int uname_impl(bionic_utsname *u) {
	memset(u, 0, sizeof(*u));
	strcpy(u->s[0], "Linux"); strcpy(u->s[1], "vita"); strcpy(u->s[2], "3.4.0");
	strcpy(u->s[3], "#1"); strcpy(u->s[4], "armv7l");
	return 0;
}

int sysinfo_impl(void *info) {
	memset(info, 0, 64);
	((unsigned long *)info)[1] = 0;            /* loads */
	((unsigned long *)info)[4] = 256 << 20;    /* totalram */
	((unsigned long *)info)[5] = 128 << 20;    /* freeram */
	return 0;
}

int statfs_impl(const char *path, void *buf) {
	(void)path;
	memset(buf, 0, 84);
	unsigned long *b = (unsigned long *)buf;
	b[1] = 4096;           /* f_bsize */
	b[2] = 1024 * 1024;    /* f_blocks (4 GB) */
	b[4] = 512 * 1024;     /* f_bfree */
	b[6] = 512 * 1024;     /* f_bavail */
	return 0;
}

int getrlimit_impl(int r, unsigned long *rl) { (void)r; rl[0] = rl[1] = 0x7fffffff; return 0; }

/* stubs */
int ret0(void) { return 0; }
int ret1(void) { return 1; }
int retm1(void) { errno = ENOSYS; return -1; }
void *retnull(void) { return NULL; }
void noop(void) {}

/* -------------------------------------------------------------- dl* -- */

extern so_default_dynlib default_dynlib[];
extern int default_dynlib_count;
extern so_module *loaded_modules[];
extern int loaded_modules_count;

void *dlopen_impl(const char *f, int m) { (void)m; L("dlopen(%s)", f ? f : "NULL"); return (void *)0xD10D10; }
int dlclose_impl(void *h) { (void)h; return 0; }
char *dlerror_impl(void) { return NULL; }
void *dlsym_impl(void *h, const char *sym) {
	(void)h;
	for (int i = 0; i < default_dynlib_count; i++)
		if (!strcmp(default_dynlib[i].symbol, sym))
			return (void *)default_dynlib[i].func;
	for (int i = 0; i < loaded_modules_count; i++) {
		uintptr_t a = so_symbol(loaded_modules[i], sym);
		if (a) return (void *)a;
	}
	void *gl = vglGetProcAddress(sym);
	if (!gl) L("dlsym: no encontrado %s", sym);
	return gl;
}

/* C++ exception unwinding: locate .ARM.exidx of the module containing pc */
uintptr_t __gnu_Unwind_Find_exidx_impl(uintptr_t pc, int *pcount) {
	for (int i = 0; i < loaded_modules_count; i++) {
		so_module *m = loaded_modules[i];
		if (pc >= m->text_base && pc < m->text_base + m->text_size) {
			*pcount = m->exidx_size / 8;
			return m->exidx_base;
		}
	}
	*pcount = 0;
	return 0;
}

/* ------------------------------------------------------------- log -- */

int __android_log_print_impl(int prio, const char *tag, const char *fmt, ...) {
	char buf[1024];
	va_list ap; va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	(void)prio;
	L("[%s] %s", tag ? tag : "?", buf);
	return 0;
}
int __android_log_write_impl(int prio, const char *tag, const char *msg) {
	(void)prio;
	L("[%s] %s", tag ? tag : "?", msg ? msg : "");
	return 0;
}
void __android_log_assert_impl(const char *cond, const char *tag, const char *fmt, ...) {
	char buf[1024] = "";
	if (fmt) { va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap); }
	L("[%s] ASSERT %s: %s", tag ? tag : "?", cond ? cond : "", buf);
}

/* ---------------------------------------------------------- assets -- */

typedef struct {
	char path[512];
	int fd;
	size_t size;
	void *buf;
	SceUID blk;   /* >0: buf lives in its own memory block, outside the newlib heap */
	int shared;   /* >0: index+1 in asset_shared[], the buffer belongs to that entry */
} AAsset;
/* Buffers of big assets are shared by path */
#define SHARE_MIN (1024 * 1024)
#define SHARE_MAX 16
static struct { char path[512]; size_t size; void *buf; SceUID blk; int refs, ready; } asset_shared[SHARE_MAX];
static SceUID share_lock = -1;

typedef struct {
	DIR *dir;
	char name[256];
} AAssetDir;

static void asset_path(char *out, size_t n, const char *name) {
	while (name[0] == '/') name++;
	snprintf(out, n, "%s/%s", ASSETS_PATH, name);
}

void *AAssetManager_fromJava_impl(void *env, void *obj) { (void)env; (void)obj; return (void *)0xA55E7; }

/* The game keeps asking for assets that do not exist: remember the misses */
#define MISS_MAX 1024
static unsigned miss_hash[MISS_MAX];
static int miss_count = 0;
static pthread_mutex_t miss_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned name_hash(const char *s) {
	unsigned h = 2166136261u;
	while (*s) { h ^= (unsigned char)*s++; h *= 16777619u; }
	return h ? h : 1;
}
static int miss_known(unsigned h) {
	for (int i = 0; i < miss_count; i++) if (miss_hash[i] == h) return 1;
	return 0;
}
static AAsset *asset_open_inner(void *mgr, const char *name, int mode);
AAsset *AAssetManager_open_impl(void *mgr, const char *name, int mode) {
	IOP_T0;
	AAsset *a = asset_open_inner(mgr, name, mode);
	iop_add(3, iop_t0, name);
	return a;
}
static AAsset *asset_open_inner(void *mgr, const char *name, int mode) {
	(void)mgr; (void)mode;
	unsigned h = name_hash(name);
	pthread_mutex_lock(&miss_lock);
	int known = miss_known(h);
	pthread_mutex_unlock(&miss_lock);
	if (known) return NULL;
	char p[512];
	asset_path(p, sizeof(p), name);
	int fd = open(p, O_RDONLY);
	if (fd < 0) {
		SceIoStat st;
		if (sceIoGetstat(p, &st) >= 0) { fd_report("asset", p); return NULL; } /* exists: out of descriptors, do not remember */
		pthread_mutex_lock(&miss_lock);
		if (!miss_known(h) && miss_count < MISS_MAX) miss_hash[miss_count++] = h;
		pthread_mutex_unlock(&miss_lock);
		L("asset no encontrado: %s", name);
		return NULL;
	}
	fd_path_set(fd, p);
	AAsset *a = calloc(1, sizeof(AAsset));
	strncpy(a->path, p, sizeof(a->path) - 1);
	a->fd = fd;
	a->size = lseek(fd, 0, SEEK_END);
	lseek(fd, 0, SEEK_SET);
	return a;
}
static int biga_free(void *p);
void AAsset_close_impl(AAsset *a) {
	if (!a) return;
	if (a->fd >= 0) { abgo_fd_closed(a->fd); close(a->fd); }
	if (a->shared) {
		int i = a->shared - 1, last;
		sceKernelLockMutex(share_lock, 1, NULL);
		last = --asset_shared[i].refs == 0;
		if (last) { a->buf = asset_shared[i].buf; a->blk = asset_shared[i].blk; asset_shared[i].buf = NULL; asset_shared[i].path[0] = 0; }
		sceKernelUnlockMutex(share_lock, 1);
		if (!last) { free(a); return; }
	}
	if (a->blk > 0) sceKernelFreeMemBlock(a->blk); else if (a->buf && !vmap_free(a->buf) && !biga_free(a->buf)) free(a->buf);
	free(a);
}
/* Area reserved at startup for big assets, to avoid heap fragmentation */
#define BIGA_SIZE (72u * 1024 * 1024)   /* localisation 23 + effects 17 + models, shaders, music and two 8 MB screen atlases (measured ~73 MB together) */
#define BIGA_MIN (1u * 1024 * 1024)
#define BIGA_MAX 32
static uint8_t *biga = NULL;
static struct { uint32_t off, len; } biga_used[BIGA_MAX];
static SceUID biga_lock = -1;
void big_asset_area_init(void) {
	if (biga) return;
	biga = memalign(64, BIGA_SIZE);
	biga_lock = sceKernelCreateMutex("abgo_biga", 0, 0, NULL);
	L(biga ? "area para assets grandes: %u KB reservados" : "area para assets grandes: no se pudo reservar (%u KB)", BIGA_SIZE / 1024);
}
static void *biga_alloc(size_t len) {
	if (!biga || len < BIGA_MIN || len > BIGA_SIZE) return NULL;
	len = (len + 63) & ~63u;
	sceKernelLockMutex(biga_lock, 1, NULL);
	uint32_t off = 0;
	for (;;) {
		int moved = 0;
		for (int i = 0; i < BIGA_MAX; i++)
			if (biga_used[i].len && off < biga_used[i].off + biga_used[i].len && biga_used[i].off < off + len) { off = biga_used[i].off + biga_used[i].len; moved = 1; }
		if (!moved) break;
	}
	void *r = NULL;
	if (off + len <= BIGA_SIZE)
		for (int i = 0; i < BIGA_MAX; i++)
			if (!biga_used[i].len) { biga_used[i].off = off; biga_used[i].len = len; r = biga + off; break; }
	sceKernelUnlockMutex(biga_lock, 1);
	return r;
}
static int biga_free(void *p) {
	if (!biga || (uint8_t *)p < biga || (uint8_t *)p >= biga + BIGA_SIZE) return 0;
	sceKernelLockMutex(biga_lock, 1, NULL);
	for (int i = 0; i < BIGA_MAX; i++)
		if (biga_used[i].len && biga + biga_used[i].off == (uint8_t *)p) { biga_used[i].len = 0; break; }
	sceKernelUnlockMutex(biga_lock, 1);
	return 1;
}

static const void *asset_load(AAsset *a);
static void asset_log_shared(void) {
	for (int i = 0; i < SHARE_MAX; i++)
		if (asset_shared[i].refs) L("  en memoria: %s (%u KB, %d usos)", asset_shared[i].path, (unsigned)(asset_shared[i].size / 1024), asset_shared[i].refs);
}
const void *AAsset_getBuffer_impl(AAsset *a) {
	if (!a) return NULL;
	if (a->buf || a->size < SHARE_MIN) return asset_load(a);
	if (share_lock < 0) share_lock = sceKernelCreateMutex("abgo_share", 0, 0, NULL);
	sceKernelLockMutex(share_lock, 1, NULL);
	for (int i = 0; i < SHARE_MAX; i++)
		if (asset_shared[i].refs && asset_shared[i].size == a->size && !strcmp(asset_shared[i].path, a->path)) {
			asset_shared[i].refs++;
			a->shared = i + 1;
			sceKernelUnlockMutex(share_lock, 1);
			while (!asset_shared[i].ready) sceKernelDelayThread(1000);   /* another thread is still reading it */
			if (!asset_shared[i].buf) return NULL;   /* that read failed */
			a->buf = asset_shared[i].buf;
			return a->buf;
		}
	int slot = -1;
	for (int i = 0; i < SHARE_MAX && slot < 0; i++) if (!asset_shared[i].refs) slot = i;
	if (slot >= 0) {
		strcpy(asset_shared[slot].path, a->path); asset_shared[slot].size = a->size;
		asset_shared[slot].buf = NULL; asset_shared[slot].blk = 0; asset_shared[slot].refs = 1; asset_shared[slot].ready = 0;
		a->shared = slot + 1;
	}
	sceKernelUnlockMutex(share_lock, 1);
	const void *r = asset_load(a);
	if (!r) { sceKernelLockMutex(share_lock, 1, NULL); L("archivos grandes en memoria:"); asset_log_shared(); sceKernelUnlockMutex(share_lock, 1); }
	if (slot >= 0) {
		/* the entry owns the buffer from now on */
		asset_shared[slot].buf = a->buf; asset_shared[slot].blk = a->blk; a->blk = 0;
		asset_shared[slot].ready = 1;
	}
	return r;
}
static const void *asset_load(AAsset *a) {
	if (!a->buf) {
		/* room for whole 4 KB blocks: the last read asks for a full block too */
		size_t cap = (a->size + 4096) & ~(size_t)4095;
		a->buf = biga_alloc(cap);
		if (!a->buf) a->buf = memalign(64, cap);
		/* No heap block that large: use a memblock while enough system memory stays free */
		if (!a->buf && a->size >= 1024 * 1024) {
			SceKernelFreeMemorySizeInfo fm = { .size = sizeof(fm) };
			sceKernelGetFreeMemorySize(&fm);
			if (fm.size_user > a->size + 24 * 1024 * 1024) {
				SceUID b = sceKernelAllocMemBlock("asset", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, (cap + 0xFFF) & ~0xFFF, NULL);
				if (b > 0 && sceKernelGetMemBlockBase(b, &a->buf) >= 0) { a->blk = b; L("asset %s: heap sin hueco, va en bloque propio", a->path); }
				else { if (b > 0) sceKernelFreeMemBlock(b); a->buf = NULL; }
			}
		}
		if (!a->buf) { L("sin memoria para asset %s (%u bytes)", a->path, (unsigned)a->size); return NULL; }
		/* Read in 256 KB pieces with a handle of its own */
		size_t got = 0;
		uint64_t ta = sceKernelGetProcessTimeWide();
		SceUID uid = sceIoOpen(a->path, SCE_O_RDONLY, 0);
		if (uid >= 0) {
			while (got < a->size) {
				/* Always ask for whole 4 KB blocks */
				size_t want = (a->size - got + 4095) & ~(size_t)4095;
				if (want > 256 * 1024) want = 256 * 1024;
				uint64_t t0 = sceKernelGetProcessTimeWide();
				int r = sceIoPread(uid, (char *)a->buf + got, want, got);
				uint64_t dt = sceKernelGetProcessTimeWide() - t0;
				if (dt > 1000000) L("lectura lenta: %s %u KB en %u ms (pos %u KB)", a->path, (unsigned)(want / 1024), (unsigned)(dt / 1000), (unsigned)(got / 1024));
				if (r <= 0) { L("lectura fallida: %s pos %u (0x%X)", a->path, (unsigned)got, r); break; }
				got += r;
			}
			sceIoClose(uid);
		} else if (a->fd < 0) {
			L("asset %s: no se pudo abrir (0x%X)", a->path, uid);
		} else {
			lseek(a->fd, 0, SEEK_SET);
			while (got < a->size) {
				int r = read(a->fd, (char *)a->buf + got, a->size - got);
				if (r <= 0) break;
				got += r;
			}
		}
		((char *)a->buf)[a->size] = 0;
		asset_read_us += sceKernelGetProcessTimeWide() - ta;
	}
	return a->buf;
}
long AAsset_getLength_impl(AAsset *a) { return a ? (long)a->size : 0; }
long long AAsset_getLength64_impl(AAsset *a) { return a ? (long long)a->size : 0; }
int AAsset_openFileDescriptor_impl(AAsset *a, long *start, long *length) {
	if (!a) return -1;
	int fd = open(a->path, O_RDONLY);
	if (fd >= 0) fd_path_set(fd, a->path);
	if (start) *start = 0;
	if (length) *length = a->size;
	return fd;
}

AAssetDir *AAssetManager_openDir_impl(void *mgr, const char *dir) {
	(void)mgr;
	char p[512];
	asset_path(p, sizeof(p), dir);
	DIR *d = opendir(p);
	if (!d) return NULL;
	AAssetDir *ad = calloc(1, sizeof(AAssetDir));
	ad->dir = d;
	return ad;
}
const char *AAssetDir_getNextFileName_impl(AAssetDir *ad) {
	if (!ad) return NULL;
	struct dirent *e;
	while ((e = readdir(ad->dir))) {
		if (!SCE_S_ISDIR(e->d_stat.st_mode)) {
			strncpy(ad->name, e->d_name, 255);
			return ad->name;
		}
	}
	return NULL;
}
void AAssetDir_close_impl(AAssetDir *ad) {
	if (!ad) return;
	closedir(ad->dir);
	free(ad);
}

int ANativeWindow_setBuffersGeometry_impl(void *w, int a, int b, int c) { (void)w; (void)a; (void)b; (void)c; return 0; }

/* ------------------------------------------------------------- EGL -- */

#define EGL_TRUE 1
int eglGetDisplay_impl(void *d) { (void)d; return 1; }
int eglInitialize_impl(void *d, int *maj, int *min) { (void)d; if (maj) *maj = 1; if (min) *min = 4; return EGL_TRUE; }
int eglChooseConfig_impl(void *d, const int *attr, void **cfg, int size, int *num) {
	(void)d; (void)attr;
	if (cfg && size > 0) cfg[0] = (void *)1;
	if (num) *num = 1;
	return EGL_TRUE;
}
int eglGetConfigAttrib_impl(void *d, void *cfg, int attr, int *val) {
	(void)d; (void)cfg;
	switch (attr) {
	case 0x3020: *val = 32; break;               /* BUFFER_SIZE */
	case 0x3021: case 0x3022: case 0x3023: case 0x3024: *val = 8; break; /* A,B,G,R */
	case 0x3025: *val = 24; break;               /* DEPTH */
	case 0x3026: *val = 8; break;                /* STENCIL */
	case 0x3031: case 0x3032: *val = 0; break;   /* SAMPLES / SAMPLE_BUFFERS */
	case 0x3040: *val = 4; break;                /* RENDERABLE_TYPE = ES2 */
	default: *val = 0; break;
	}
	return EGL_TRUE;
}
void *egl_handle(void) { return (void *)1; }
int eglQuerySurface_impl(void *d, void *s, int attr, int *val) {
	(void)d; (void)s;
	if (attr == 0x3057) *val = SCREEN_W;       /* EGL_WIDTH */
	else if (attr == 0x3056) *val = SCREEN_H;  /* EGL_HEIGHT */
	else *val = 0;
	return EGL_TRUE;
}
const char *eglQueryString_impl(void *d, int n) { (void)d; (void)n; return ""; }

/* glGetString(GL_EXTENSIONS) without OES_vertex_array_object (see below). */
const GLubyte *glGetString_impl(GLenum name) {
	const GLubyte *s = glGetString(name);
	if (name != GL_EXTENSIONS || !s)
		return s;
	static char *filtered = NULL;
	if (!filtered) {
		filtered = strdup((const char *)s);
		char *p;
		while ((p = strstr(filtered, "GL_OES_vertex_array_object"))) {
			size_t len = strlen("GL_OES_vertex_array_object");
			memmove(p, p + len, strlen(p + len) + 1);
		}
		L("GL_EXTENSIONS (sin VAOs): %.300s", filtered);
	}
	return (const GLubyte *)filtered;
}
/* Must return the wrappers, not raw vitaGL */
void *eglGetProcAddress_impl(const char *n) {
	static int logged = 0;
	for (int i = 0; i < default_dynlib_count; i++)
		if (!strcmp(default_dynlib[i].symbol, n))
			return (void *)default_dynlib[i].func;
	/* No VAO extension: each one costs GPU memory in vitaGL */
	if (strstr(n, "VertexArray")) {
		if (logged++ < 80) L("eglGetProcAddress(%s) -> oculto (sin VAOs)", n);
		return NULL;
	}
	/* buffer mapping goes through glwrap.c so its buffer/index tracking sees the data */
	{
		extern void *glMapBufferOES_w(), *glMapBufferRangeEXT_w(), *glFlushMappedBufferRangeEXT_w(), *glUnmapBufferOES_w();
		void *own = !strcmp(n, "glMapBufferOES") ? (void *)glMapBufferOES_w :
		            !strcmp(n, "glMapBufferRangeEXT") ? (void *)glMapBufferRangeEXT_w :
		            !strcmp(n, "glFlushMappedBufferRangeEXT") ? (void *)glFlushMappedBufferRangeEXT_w :
		            !strcmp(n, "glUnmapBufferOES") ? (void *)glUnmapBufferOES_w : NULL;
		if (own) {
			if (logged++ < 80) L("eglGetProcAddress(%s) -> propio (glwrap)", n);
			return own;
		}
	}
	void *p = vglGetProcAddress(n);
	if (logged++ < 80) L("eglGetProcAddress(%s) -> %s", n, p ? "vitaGL" : "NO DISPONIBLE");
	return p;
}

/* ------------------------------------------------------- network -- */

int net_fail(void) { errno = ENETDOWN; return -1; }

/* No network. Wait the timeout instead of failing at once, or the HTTP threads spin. */
static unsigned poll_calls = 0;
static void net_wait_ms(int ms) {
	if (ms < 0 || ms > 1000) ms = 1000;
	if (ms > 0) sceKernelDelayThread(ms * 1000);
}
int poll_impl(void *fds, unsigned nfds, int timeout) {
	struct { int fd; short events, revents; } *p = fds;
	for (unsigned i = 0; p && i < nfds; i++) p[i].revents = 0;
	
	net_wait_ms(timeout);
	return 0;
}
int select_impl(int n, void *r, void *w, void *e, void *tv) {
	int ms = -1;
	if (tv) { int32_t *t = tv; ms = t[0] * 1000 + t[1] / 1000; }
	
	net_wait_ms(ms);
	return 0;
}
int getaddrinfo_impl(const char *n, const char *s, const void *h, void **r) { (void)n; (void)s; (void)h; if (r) *r = NULL; return 4; /* EAI_FAIL */ }
void freeaddrinfo_impl(void *r) { (void)r; }

void android_shims_init(void) {
	/* created here: several loader threads may be the first to need them */
	if (vmap_lock < 0) vmap_lock = sceKernelCreateMutex("abgo_vmap", 0, 0, NULL);
	if (share_lock < 0) share_lock = sceKernelCreateMutex("abgo_share", 0, 0, NULL);
	init_ctype();
	memset(fake_sF, 0, sizeof(fake_sF));
}

#include <dirent.h>
DIR *opendir_impl(const char *path) { FIXP(path); return opendir(path); }
int rmdir_impl(const char *path) { FIXP(path); return rmdir(path); }

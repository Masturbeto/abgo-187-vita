/* vitaGL frees from its garbage collector thread while the render thread allocates, and
 * mspaces have no lock: add one. */
#include <stddef.h>
#include <psp2/kernel/threadmgr.h>

void *__real_sceClibMspaceMalloc(void *msp, size_t size);
void __real_sceClibMspaceFree(void *msp, void *ptr);
void *__real_sceClibMspaceCalloc(void *msp, size_t n, size_t size);
void *__real_sceClibMspaceMemalign(void *msp, size_t align, size_t size);
void *__real_sceClibMspaceRealloc(void *msp, void *ptr, size_t size);
size_t __real_sceClibMspaceMallocUsableSize(void *ptr);
int __real_sceClibMspaceMallocStats(void *msp, void *stats);

static SceKernelLwMutexWork ms_mtx __attribute__((aligned(8)));
static volatile int ms_ready = 0;

static inline void ms_lock(void) {
	if (!ms_ready) {   /* first use happens on the main thread during vglInit */
		sceKernelCreateLwMutex(&ms_mtx, "vgl mspace", 2 /* recursive */, 0, NULL);
		ms_ready = 1;
	}
	sceKernelLockLwMutex(&ms_mtx, 1, NULL);
}
static inline void ms_unlock(void) { sceKernelUnlockLwMutex(&ms_mtx, 1); }

void *__wrap_sceClibMspaceMalloc(void *msp, size_t size) { ms_lock(); void *r = __real_sceClibMspaceMalloc(msp, size); ms_unlock(); return r; }
void __wrap_sceClibMspaceFree(void *msp, void *ptr) { ms_lock(); __real_sceClibMspaceFree(msp, ptr); ms_unlock(); }
void *__wrap_sceClibMspaceCalloc(void *msp, size_t n, size_t size) { ms_lock(); void *r = __real_sceClibMspaceCalloc(msp, n, size); ms_unlock(); return r; }
void *__wrap_sceClibMspaceMemalign(void *msp, size_t align, size_t size) { ms_lock(); void *r = __real_sceClibMspaceMemalign(msp, align, size); ms_unlock(); return r; }
void *__wrap_sceClibMspaceRealloc(void *msp, void *ptr, size_t size) { ms_lock(); void *r = __real_sceClibMspaceRealloc(msp, ptr, size); ms_unlock(); return r; }
size_t __wrap_sceClibMspaceMallocUsableSize(void *ptr) { ms_lock(); size_t r = __real_sceClibMspaceMallocUsableSize(ptr); ms_unlock(); return r; }
int __wrap_sceClibMspaceMallocStats(void *msp, void *stats) { ms_lock(); int r = __real_sceClibMspaceMallocStats(msp, stats); ms_unlock(); return r; }

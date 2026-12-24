/* Linux kuser helpers */
#include <stdint.h>
#include <stddef.h>
#include "so_util.h"
#include "util.h"

/* ------------------------------------------------------ kuser helpers -- */
/* The kuser helpers (0xFFFF0FA0, 0xFFFF0FC0, 0xFFFF0F60) do not exist on the Vita: point
 * the game to these. */
static void kuser_memory_barrier(void) { __sync_synchronize(); }
/* returns 0 when *ptr was oldval and is now newval */
static int kuser_cmpxchg(int oldval, int newval, volatile int *ptr) {
	return __sync_bool_compare_and_swap(ptr, oldval, newval) ? 0 : 1;
}
static int kuser_cmpxchg64(const int64_t *oldval, const int64_t *newval, volatile int64_t *ptr) {
	return __sync_bool_compare_and_swap(ptr, *oldval, *newval) ? 0 : 1;
}
static int patch_range(uintptr_t base, size_t size) {
	int n = 0;
	for (uint32_t *w = (uint32_t *)base; (uintptr_t)(w + 1) <= base + size; w++) {
		uint32_t v = *w, r = 0;
		if (v == 0xFFFF0FA0) r = (uint32_t)(uintptr_t)&kuser_memory_barrier;
		else if (v == 0xFFFF0FC0) r = (uint32_t)(uintptr_t)&kuser_cmpxchg;
		else if (v == 0xFFFF0F60) r = (uint32_t)(uintptr_t)&kuser_cmpxchg64;
		if (r) { *w = r; n++; }
	}
	return n;
}
void na_patch_kuser(so_module *mod) {
	int n = patch_range(mod->text_base, mod->text_size);
	for (int i = 0; i < mod->n_data; i++) n += patch_range(mod->data_base[i], mod->data_size[i]);
	L("Parche: %d referencias a kuser helpers redirigidas", n);
}

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/clib.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "config.h"
#include "util.h"

static SceKernelLwMutexWork log_mutex __attribute__((aligned(8)));
static SceUID log_fd = -1;
static int log_ready = 0;

void log_init(void) {
	sceKernelCreateLwMutex(&log_mutex, "abgo_log", 0, 0, NULL);
	log_fd = sceIoOpen(LOG_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
	log_ready = 1;
}

void loader_logv(const char *fmt, va_list ap) {
	char buf[1024];
	int n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
	if (n < 0)
		return;
	if (n > (int)sizeof(buf) - 2)
		n = sizeof(buf) - 2;
	if (n == 0 || buf[n - 1] != '\n')
		buf[n++] = '\n';
	buf[n] = 0;
	sceClibPrintf("%s", buf);
	if (!log_ready || log_fd < 0)
		return;
	sceKernelLockLwMutex(&log_mutex, 1, NULL);
	sceIoWrite(log_fd, buf, n);
	sceKernelUnlockLwMutex(&log_mutex, 1);
}

void loader_log(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	loader_logv(fmt, ap);
	va_end(ap);
}

void fatal_error(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	loader_log("FATAL:");
	loader_logv(fmt, ap);
	va_end(ap);
	if (log_fd >= 0)
		sceIoClose(log_fd);
	sceKernelDelayThread(1000 * 1000);
	sceKernelExitProcess(0);
	while (1)
		sceKernelDelayThread(1000 * 1000);
}

int file_exists(const char *path) {
	SceIoStat st;
	return sceIoGetstat(path, &st) >= 0;
}

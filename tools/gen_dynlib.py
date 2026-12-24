import sys
# usage: gen_dynlib.py <imports.txt> <out.c> [187]
#   187: Angry Birds Go! 1.8.7 is a NativeActivity game; its EGL, pipe and
#   read/write/close calls must be real (src/nativeactivity.c), not stubs.
imports=[l.strip() for l in open(sys.argv[1]) if l.strip()]
V187 = len(sys.argv) > 3 and sys.argv[3] == '187'
M={}
impl=lambda n: n+'_impl'
NA_PREFIX=('AConfiguration_','AInputEvent_','AInputQueue_','AKeyEvent_','ALooper_','AMotionEvent_','ANativeActivity_',
           'ASensor','AndroidBitmap_')
NA_EGL=('eglCreateContext','eglCreateWindowSurface','eglGetCurrentContext','eglGetCurrentSurface','eglMakeCurrent',
        'eglBindAPI','eglTerminate','eglDestroyContext','eglDestroySurface','eglSurfaceAttrib','eglSwapInterval','eglSwapBuffers')
for n in imports:
    t=n
    if V187 and n.startswith(NA_PREFIX): t='na_'+n
    elif V187 and n in NA_EGL: t='na_'+n
    elif V187 and n in ('pipe','read','write','close','__srget','cacheflush','sched_get_priority_max','sched_get_priority_min','glGetTexParameteriv'): t='na_'+n
    elif V187 and n in ('dladdr','mprotect','sigaltstack'): t='ret0'
    # elif V187 and n in ('memcpy','memmove'): t=n+'_trace'   # main.c diagnostics (off)
    elif n.startswith(('AAsset','ANativeWindow_')) or n.startswith('__android_log_'): t=impl(n)
    elif n.startswith(('SL_IID_',)) or n=='slCreateEngine': t=n
    elif n in ('__aeabi_memcpy','__aeabi_memmove','__aeabi_memset','__assert2','__get_h_errno','__gnu_Unwind_Find_exidx',
               '__isinf','__system_property_get','__stack_chk_fail','access','clock_gettime','dlopen','dlclose','dlerror','dlsym',
               'fcntl','fopen','fprintf','vfprintf','printf','puts','putchar','fputs','fputc','putc','fwrite','fflush','fclose',
               'ferror','setvbuf','freopen','fgetc','getc','fgets','fread','fseek','ftell','gettimeofday','localtime','gmtime','localtime_r','gmtime_r','time','difftime','fstat','stat','fnmatch','getauxval','getcwd','gethostname',
               'getrlimit','lseek','lseek64','memrchr','mmap','munmap','mremap','msync','nanosleep','usleep','sched_yield','open',
               'readdir','readdir_r','setlocale','statfs','syscall','sysconf','sysinfo','uname','getaddrinfo','freeaddrinfo',
               'eglGetDisplay','eglInitialize','eglChooseConfig','eglGetConfigAttrib','eglQuerySurface','eglQueryString','eglGetProcAddress'):
        t=impl(n)
    elif n in ('poll','select','rename','remove','unlink','ftruncate','mkdir','opendir','rmdir'): t=impl(n)
    elif n=='sem_wait': t='b_sem_wait'
    elif n=='__mmap2': t='mmap2_impl'
    elif n=='sigsetjmp': t='setjmp'
    elif n=='siglongjmp': t='longjmp'
    elif n in ('writev','glCompressedTexSubImage2D','glRenderbufferStorage','glGetString','glShaderSource','glCompileShader','glGetShaderiv','glAttachShader','glBindAttribLocation','glLinkProgram','glDeleteProgram','glVertexAttribPointer','glDrawElements','glDrawArrays','glEnableVertexAttribArray','glDisableVertexAttribArray'): t=impl(n)
    elif n in ('glBindTexture','glTexImage2D','glCompressedTexImage2D','glTexSubImage2D','glTexParameteri','glTexParameterf',
               'glGenerateMipmap','glPixelStorei','glBindBuffer','glBufferData','glBufferSubData','glDeleteTextures','glDeleteBuffers','glGenTextures','glGenBuffers','glCopyTexImage2D','glFramebufferTexture2D','glBindFramebuffer','glClear'):
        t=n+'_w'   # glwrap.c: safe for the game's loader thread
    elif n=='glValidateProgram': t='noop'
    elif n=='eglGetConfigs': t='eglChooseConfig_impl'
    elif n in ('eglCreateContext','eglCreateWindowSurface','eglGetCurrentContext','eglGetCurrentSurface'): t='egl_handle'
    elif n in ('eglMakeCurrent','eglBindAPI','eglTerminate','eglDestroyContext','eglDestroySurface','eglSurfaceAttrib','eglSwapInterval','eglSwapBuffers'): t='ret1'
    elif n in ('__cxa_atexit','bsd_signal','sigaction','sigprocmask','sigwait','raise','kill','chdir','chmod','fchmod','fchown',
               'getuid','geteuid','getgid','getegid','setrlimit','utime','utimes','fsync','ftruncate','inet_pton','pathconf'): t='ret0'
    elif n in ('__cxa_finalize','__google_potentially_blocking_region_begin','__google_potentially_blocking_region_end','syslog'): t='noop'
    elif n in ('dup','dup2','pipe','fork','execv','execve','execvp','waitpid','ioctl','sendfile','flock','readlink','getnameinfo','inet_addr'): t='retm1'
    elif n in ('getpwuid','gethostbyaddr','gethostbyname','gethostbyname2','getprotobyname','getprotobynumber','inet_ntop'): t='retnull'
    elif n in ('accept','bind','connect','listen','recv','recvfrom','send','sendto','setsockopt','getsockopt','shutdown','socket',
               'socketpair','getpeername','getsockname','select','poll'): t='net_fail'
    elif n=='__page_size': t='__page_size'
    elif n=='__sF': t='fake_sF'
    elif n=='__stack_chk_guard': t='__stack_chk_guard'
    elif n=='_ctype_': t='fake_ctype_'
    elif n=='_tolower_tab_': t='fake_tolower_tab_'
    elif n=='_toupper_tab_': t='fake_toupper_tab_'
    elif n=='environ': t='fake_environ'
    elif n.startswith('pthread_') and n not in ('pthread_self','pthread_join','pthread_detach','pthread_exit','pthread_key_create',
               'pthread_key_delete','pthread_getspecific','pthread_setspecific'): t='b_'+n
    elif n in ('sem_init','sem_timedwait','sem_post','sem_destroy','sem_trywait','sem_getvalue'): t='b_'+n
    M[n]=t
targets=sorted(set(M.values()))
out=['/* Generado por tools/gen_dynlib.py: no editar a mano. */','#include <stdint.h>','#include "so_util.h","',
     ]
out=['/* Generado por tools/gen_dynlib.py - no editar a mano. */','#include <stdint.h>','#include "so_util.h"','']
for t in targets: out.append('extern void %s(void);'%t)
out.append('')
out.append('so_default_dynlib default_dynlib[] = {')
for n in imports: out.append('\t{ "%s", (uintptr_t)&%s },'%(n,M[n]))
out.append('};')
out.append('int default_dynlib_count = sizeof(default_dynlib) / sizeof(default_dynlib[0]);')
open(sys.argv[2],'w').write('\n'.join(out)+'\n')
print('entradas',len(imports),'destinos',len(targets))

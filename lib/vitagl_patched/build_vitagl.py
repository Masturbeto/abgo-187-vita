"""Builds libvitaGL.a without make (Windows/Git Bash). Usage:
   python -I build_vitagl.py <vitaGL dir> [EXTRA_DEFINE ...]"""
import os, sys, glob, subprocess
from concurrent.futures import ThreadPoolExecutor

root = sys.argv[1]
extra = ['-D' + d for d in sys.argv[2:]]
bin_dir = r'C:/vitasdk-softfp/bin'
cc = os.path.join(bin_dir, 'arm-vita-eabi-gcc.exe')
cxx = os.path.join(bin_dir, 'arm-vita-eabi-g++.exe')
ar = os.path.join(bin_dir, 'arm-vita-eabi-gcc-ar.exe')
cflags = ['-g', '-Wl,-q', '-O3', '-ffast-math', '-mtune=cortex-a9', '-mfpu=neon',
          '-Wno-incompatible-pointer-types', '-Wno-stringop-overflow', '-mfp16-format=ieee',
          '-DVGL_GIT_HASH="74c5a4a-abgo"', '-Isource', '-mfloat-abi=softfp'] + extra
srcs = []
for d in ('source', 'source/utils', 'source/utils/preprocessor'):
    srcs += glob.glob(os.path.join(root, d, '*.c')) + glob.glob(os.path.join(root, d, '*.cpp'))

def build(src):
    obj = os.path.splitext(src)[0] + '.o'
    if src.endswith('.cpp'):
        cmd = [cxx] + cflags + ['-fexceptions', '-std=gnu++11', '-Wno-write-strings', '-c', src, '-o', obj]
    else:
        cmd = [cc] + cflags + ['-c', src, '-o', obj]
    r = subprocess.run(cmd, cwd=root, capture_output=True, text=True)
    return src, obj, r.returncode, r.stderr

objs, failed = [], 0
with ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as ex:
    for src, obj, rc, err in ex.map(build, srcs):
        if rc:
            failed += 1
            print('FALLO', src)
            print(err[-2000:])
        else:
            objs.append(obj)
if failed:
    sys.exit(1)
lib = os.path.join(root, 'libvitaGL.a')
if os.path.exists(lib):
    os.remove(lib)
subprocess.run([ar, '-rc', lib] + objs, cwd=root, check=True)
print('OK', lib, len(objs), 'objetos')

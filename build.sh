#!/bin/bash
# Uso: ./build.sh  -> build/eboot.bin   (VitaSDK softfp)
set -e
cd "$(dirname "$0")"

export VITASDK="${VITASDK_SOFTFP:-C:/vitasdk-softfp}"
export PATH="$(cygpath -u "$VITASDK")/bin:$PATH"

CC=arm-vita-eabi-gcc
OUT=build
mkdir -p $OUT/obj

CFLAGS="-O2 -g -Wall -Wno-unused -fno-optimize-sibling-calls -mcpu=cortex-a9 -mfpu=neon -mthumb \
 -Isrc -Ilib/so_util -Ilib/FalsoJNI -DFALSOJNI_DEBUGLEVEL=3 $EXTRA"

SRCS="src/main.c src/util.c src/android.c src/pthr.c src/java.c src/glwrap.c src/installer.c src/mspace_lock.c \
 lib/so_util/so_util.c \
 lib/FalsoJNI/FalsoJNI.c lib/FalsoJNI/FalsoJNI_ImplBridge.c lib/FalsoJNI/FalsoJNI_Logger.c lib/FalsoJNI/converter.c \
 src/nativeactivity.c src/kuser.c"

OBJS=""
for s in $SRCS; do
	o="$OUT/obj/$(basename "${s%.c}").o"
	echo "CC $s"
	$CC $CFLAGS -c "$s" -o "$o"
	OBJS="$OBJS $o"
done
python tools/gen_dynlib.py tools/imports.txt $OUT/dynlib.c 187
$CC $CFLAGS -fno-builtin -w -c $OUT/dynlib.c -o $OUT/obj/dynlib.o
OBJS="$OBJS $OUT/obj/dynlib.o"

LIBS="-lvitaGL -lvitashark -lSceShaccCgExt -lmathneon -lOpenSLES -lsndfile -lvorbisenc -lvorbis -logg -lFLAC -lopus -lmp3lame -lmpg123 \
 -ltaihen_stub -lkubridge_stub -lSceShaccCg_stub -lSceKernelDmacMgr_stub -lSceGxm_stub -lSceDisplay_stub -lSceCtrl_stub \
 -lSceTouch_stub -lSceRtc_stub -lScePower_stub -lSceAppUtil_stub -lSceAppMgr_stub -lSceAudio_stub -lSceAudioIn_stub -lSceCommonDialog_stub \
 -lSceSysmodule_stub -lSceIme_stub -lSceMotion_stub -lSceRazorCapture_stub_weak -lSceLibKernel_stub -lSceVshBridge_stub \
 -lz -lm -lpthread -lc"

WRAP=""   # src/mspace_lock.c
for f in Malloc Free Calloc Memalign Realloc MallocUsableSize MallocStats; do WRAP="$WRAP -Wl,--wrap=sceClibMspace$f"; done

rm -f $OUT/abgo.velf $OUT/eboot.bin
link() { arm-vita-eabi-g++ -Wl,-q $WRAP -o $OUT/abgo.elf $OBJS $1 -Llib/vitagl_patched -Llib/opensles/libopensles $LIBS -lstdc++; }
link
# vita-elf-create falla si el codigo termina justo antes de un limite de 64 KB
read VADDR MEMSZ < <(arm-vita-eabi-readelf -lW $OUT/abgo.elf | awk '$1=="LOAD"{print $3, $6; exit}')
ROOM=$(( (0x10000 - ((VADDR + MEMSZ) & 0xFFFF)) & 0xFFFF ))
if [ $ROOM -lt 8192 ]; then
	echo "__attribute__((used, aligned(4))) const unsigned char abgo_link_pad[$(( ROOM + 8192 ))] = {1};" > $OUT/obj/pad.c
	$CC -c $OUT/obj/pad.c -o $OUT/obj/pad.o
	link $OUT/obj/pad.o
fi
vita-elf-create $OUT/abgo.elf $OUT/abgo.velf > /dev/null
vita-make-fself -c $OUT/abgo.velf $OUT/eboot.bin
echo "OK -> $OUT/eboot.bin"

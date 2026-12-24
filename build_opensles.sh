#!/bin/bash
# Compila OpenSL ES (frangarcj/opensles, version reciente) con hilos SCE nativos.
set -e
cd "$(dirname "$0")/lib/opensles/libopensles"
export VITASDK="${VITASDK_SOFTFP:-C:/vitasdk-softfp}"
export PATH="$(cygpath -u "$VITASDK")/bin:$PATH"
OBJS="threads OpenSLESUT MPH_to OpenSLES_IID classes devices trace locks sles sllog SndFile Vita IOutputMix IOutputMixExt sync IID_to_MPH ThreadPool C3DGroup CAudioPlayer CAudioRecorder CEngine COutputMix IBassBoost IBufferQueue IEffectSend IEngine IDynamicInterfaceManagement IEnvironmentalReverb IEqualizer IMuteSolo IObject IPlay IPlaybackRate IPrefetchStatus IPresetReverb IRecord ISeek IVirtualizer IVolume"
CFLAGS="-std=gnu17 -Wall -Wno-unused -O3 -I. -I../include -DUSE_OUTPUTMIXEXT -DUSE_SDL -DUSE_SNDFILE -DHAVE_SCE_THREADS -mcpu=cortex-a9 -mfpu=neon"
rm -f libOpenSLES.a
for o in $OBJS; do arm-vita-eabi-gcc $CFLAGS -c $o.c -o $o.o; done
arm-vita-eabi-ar -rc libOpenSLES.a $(for o in $OBJS; do echo $o.o; done)
echo "OK -> lib/opensles/libopensles/libOpenSLES.a"

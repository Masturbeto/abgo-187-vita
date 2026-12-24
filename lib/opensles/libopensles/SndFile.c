#include <unistd.h>
/*
 * Copyright (C) 2010 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/** \brief libsndfile integration */

#include "sles_allinclusive.h"
#include <strings.h>
#include <mpg123.h>
#include <stdio.h>

extern void loader_log(const char *fmt, ...);
extern int _opensles_user_freq __attribute__((weak));

/* ---- abgo-vita: the file behind a player ----
 * MP3 goes straight to mpg123: libsndfile scans the whole file when opening it
 * (several seconds for a 6 MB song on the memory card). */
static int mp3_io_read(void *h, void *dst, size_t n, size_t *got)
{
    *got = fread(dst, 1, n, (FILE *) h);
    return ferror((FILE *) h) ? -1 : 0;
}
static int64_t mp3_io_seek(void *h, int64_t off, int whence)
{
    if (fseek((FILE *) h, (long) off, whence) != 0) return -1;
    return ftell((FILE *) h);
}
static void mp3_io_close(void *h)
{
    fclose((FILE *) h);
}

/* samples (not frames) read, 0 at the end or on error */
static long file_read(struct SndFile *this, short *dst, SLuint32 samples)
{
    if (NULL == this->mMpg) {
        return (long) sf_read_short(this->mSNDFILE, dst, (sf_count_t) samples);
    }
    for (;;) {
        size_t done = 0;
        int r = mpg123_read((mpg123_handle *) this->mMpg, dst, samples * sizeof(short), &done);
        if (done > 0) return (long) (done / sizeof(short));
        if (MPG123_NEW_FORMAT == r) continue;
        return 0;
    }
}
static long long file_seek(struct SndFile *this, long long frame)
{
    if (NULL == this->mMpg) {
        return (long long) sf_seek(this->mSNDFILE, (sf_count_t) frame, SEEK_SET);
    }
    return (long long) mpg123_seek64((mpg123_handle *) this->mMpg, frame, SEEK_SET);
}
static void file_close(struct SndFile *this)
{
    if (NULL != this->mMpg) {
        mpg123_close((mpg123_handle *) this->mMpg);
        mpg123_delete((mpg123_handle *) this->mMpg);
    } else if (NULL != this->mSNDFILE) {
        sf_close(this->mSNDFILE);
    }
    this->mMpg = NULL;
    this->mSNDFILE = NULL;
    free(this->mBuffer);
    this->mBuffer = NULL;
}
static int mp3_open(struct SndFile *this, const char *path)
{
    static int ready = 0;
    if (!ready) {
        if (MPG123_OK != mpg123_init()) return 0;
        ready = 1;
    }
    FILE *f = fopen(path, "rb");
    if (NULL == f) return 0;
    setvbuf(f, NULL, _IOFBF, 64 * 1024);
    mpg123_handle *mh = mpg123_new(NULL, NULL);
    long rate = 0;
    int channels = 0, enc = 0;
    if (NULL == mh) {
        fclose(f);
        return 0;
    }
    mpg123_param2(mh, MPG123_ADD_FLAGS, MPG123_QUIET, 0.0);
    if (MPG123_OK != mpg123_reader64(mh, mp3_io_read, mp3_io_seek, mp3_io_close)) {
        fclose(f);
        mpg123_delete(mh);
        return 0;
    }
    if (MPG123_OK != mpg123_open_handle64(mh, f) ||    /* from here on mpg123 closes f */
            MPG123_OK != mpg123_getformat(mh, &rate, &channels, &enc) ||
            MPG123_OK != mpg123_format_none(mh) ||
            MPG123_OK != mpg123_format(mh, rate, channels, MPG123_ENC_SIGNED_16)) {
        loader_log("audio: mpg123 no abre %s: %s", path, mpg123_strerror(mh));
        mpg123_close(mh);
        mpg123_delete(mh);
        return 0;
    }
    int64_t frames = mpg123_length64(mh);    /* from the header or the file size: no scan */
    this->mSfInfo.samplerate = (int) rate;
    this->mSfInfo.channels = channels;
    this->mSfInfo.frames = frames > 0 ? frames : 0;
    this->mMpg = mh;
    this->mSNDFILE = (SNDFILE *) mh;
    return 1;
}
static int is_mp3_name(const char *path)
{
    size_t l = strlen(path);
    return l > 4 && 0 == strcasecmp(path + l - 4, ".mp3");
}



static SLpermille sndfile_compute_fill_level(SLuint32 queuedBufferCount, SLuint16 totalBuffers)
{
    if ((0 == totalBuffers) || (0 == queuedBufferCount)) {
        return 0;
    }
    if (queuedBufferCount >= totalBuffers) {
        return 1000;
    }
    return (SLpermille) ((queuedBufferCount * 1000) / totalBuffers);
}


static void sndfile_update_prefetch_status(CAudioPlayer *audioPlayer, SLuint32 status)
{
    slPrefetchCallback callback = NULL;
    void *context = NULL;

    // abgo-vita: the interface has no object behind it unless the game asked for it
    if (NULL == audioPlayer->mPrefetchStatus.mThis) {
        return;
    }
    interface_lock_exclusive(&audioPlayer->mPrefetchStatus);
    if (audioPlayer->mPrefetchStatus.mStatus != status) {
        audioPlayer->mPrefetchStatus.mStatus = status;
        if (audioPlayer->mPrefetchStatus.mCallbackEventsMask & SL_PREFETCHEVENT_STATUSCHANGE) {
            callback = audioPlayer->mPrefetchStatus.mCallback;
            context = audioPlayer->mPrefetchStatus.mContext;
        }
    }
    interface_unlock_exclusive(&audioPlayer->mPrefetchStatus);

    if (NULL != callback) {
        (*callback)(&audioPlayer->mPrefetchStatus.mItf, context, SL_PREFETCHEVENT_STATUSCHANGE);
    }
}


static void sndfile_update_prefetch_fill_level(CAudioPlayer *audioPlayer, SLpermille level)
{
    slPrefetchCallback callback = NULL;
    void *context = NULL;

    // abgo-vita: the interface has no object behind it unless the game asked for it
    if (NULL == audioPlayer->mPrefetchStatus.mThis) {
        return;
    }
    interface_lock_exclusive(&audioPlayer->mPrefetchStatus);
    SLpermille oldLevel = audioPlayer->mPrefetchStatus.mLevel;
    SLpermille updatePeriod = audioPlayer->mPrefetchStatus.mFillUpdatePeriod;
    audioPlayer->mPrefetchStatus.mLevel = level;
    if ((oldLevel != level) &&
            (audioPlayer->mPrefetchStatus.mCallbackEventsMask & SL_PREFETCHEVENT_FILLLEVELCHANGE)) {
        SLpermille delta = (oldLevel > level) ? (oldLevel - level) : (level - oldLevel);
        if ((delta >= updatePeriod) || (0 == oldLevel) || (0 == level) ||
                (1000 == oldLevel) || (1000 == level)) {
            callback = audioPlayer->mPrefetchStatus.mCallback;
            context = audioPlayer->mPrefetchStatus.mContext;
        }
    }
    interface_unlock_exclusive(&audioPlayer->mPrefetchStatus);

    if (NULL != callback) {
        (*callback)(&audioPlayer->mPrefetchStatus.mItf, context,
            SL_PREFETCHEVENT_FILLLEVELCHANGE);
    }
}


void audioPlayerRefillBuffers(CAudioPlayer *audioPlayer)
{
    struct SndFile *this = &audioPlayer->mSndFile;

    if (NULL == this->mSNDFILE) {
        return;
    }

    for (;;) {
        object_lock_exclusive(&audioPlayer->mObject);
        SLuint32 queuedBufferCount = audioPlayer->mBufferQueue.mState.count;
        SLuint16 totalBuffers = audioPlayer->mBufferQueue.mNumBuffers;
        SLuint32 state = audioPlayer->mPlay.mState;
        object_unlock_exclusive(&audioPlayer->mObject);

        sndfile_update_prefetch_fill_level(audioPlayer,
            sndfile_compute_fill_level(queuedBufferCount, totalBuffers));

        if (((SL_PLAYSTATE_PLAYING != state) && (SL_PLAYSTATE_PAUSED != state)) ||
            (queuedBufferCount >= totalBuffers)) {
            return;
        }

        sles_mutex_lock(&this->mMutex);
        if (this->mEOF) {
            sles_mutex_unlock(&this->mMutex);
            return;
        }

        short *pBuffer = &this->mBuffer[this->mWhich * SndFile_BUFSIZE];
        if (++this->mWhich >= SndFile_QUEUE + 2) {
            this->mWhich = 0;
        }

        /* fill the buffer, going back to the start of a looped file without a gap */
        SLuint32 count = 0;
        int rewound = 0;
        while (count < SndFile_BUFSIZE) {
            long got = file_read(this, pBuffer + count, SndFile_BUFSIZE - count);
            if (got > 0) {
                count += got;
                rewound = 0;
            } else if (audioPlayer->mSeek.mLoopEnabled && !rewound && 0 <= file_seek(this, 0)) {
                rewound = 1;    // a second empty read in a row ends it
            } else {
                break;
            }
        }
        if (0 == count) {
            /* nothing left: the mixer reports the end once the queue has played */
            this->mEOF = SL_BOOLEAN_TRUE;
            sles_mutex_unlock(&this->mMutex);
            return;
        }
        sles_mutex_unlock(&this->mMutex);

        SLresult result = IBufferQueue_Enqueue(&audioPlayer->mBufferQueue.mItf, pBuffer,
            (SLuint32) (count * sizeof(short)));
        if (SL_RESULT_SUCCESS != result) {
            SL_LOGE("enqueue failed 0x%lx", result);
            return;
        }
        sndfile_update_prefetch_status(audioPlayer, SL_PREFETCHSTATUS_SUFFICIENTDATA);
    }
}


/** \brief Called by SndFile.c:audioPlayerTransportUpdate after a play state change or seek,
 *  and by IOutputMixExt::FillBuffer after each buffer is consumed.
 */

void SndFile_Callback(SLBufferQueueItf caller, void *pContext)
{
    CAudioPlayer *thisAP = (CAudioPlayer *) pContext;
    SLboolean headAtMarker = SL_BOOLEAN_FALSE;
    SLboolean headAtNewPos = SL_BOOLEAN_FALSE;
    object_lock_exclusive(&thisAP->mObject);
    if (SL_PLAYSTATE_PLAYING != thisAP->mPlay.mState) {
        object_unlock_exclusive(&thisAP->mObject);
        return;
    }
    slPlayCallback callback = thisAP->mPlay.mCallback;
    void *context = thisAP->mPlay.mContext;
    SLuint32 queuedBufferCount = thisAP->mBufferQueue.mState.count;
    SLuint16 totalBuffers = thisAP->mBufferQueue.mNumBuffers;
    audioPlayerHandlePositionUpdate(thisAP, &headAtMarker, &headAtNewPos);
    object_unlock_exclusive_attributes(&thisAP->mObject, ATTR_SNDREFILL);
    sndfile_update_prefetch_fill_level(thisAP,
        sndfile_compute_fill_level(queuedBufferCount, totalBuffers));
    // callbacks are called with mutex unlocked
    if (NULL != callback) {
        if (headAtMarker) {
            (*callback)(&thisAP->mPlay.mItf, context, SL_PLAYEVENT_HEADATMARKER);
        }
        if (headAtNewPos) {
            (*callback)(&thisAP->mPlay.mItf, context, SL_PLAYEVENT_HEADATNEWPOS);
        }
    }
}


/** \brief Check whether the supplied libsndfile format is supported by us */

SLboolean SndFile_IsSupported(const SF_INFO *sfinfo)
{
    /* abgo-vita: anything libsndfile decodes (WAV, MP3, OGG, FLAC...), any rate;
     * sf_read_short gives 16-bit samples and the buffer queue converts rate and
     * channels to the mixer's format */
    if (sfinfo->samplerate < 4000 || sfinfo->samplerate > 96000) {
        return SL_BOOLEAN_FALSE;
    }
    switch (sfinfo->channels) {
    case 1:
    case 2:
        break;
    default:
        return SL_BOOLEAN_FALSE;
    }
    return SL_BOOLEAN_TRUE;
}


/** \brief Check whether the partially-constructed AudioPlayer is compatible with libsndfile */

SLresult SndFile_checkAudioPlayerSourceSink(CAudioPlayer *this)
{
    const SLDataSource *pAudioSrc = &this->mDataSource.u.mSource;
    SLuint32 locatorType = *(SLuint32 *)pAudioSrc->pLocator;
    SLuint32 formatType = *(SLuint32 *)pAudioSrc->pFormat;
    switch (locatorType) {
    case SL_DATALOCATOR_BUFFERQUEUE:
    case SL_DATALOCATOR_ANDROIDSIMPLEBUFFERQUEUE:
        break;
    case SL_DATALOCATOR_ANDROIDFD:
        {
        /* abgo-vita: the game streams music and MP3 effects from a file
         * descriptor; open the same file by path (the loader knows it) */
        extern const char *abgo_fd_path(int fd, long long offset, long long length) __attribute__((weak));
        SLDataLocator_AndroidFD *dl_fd = (SLDataLocator_AndroidFD *) pAudioSrc->pLocator;
        const char *path = abgo_fd_path ? abgo_fd_path((int) dl_fd->fd, dl_fd->offset, dl_fd->length) : NULL;
        if (NULL == path) {
            return SL_RESULT_CONTENT_UNSUPPORTED;
        }
        this->mSndFile.mPathname = (SLchar *) strdup(path);
        if (NULL == this->mSndFile.mPathname) {
            return SL_RESULT_MEMORY_FAILURE;
        }
        this->mSndFile.mOwnPath = SL_BOOLEAN_TRUE;
        this->mBufferQueue.mNumBuffers = SndFile_QUEUE;
        }
        break;
    case SL_DATALOCATOR_URI:
        {
        SLDataLocator_URI *dl_uri = (SLDataLocator_URI *) pAudioSrc->pLocator;
        SLchar *uri = dl_uri->URI;
        if (NULL == uri) {
            return SL_RESULT_PARAMETER_INVALID;
        }
        if (!strncmp((const char *) uri, "file:///", 8)) {
            uri += 8;
        }
        switch (formatType) {
        case SL_DATAFORMAT_MIME:    // MIME is validated centrally; only the URI matters here
            break;
        default:
            return SL_RESULT_CONTENT_UNSUPPORTED;
        }
        this->mSndFile.mPathname = uri;
        this->mBufferQueue.mNumBuffers = SndFile_QUEUE;
        }
        break;
    default:
        return SL_RESULT_CONTENT_UNSUPPORTED;
    }
    this->mSndFile.mWhich = 0;
    this->mSndFile.mSNDFILE = NULL;
    this->mSndFile.mMpg = NULL;
    this->mSndFile.mBuffer = NULL;
    // this->mSndFile.mMutex is initialized only when there is a valid mSNDFILE
    this->mSndFile.mEOF = SL_BOOLEAN_FALSE;

    return SL_RESULT_SUCCESS;
}


/** \brief Called with mutex unlocked for marker and position updates, and play state change */

void audioPlayerTransportUpdate(CAudioPlayer *audioPlayer)
{

    if (NULL != audioPlayer->mSndFile.mSNDFILE) {

        object_lock_exclusive(&audioPlayer->mObject);
        SLboolean empty = 0 == audioPlayer->mBufferQueue.mState.count;
        SLmillisecond pos = audioPlayer->mSeek.mPos;
        if (SL_TIME_UNKNOWN != pos) {
            audioPlayer->mSeek.mPos = SL_TIME_UNKNOWN;
            // trim seek position to the current known duration
            if (pos > audioPlayer->mPlay.mDuration) {
                pos = audioPlayer->mPlay.mDuration;
            }
            audioPlayer->mPlay.mPosition = pos;
            audioPlayer->mPlay.mLastSeekPosition = pos;
            audioPlayer->mPlay.mFramesSinceLastSeek = 0;
            // seek postpones the next head at new position callback
            audioPlayer->mPlay.mFramesSincePositionUpdate = 0;
            audioPlayer->mPlay.mHeadAtEnd = SL_BOOLEAN_FALSE;
            audioPlayer->mPlay.mHeadStalled = SL_BOOLEAN_FALSE;
            audioPlayer->mPlay.mMarkerReached = SL_BOOLEAN_FALSE;
        }
        object_unlock_exclusive(&audioPlayer->mObject);

        if (SL_TIME_UNKNOWN != pos) {
            SLboolean seekSucceeded = SL_BOOLEAN_FALSE;

            // discard any enqueued buffers for the old position (the mixer holds the
            // output mix while it reads them)
            COutputMix *mix = CAudioPlayer_GetOutputMix(audioPlayer);
            object_lock_exclusive(&mix->mObject);
            object_lock_exclusive(&audioPlayer->mObject);
            if (NULL != audioPlayer->mTrack) {
                audioPlayer->mTrack->mReader = NULL;
                audioPlayer->mTrack->mAvail = 0;
            }
            IBufferQueue_ReleaseArrayBuffers(&audioPlayer->mBufferQueue);
            audioPlayer->mBufferQueue.mFront = &audioPlayer->mBufferQueue.mArray[0];
            audioPlayer->mBufferQueue.mRear = &audioPlayer->mBufferQueue.mArray[0];
            audioPlayer->mBufferQueue.mState.count = 0;
            audioPlayer->mBufferQueue.mState.playIndex = 0;
            audioPlayer->mBufferQueue.mClearRequested = SL_BOOLEAN_FALSE;
            object_unlock_exclusive(&audioPlayer->mObject);
            object_unlock_exclusive(&mix->mObject);
            empty = SL_BOOLEAN_TRUE;
            sndfile_update_prefetch_fill_level(audioPlayer, 0);

            sles_mutex_lock(&audioPlayer->mSndFile.mMutex);
            long long seekResult = file_seek(&audioPlayer->mSndFile,
                ((long long) pos * audioPlayer->mSndFile.mSfInfo.samplerate) / 1000LL);
            if (seekResult >= 0) {
                audioPlayer->mSndFile.mEOF = SL_BOOLEAN_FALSE;
                audioPlayer->mSndFile.mWhich = 0;
                seekSucceeded = SL_BOOLEAN_TRUE;
            }
            sles_mutex_unlock(&audioPlayer->mSndFile.mMutex);

            if (!seekSucceeded) {
                SL_LOGE("sndfile seek failed for position %u ms", (unsigned) pos);
                sndfile_update_prefetch_status(audioPlayer, SL_PREFETCHSTATUS_UNDERFLOW);
                return;
            }

        }

        if (empty && ((SL_TIME_UNKNOWN != pos) ||
            (SL_PLAYSTATE_PLAYING == audioPlayer->mPlay.mState) ||
            (SL_PLAYSTATE_PAUSED == audioPlayer->mPlay.mState))) {
            audioPlayerRefillBuffers(audioPlayer);
        }

    }

}


/** \brief Called by CAudioPlayer_Realize */

SLresult SndFile_Realize(CAudioPlayer *this)
{
    struct SndFile *sf = &this->mSndFile;
    const char *path = (const char *) sf->mPathname;
    if (NULL == path) {
        return SL_RESULT_SUCCESS;
    }
    if (!is_mp3_name(path) || !mp3_open(sf, path)) {
        sf->mSfInfo.format = 0;
        sf->mSNDFILE = sf_open(path, SFM_READ, &sf->mSfInfo);
    }
    if (NULL == sf->mSNDFILE) {
        loader_log("audio: no se pudo abrir %s", path);
        return SL_RESULT_CONTENT_NOT_FOUND;
    }
    if (!SndFile_IsSupported(&sf->mSfInfo)) {
        loader_log("audio: formato no admitido en %s", path);
        file_close(sf);
        return SL_RESULT_CONTENT_UNSUPPORTED;
    }
    sf->mBuffer = malloc((SndFile_QUEUE + 2) * SndFile_BUFSIZE * sizeof(short));
    if (NULL == sf->mBuffer) {
        file_close(sf);
        return SL_RESULT_MEMORY_FAILURE;
    }
    int ok = sles_mutex_init(&sf->mMutex);
    if (ok != 0) {
        file_close(sf);
        return err_to_result(ok);
    }
    static unsigned opened = 0;
    if (opened++ < 40) {
        loader_log("audio: reproduciendo %s (%d Hz, %d canales, %s)", path, sf->mSfInfo.samplerate,
            sf->mSfInfo.channels, sf->mMpg ? "mpg123" : "libsndfile");
    }
    // File players need internal refill/position callbacks even when the public
    // BufferQueue interface is not exposed.
    this->mBufferQueue.mThis = &this->mObject;
    this->mBufferQueue.mCallback = SndFile_Callback;
    this->mBufferQueue.mContext = this;
    this->mBufferQueue.samplerate = sf->mSfInfo.samplerate * 1000;
    this->mBufferQueue.channels = sf->mSfInfo.channels;
    this->mBufferQueue.bps = 16;
    this->mPrefetchStatus.mStatus = SL_PREFETCHSTATUS_UNDERFLOW;
    this->mPrefetchStatus.mLevel = 0;
    this->mPlay.mDuration = sf->mSfInfo.frames > 0 ? (SLmillisecond) (((long long) sf->mSfInfo.frames *
        1000LL) / sf->mSfInfo.samplerate) : SL_TIME_UNKNOWN;
    // the mixer counts frames already converted to its own stereo format
    this->mNumChannels = 2;
    this->mSampleRateMilliHz = ((&_opensles_user_freq != NULL && _opensles_user_freq > 0) ?
        _opensles_user_freq : 44100) * 1000;
#ifdef USE_OUTPUTMIXEXT
    this->mPlay.mFrameUpdatePeriod = ((long long) this->mPlay.mPositionUpdatePeriod *
        (long long) this->mSampleRateMilliHz) / 1000000LL;
#endif
    return SL_RESULT_SUCCESS;
}


/** \brief Called by CAudioPlayer_Destroy */

void SndFile_Destroy(CAudioPlayer *this)
{
    /* abgo-vita: like Android, the player owns an fd source and closes it */
    if (this->mSndFile.mOwnPath && SL_DATALOCATOR_ANDROIDFD == this->mDataSource.mLocator.mLocatorType) {
        extern void abgo_fd_closed(int fd) __attribute__((weak));
        int fd = (int) this->mDataSource.mLocator.mFD.fd;
        if (fd >= 0) {
            if (abgo_fd_closed) abgo_fd_closed(fd);
            close(fd);
        }
    }
    if (this->mSndFile.mOwnPath && NULL != this->mSndFile.mPathname) {
        free(this->mSndFile.mPathname);
        this->mSndFile.mPathname = NULL;
        this->mSndFile.mOwnPath = SL_BOOLEAN_FALSE;
    }
    if (NULL != this->mSndFile.mSNDFILE) {
        file_close(&this->mSndFile);
        int ok;
        ok = sles_mutex_destroy(&this->mSndFile.mMutex);
        assert(0 == ok);
    }
}

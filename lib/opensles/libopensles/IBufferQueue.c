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

/* BufferQueue implementation */

#include "sles_allinclusive.h"


/** Determine the state of the audio player or audio recorder associated with a buffer queue.
 *  Note that PLAYSTATE and RECORDSTATE values are equivalent (where PLAYING == RECORDING).
 */

static SLuint32 getAssociatedState(IBufferQueue *this)
{
    SLuint32 state;
    switch (InterfaceToObjectID(this)) {
    case SL_OBJECTID_AUDIOPLAYER:
        state = ((CAudioPlayer *) this->mThis)->mPlay.mState;
        break;
    case SL_OBJECTID_AUDIORECORDER:
        state = ((CAudioRecorder *) this->mThis)->mRecord.mState;
        break;
    default:
        // unreachable, but just in case we will assume it is stopped
        assert(SL_BOOLEAN_FALSE);
        state = SL_PLAYSTATE_STOPPED;
        break;
    }
    return state;
}

void IBufferQueue_ReleaseArrayBuffers(IBufferQueue *this)
{
    if ((NULL == this) || (NULL == this->mArray)) {
        return;
    }

    for (unsigned i = 0; i < this->mNumBuffers + 1; ++i) {
        BufferHeader_release(&this->mArray[i]);
    }
}

SLresult IBufferQueue_Enqueue(SLBufferQueueItf self, const void *pBuffer, SLuint32 size)
{
    SL_ENTER_INTERFACE
    //SL_LOGV("IBufferQueue_Enqueue(%p, %p, %lu)", self, pBuffer, size);

    // Note that Enqueue while a Clear is pending is equivalent to Enqueue followed by Clear
    
    if (NULL == pBuffer || 0 == size) {
        result = SL_RESULT_PARAMETER_INVALID;
    } else {
        IBufferQueue *this = (IBufferQueue *) self;
        interface_lock_exclusive(this);
        BufferHeader *oldRear = this->mRear, *newRear;
        if ((newRear = oldRear + 1) == &this->mArray[this->mNumBuffers + 1]) {
            newRear = this->mArray;
        }
        if (newRear == this->mFront) {
            result = SL_RESULT_BUFFER_INSUFFICIENT;
        } else {
            /* abgo-vita: real sample-rate conversion (any rate, mono/stereo, 8/16 bit) */
            unsigned out_mhz = (unsigned)((&_opensles_user_freq!=NULL && _opensles_user_freq>0)?_opensles_user_freq:44100) * 1000u;
            unsigned in_mhz = this->samplerate ? this->samplerate : out_mhz;
            unsigned ch = this->channels == 1 ? 1 : 2;
            unsigned bytes = this->bps == 8 ? 1 : 2;
            unsigned in_frames = size / (ch * bytes);
            void *ownedBuffer = NULL;
            SLuint32 outSize = size;
            {
                /* log each distinct format once */
                static unsigned seen[16]; static int nseen = 0;
                unsigned key = in_mhz / 1000 * 8 + ch * 2 + (bytes - 1);
                int found = 0;
                for (int k = 0; k < nseen; k++) if (seen[k] == key) found = 1;
                if (!found && nseen < 16) { seen[nseen++] = key; extern void loader_log(const char *fmt, ...);
                    loader_log("audio: cola PCM %u Hz, %u canales, %u bits (salida %u Hz)", in_mhz/1000, ch, bytes*8, out_mhz/1000); }
            }
            if (in_mhz != out_mhz || ch != 2 || bytes != 2) {
                unsigned out_frames = (unsigned)(((unsigned long long)in_frames * out_mhz + in_mhz/2) / in_mhz);
                if (out_frames == 0) out_frames = 1;
                ownedBuffer = malloc(out_frames * 4);
                if (NULL == ownedBuffer) {
                    interface_unlock_exclusive(this);
                    result = SL_RESULT_RESOURCE_ERROR;
                    goto fail;
                }
                int16_t *dst = (int16_t *)ownedBuffer;
                /* step in 16.16 fixed point */
                unsigned long long step = ((unsigned long long)in_mhz << 16) / out_mhz;
                unsigned long long pos = 0;
                for (unsigned o = 0; o < out_frames; o++, pos += step) {
                    unsigned i0 = (unsigned)(pos >> 16);
                    unsigned fr = (unsigned)(pos & 0xFFFF);
                    if (i0 >= in_frames) { i0 = in_frames ? in_frames - 1 : 0; fr = 0; }
                    unsigned i1 = i0 + 1 < in_frames ? i0 + 1 : i0;
                    int l0, r0, l1, r1;
                    if (bytes == 2) {
                        const int16_t *src = (const int16_t *)pBuffer;
                        l0 = src[i0*ch]; r0 = src[i0*ch + ch - 1];
                        l1 = src[i1*ch]; r1 = src[i1*ch + ch - 1];
                    } else {
                        const uint8_t *src = (const uint8_t *)pBuffer;
                        l0 = ((int)src[i0*ch] - 0x80) << 8; r0 = ((int)src[i0*ch + ch - 1] - 0x80) << 8;
                        l1 = ((int)src[i1*ch] - 0x80) << 8; r1 = ((int)src[i1*ch + ch - 1] - 0x80) << 8;
                    }
                    dst[o*2]   = (int16_t)(l0 + (((l1 - l0) * (int)fr) >> 16));
                    dst[o*2+1] = (int16_t)(r0 + (((r1 - r0) * (int)fr) >> 16));
                }
                outSize = out_frames * 4;
                pBuffer = ownedBuffer;
            }
            assert(NULL == oldRear->mOwnedBuffer);
            oldRear->mBuffer = pBuffer;
            oldRear->mSize = outSize;
            oldRear->mOwnedBuffer = ownedBuffer;
            this->mRear = newRear;
            ++this->mState.count;
            if (SL_OBJECTID_AUDIOPLAYER == InterfaceToObjectID(this)) {
                CAudioPlayer *audioPlayer = (CAudioPlayer *) this->mThis;
                audioPlayer->mPlay.mHeadAtEnd = SL_BOOLEAN_FALSE;
                audioPlayer->mPlay.mHeadStalled = SL_BOOLEAN_FALSE;
            }
            result = SL_RESULT_SUCCESS;
        }
        // set enqueue attribute if state is PLAYING and the first buffer is enqueued
        interface_unlock_exclusive_attributes(this, ((SL_RESULT_SUCCESS == result) &&
            (1 == this->mState.count) && (SL_PLAYSTATE_PLAYING == getAssociatedState(this))) ?
            ATTR_ENQUEUE : ATTR_NONE);
    }
fail:
    SL_LEAVE_INTERFACE
}


#ifdef USE_OUTPUTMIXEXT
void IBufferQueue_ClearLocked(IBufferQueue *this)
{
    CAudioPlayer *player = (CAudioPlayer *)this->mThis;
    IBufferQueue_ReleaseArrayBuffers(this);
    this->mFront = this->mArray;
    this->mRear = this->mArray;
    this->mState.count = 0;
    this->mState.playIndex = 0;
    this->mClearRequested = SL_BOOLEAN_FALSE;
    if (player->mTrack != NULL) {
        player->mTrack->mReader = NULL;
        player->mTrack->mAvail = 0;
    }
    interface_cond_broadcast(this);
}
#endif

SLresult IBufferQueue_Clear(SLBufferQueueItf self)
{
    SL_ENTER_INTERFACE

    result = SL_RESULT_SUCCESS;
    IBufferQueue *this = (IBufferQueue *) self;
    interface_lock_exclusive(this);

#ifdef ANDROID
    if (SL_OBJECTID_AUDIOPLAYER == InterfaceToObjectID(this)) {
        CAudioPlayer *audioPlayer = (CAudioPlayer *) this->mThis;
        // flush associated audio player
        result = android_audioPlayer_bufferQueue_onClear(audioPlayer);
        if (SL_RESULT_SUCCESS == result) {
            IBufferQueue_ReleaseArrayBuffers(this);
            this->mFront = &this->mArray[0];
            this->mRear = &this->mArray[0];
            this->mState.count = 0;
            this->mState.playIndex = 0;
            this->mSizeConsumed = 0;
        }
    }
#endif

#ifdef USE_OUTPUTMIXEXT
    // abgo-vita: clear immediately, like Android does. Waiting for the mixer to
    // acknowledge deadlocks when the game holds its own audio lock here while
    // the mixer is inside the game's buffer-queue callback waiting for that lock.
    IBufferQueue_ClearLocked(this);
#endif

    interface_unlock_exclusive(this);

    SL_LEAVE_INTERFACE
}


static SLresult IBufferQueue_GetState(SLBufferQueueItf self, SLBufferQueueState *pState)
{
    SL_ENTER_INTERFACE

    // Note that GetState while a Clear is pending is equivalent to GetState before the Clear

    if (NULL == pState) {
        result = SL_RESULT_PARAMETER_INVALID;
    } else {
        IBufferQueue *this = (IBufferQueue *) self;
        SLBufferQueueState state;
        interface_lock_shared(this);
    #ifdef __cplusplus // Avoid aggregate assignment trouble seen in C++ builds.
        state.count = this->mState.count;
        state.playIndex = this->mState.playIndex;
#else
        state = this->mState;
#endif
        interface_unlock_shared(this);
        *pState = state;
        result = SL_RESULT_SUCCESS;
    }

    SL_LEAVE_INTERFACE
}


SLresult IBufferQueue_RegisterCallback(SLBufferQueueItf self,
    slBufferQueueCallback callback, void *pContext)
{
    SL_ENTER_INTERFACE

    IBufferQueue *this = (IBufferQueue *) self;
    interface_lock_exclusive(this);
    // verify pre-condition that media object is in the SL_PLAYSTATE_STOPPED state
    if (SL_PLAYSTATE_STOPPED == getAssociatedState(this)) {
        this->mCallback = callback;
        this->mContext = pContext;
        result = SL_RESULT_SUCCESS;
    } else {
        result = SL_RESULT_PRECONDITIONS_VIOLATED;
    }
    interface_unlock_exclusive(this);

    SL_LEAVE_INTERFACE
}


static const struct SLBufferQueueItf_ IBufferQueue_Itf = {
    IBufferQueue_Enqueue,
    IBufferQueue_Clear,
    IBufferQueue_GetState,
    IBufferQueue_RegisterCallback
};

void IBufferQueue_init(void *self)
{
    //SL_LOGV("IBufferQueue_init(%p) entering", self);
    IBufferQueue *this = (IBufferQueue *) self;
    this->mItf = &IBufferQueue_Itf;
    this->mState.count = 0;
    this->mState.playIndex = 0;
    this->mCallback = NULL;
    this->mContext = NULL;
    this->mNumBuffers = 0;
    this->mClearRequested = SL_BOOLEAN_FALSE;
    this->mArray = NULL;
    this->mFront = NULL;
    this->mRear = NULL;
#ifdef ANDROID
    this->mSizeConsumed = 0;
#endif
    BufferHeader *bufferHeader = this->mTypical;
    unsigned i;
    for (i = 0; i < BUFFER_HEADER_TYPICAL+1; ++i, ++bufferHeader) {
        BufferHeader_reset(bufferHeader);
    }
}


/** \brief Free the buffer queue, if it was larger than typical.
  * Called by CAudioPlayer_Destroy and CAudioRecorder_Destroy.
  */

void IBufferQueue_Destroy(IBufferQueue *this)
{
    IBufferQueue_ReleaseArrayBuffers(this);
    if ((NULL != this->mArray) && (this->mArray != this->mTypical)) {
        free(this->mArray);
        this->mArray = NULL;
    }
}

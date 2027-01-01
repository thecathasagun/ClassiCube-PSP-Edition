#include "../Core.h"
#include "../Platform.h"
#include <pspkernel.h>
#include <pspaudio.h>

#define MIX_FRAMES   1024
#define MIX_RATE     44100
#define MAX_BUFFERS  4
#define MAX_VOICES   9 /* 8 sound contexts + 1 music context */

struct AudioContext {
	int count;
	int channels, volume;
	cc_uint32 step;   /* source frames per output frame, 16.16 fixed point */
	cc_uint32 pos, frac;
	int head, queued;
	cc_bool playing;
	const cc_int16* data[MAX_BUFFERS];
	cc_uint32 frames[MAX_BUFFERS];
};

#include "../_AudioBase.h"

static struct AudioContext* voices[MAX_VOICES];
static void* mix_lock;
static SceUID mix_thread = -1;
static int mix_channel   = -1;
static volatile cc_bool mix_stop;
static short CC_ALIGNED(64) mix_out[2][MIX_FRAMES * 2];


/*########################################################################################################################*
*----------------------------------------------------------Mixer----------------------------------------------------------*
*#########################################################################################################################*/
static CC_INLINE int Clamp16(int v) {
	if (v >  32767) return  32767;
	if (v < -32768) return -32768;
	return v;
}

static void MixVoice(struct AudioContext* ctx, int* dst) {
	const cc_int16* src;
	int i, l, r;

	for (i = 0; i < MIX_FRAMES && ctx->queued; i++)
	{
		src = ctx->data[ctx->head] + ctx->pos * ctx->channels;
		l   = src[0];
		r   = ctx->channels > 1 ? src[1] : l;

		dst[i * 2 + 0] += l * ctx->volume / 100;
		dst[i * 2 + 1] += r * ctx->volume / 100;

		/* nearest sample resampling */
		ctx->frac += ctx->step;
		ctx->pos  += ctx->frac >> 16;
		ctx->frac &= 0xFFFF;

		while (ctx->queued && ctx->pos >= ctx->frames[ctx->head]) {
			ctx->pos -= ctx->frames[ctx->head];
			ctx->head = (ctx->head + 1) % MAX_BUFFERS;
			ctx->queued--;
		}
		if (!ctx->queued) { ctx->pos = 0; ctx->frac = 0; }
	}
}

static int MixerThread(SceSize argc, void* argv) {
	static int mix[MIX_FRAMES * 2];
	int i, cur = 0;

	while (!mix_stop) {
		Mem_Set(mix, 0, sizeof(mix));

		Mutex_Lock(mix_lock);
		for (i = 0; i < MAX_VOICES; i++)
		{
			if (voices[i] && voices[i]->playing) MixVoice(voices[i], mix);
		}
		Mutex_Unlock(mix_lock);

		for (i = 0; i < MIX_FRAMES * 2; i++) mix_out[cur][i] = Clamp16(mix[i]);

		sceAudioOutputBlocking(mix_channel, PSP_AUDIO_VOLUME_MAX, mix_out[cur]);
		cur ^= 1;
	}
	return 0;
}


/*########################################################################################################################*
*---------------------------------------------------------Backend---------------------------------------------------------*
*#########################################################################################################################*/
cc_bool AudioBackend_Init(void) {
	if (mix_thread >= 0) return true;
	if (!mix_lock) mix_lock = Mutex_Create("Audio mixer");

	mix_channel = sceAudioChReserve(PSP_AUDIO_NEXT_CHANNEL, MIX_FRAMES, PSP_AUDIO_FORMAT_STEREO);
	if (mix_channel < 0) return false;

	mix_stop   = false;
	/* higher priority than game and music threads, to avoid crackling */
	mix_thread = sceKernelCreateThread("Audio mixer", MixerThread, 16, 16 * 1024, 0, NULL);
	if (mix_thread < 0) return false;

	sceKernelStartThread(mix_thread, 0, NULL);
	return true;
}

void AudioBackend_Tick(void) { }

void AudioBackend_Free(void) {
	if (mix_thread >= 0) {
		mix_stop = true;
		sceKernelWaitThreadEnd(mix_thread, NULL);
		sceKernelDeleteThread(mix_thread);
		mix_thread = -1;
	}
	if (mix_channel >= 0) {
		sceAudioChRelease(mix_channel);
		mix_channel = -1;
	}
}


/*########################################################################################################################*
*-------------------------------------------------------Audio context-----------------------------------------------------*
*#########################################################################################################################*/
cc_result Audio_Init(struct AudioContext* ctx, int buffers) {
	int i;
	Mutex_Lock(mix_lock);
	{
		for (i = 0; i < MAX_VOICES && voices[i] && voices[i] != ctx; i++) { }
		if (i < MAX_VOICES) {
			voices[i]    = ctx;
			ctx->count   = buffers;
			ctx->volume  = 100;
			ctx->queued  = 0;
			ctx->playing = false;
		}
	}
	Mutex_Unlock(mix_lock);
	return i < MAX_VOICES ? 0 : ERR_NOT_SUPPORTED;
}

void Audio_Close(struct AudioContext* ctx) {
	int i;
	if (!mix_lock) return;

	Mutex_Lock(mix_lock);
	{
		for (i = 0; i < MAX_VOICES; i++)
		{
			if (voices[i] == ctx) voices[i] = NULL;
		}
		ctx->count   = 0;
		ctx->queued  = 0;
		ctx->playing = false;
	}
	Mutex_Unlock(mix_lock);
}

static cc_result Audio_SetFormat(struct AudioContext* ctx, int channels, int sampleRate, int playbackRate) {
	int rate = Audio_AdjustSampleRate(sampleRate, playbackRate);
	if (channels < 1 || channels > 2) return ERR_NOT_SUPPORTED;

	Mutex_Lock(mix_lock);
	{
		ctx->channels = channels;
		ctx->step     = (cc_uint32)(((cc_uint64)rate << 16) / MIX_RATE);
		ctx->head     = 0;
		ctx->queued   = 0;
		ctx->pos      = 0;
		ctx->frac     = 0;
	}
	Mutex_Unlock(mix_lock);
	return 0;
}

void Audio_SetVolume(struct AudioContext* ctx, int volume) { ctx->volume = volume; }

static cc_result Audio_QueueChunk(struct AudioContext* ctx, struct AudioChunk* chunk) {
	cc_result res = 0;
	int i;

	Mutex_Lock(mix_lock);
	{
		cc_uint32 frames = chunk->size / (2 * ctx->channels);
		if (ctx->queued == MAX_BUFFERS) {
			res = ERR_INVALID_ARGUMENT;
		} else if (frames) {
			i = (ctx->head + ctx->queued) % MAX_BUFFERS;
			ctx->data[i]   = (const cc_int16*)chunk->data;
			ctx->frames[i] = frames;
			ctx->queued++;
		}
	}
	Mutex_Unlock(mix_lock);
	return res;
}

static cc_result Audio_Play(struct AudioContext* ctx) {
	ctx->playing = true;
	return 0;
}

static cc_result Audio_Poll(struct AudioContext* ctx, int* inUse) {
	*inUse = ctx->queued;
	return 0;
}


/*########################################################################################################################*
*------------------------------------------------------Stream context-----------------------------------------------------*
*#########################################################################################################################*/
cc_result StreamContext_SetFormat(struct AudioContext* ctx, int channels, int sampleRate, int playbackRate) {
	return Audio_SetFormat(ctx, channels, sampleRate, playbackRate);
}

cc_result StreamContext_Enqueue(struct AudioContext* ctx, struct AudioChunk* chunk) {
	return Audio_QueueChunk(ctx, chunk);
}

cc_result StreamContext_Play(struct AudioContext* ctx) { return Audio_Play(ctx); }

cc_result StreamContext_Pause(struct AudioContext* ctx) {
	ctx->playing = false;
	return 0;
}

cc_result StreamContext_Update(struct AudioContext* ctx, int* inUse) {
	return Audio_Poll(ctx, inUse);
}


/*########################################################################################################################*
*------------------------------------------------------Sound context------------------------------------------------------*
*#########################################################################################################################*/
cc_bool SoundContext_FastPlay(struct AudioContext* ctx, struct AudioData* data) {
	/* the mixer resamples in software, so any context can play any sound */
	return true;
}

cc_result SoundContext_PlayData(struct AudioContext* ctx, struct AudioData* data) {
	cc_result res;
	if ((res = Audio_SetFormat(ctx, data->channels, data->sampleRate, data->rate))) return res;
	if ((res = Audio_QueueChunk(ctx, &data->chunk))) return res;
	return Audio_Play(ctx);
}

cc_result SoundContext_PollBusy(struct AudioContext* ctx, cc_bool* isBusy) {
	int inUse = 0;
	cc_result res;
	if ((res = Audio_Poll(ctx, &inUse))) return res;

	*isBusy = inUse > 0;
	return 0;
}


/*########################################################################################################################*
*--------------------------------------------------------Audio misc-------------------------------------------------------*
*#########################################################################################################################*/
cc_bool Audio_DescribeError(cc_result res, cc_string* dst) { return false; }

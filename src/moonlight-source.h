#pragma once

#include <obs-module.h>
#include <pthread.h>

#ifdef _MSC_VER
#include <windows.h>
typedef volatile LONG atomic_bool;
#define atomic_store(p, v) InterlockedExchange((p), (v) ? 1 : 0)
#define atomic_load(p) (*(p) != 0)
#define PTHREAD_T_ZERO_INIT {NULL, 0}
static inline int pthread_t_is_zero(pthread_t t) { return t.p == NULL && t.x == 0; }
#else
#include <stdatomic.h>
#define PTHREAD_T_ZERO_INIT 0
static inline int pthread_t_is_zero(pthread_t t) { return t == 0; }
#endif

#include <libavcodec/avcodec.h>
#include <opus/opus_multistream.h>

#include <Limelight.h>
#include "nvhttp-adapter.h"

struct moonlight_source {
	obs_source_t *source;

	/* --- user settings (synced from obs_data_t in ml_update) --- */
	char host[256];
	int port;
	int app_id;
	int width, height, fps, bitrate_kbps;
	int codec;       /* 0=H.264, 1=HEVC, 2=AV1 -- see CODEC_* in .c */
	bool hdr_enabled; /* only meaningful when codec != H.264 */
	int decoder_mode; /* 0=Auto, 1=Hardware(NVDEC), 2=Software(CPU) */

	/* --- pairing / nvhttp state --- */
	nvhttp_session_t nvhttp;
	pthread_t pairing_thread;
	atomic_bool pairing_in_progress;
	char pairing_pin[5];    /* shown in the Properties UI while pairing */
	char pairing_status[128]; /* "Not paired" / "Enter PIN 1234 at ..." / "Paired" */

	/* --- streaming connection thread --- */
	pthread_t stream_thread;
	atomic_bool streaming;
	atomic_bool should_stop;
	char connection_status[128]; /* "Waiting for host..." / "Connected" / etc */

	/* --- video decode state --- */
	const AVCodec *video_codec;
	AVCodecContext *video_ctx;
	AVPacket *video_pkt;
	AVFrame *video_frame;
	AVFrame *hw_transfer_frame; /* for HW decode: holds transferred CPU frame */
	AVBufferRef *hw_device_ctx; /* CUDA device context for NVDEC */
	int current_video_format;
	int first_frame_logged;
	bool hw_decode_active; /* true if CUVID decoder was opened */
	pthread_mutex_t decode_lock; /* see note in moonlight-source.c dr_* callbacks */

	/* --- audio decode state (libopus direct, matching moonlight-qt) --- */
	OpusMSDecoder *audio_opus_decoder;
	int audio_channel_count;
	int audio_samples_per_frame;
	float *audio_pcm_buffer;
	uint64_t audio_next_pts_ns;
	int audio_last_decoded_samples;

	/* --- audio sync timing (wall-clock-anchored PTS with drift resync) --- */
	uint64_t audio_start_wall_ns;      /* os_gettime_ns() of first packet this session */
	uint64_t audio_samples_since_start; /* sample count delivered since start (for drift calc) */
	bool     audio_high_priority_set;  /* thread priority boosted once per session */

	/* --- audio diagnostics (read-only, do not affect behavior) --- */
	uint32_t audio_packet_count;
	uint64_t audio_last_pts_ns;
};

extern struct obs_source_info moonlight_source_info;

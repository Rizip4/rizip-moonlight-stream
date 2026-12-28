/* RizipMoonlightStream -- OBS source for Sunshine/Moonlight streaming.
   SPDX-License-Identifier: GPL-3.0-or-later */

#include "moonlight-source.h"
#include "host_store.h"
#include <plugin-support.h>

#include <obs-module.h>
#include <util/platform.h>
#include <media-io/video-io.h>

#include <libavutil/imgutils.h>
#include <libavutil/hwcontext.h>
#include <opus/opus_multistream.h>
#include <openssl/rand.h>

#include <stdio.h>
#include <string.h>
#include <stdarg.h>

/* ============================== active context ============================== */

static struct moonlight_source *g_active_ctx = NULL;

/* ============================== resolution/fps presets ============================== */

struct res_preset {
	const char *label;
	int width, height;
};
static const struct res_preset RES_PRESETS[] = {
	{"1280x720", 1280, 720},   {"1920x1080", 1920, 1080},
	{"2560x1440", 2560, 1440}, {"3840x2160", 3840, 2160},
	{"Custom", 0, 0},
};
static const int FPS_PRESETS[] = {30, 60, 90, 120, 144};

/* ============================== codec + HDR ============================== */

#define CODEC_H264 0
#define CODEC_HEVC 1
#define CODEC_AV1 2

static int resolve_video_format(int codec, bool hdr)
{
	switch (codec) {
	case CODEC_HEVC:
		return hdr ? VIDEO_FORMAT_H265_MAIN10 : VIDEO_FORMAT_H265;
	case CODEC_AV1:
		return hdr ? VIDEO_FORMAT_AV1_MAIN10 : VIDEO_FORMAT_AV1_MAIN8;
	case CODEC_H264:
	default:
		return VIDEO_FORMAT_H264;
	}
}

/* ============================== FFmpeg decode helpers ============================== */

static enum AVCodecID codec_id_for_video_format(int videoFormat)
{
	if (videoFormat & VIDEO_FORMAT_MASK_H264)
		return AV_CODEC_ID_H264;
	if (videoFormat & VIDEO_FORMAT_MASK_H265)
		return AV_CODEC_ID_HEVC;
	if (videoFormat & VIDEO_FORMAT_MASK_AV1)
		return AV_CODEC_ID_AV1;
	return AV_CODEC_ID_NONE;
}

static const char *cuvid_decoder_name(enum AVCodecID id)
{
	switch (id) {
	case AV_CODEC_ID_H264: return "h264_cuvid";
	case AV_CODEC_ID_HEVC: return "hevc_cuvid";
	case AV_CODEC_ID_AV1:  return "av1_cuvid";
	default:               return NULL;
	}
}

static AVBufferRef *create_cuda_device_ctx(void)
{
	AVBufferRef *hw_device_ctx = NULL;
	int rc = av_hwdevice_ctx_create(&hw_device_ctx, AV_HWDEVICE_TYPE_CUDA,
					NULL, NULL, 0);
	if (rc < 0) {
		char errbuf[128];
		av_strerror(rc, errbuf, sizeof(errbuf));
		blog(LOG_WARNING, "[Rizip Moonlight] CUDA device creation failed: %s",
		     errbuf);
		return NULL;
	}
	blog(LOG_INFO, "[Rizip Moonlight] CUDA device context created OK");
	return hw_device_ctx;
}

static void push_decoded_frame_to_obs(struct moonlight_source *ctx,
				       AVFrame *f, uint64_t pts_usec)
{
	struct obs_source_frame frame = {0};
	bool is_hdr = false;

	switch (f->format) {
	case AV_PIX_FMT_YUV420P:
	case AV_PIX_FMT_YUVJ420P:
		frame.format = VIDEO_FORMAT_I420;
		break;
	case AV_PIX_FMT_NV12:
		frame.format = VIDEO_FORMAT_NV12;
		break;
	case AV_PIX_FMT_YUV420P10LE:
		frame.format = VIDEO_FORMAT_I010;
		is_hdr = true;
		break;
	case AV_PIX_FMT_P010LE:
		frame.format = VIDEO_FORMAT_P010;
		is_hdr = true;
		break;
	default:
		blog(LOG_WARNING, "[Rizip Moonlight] unsupported decoded pixel format %d (%s)",
		     f->format, av_get_pix_fmt_name(f->format));
		return;
	}

	frame.width = f->width;
	frame.height = f->height;
	frame.timestamp = pts_usec * 1000ULL;

	if (is_hdr) {
		frame.trc = VIDEO_TRC_PQ;
		video_format_get_parameters_for_format(
			VIDEO_CS_2100_PQ, VIDEO_RANGE_FULL, VIDEO_FORMAT_I010,
			frame.color_matrix, frame.color_range_min,
			frame.color_range_max);
	} else {
		frame.trc = VIDEO_TRC_SRGB;
		video_format_get_parameters_for_format(
			VIDEO_CS_709, VIDEO_RANGE_FULL, VIDEO_FORMAT_I420,
			frame.color_matrix, frame.color_range_min,
			frame.color_range_max);
	}

	for (int i = 0; i < 3 && f->data[i]; i++) {
		frame.data[i] = f->data[i];
		frame.linesize[i] = (uint32_t)f->linesize[i];
	}
	obs_source_output_video(ctx->source, &frame);
	if (ctx->first_frame_logged == 0) {
		blog(LOG_INFO, "[Rizip Moonlight] first frame pushed to OBS: %dx%d fmt=%d",
		     frame.width, frame.height, frame.format);
		ctx->first_frame_logged = 1;
	}
}

/* ============================== video callbacks ============================== */

static int dr_setup(int videoFormat, int width, int height, int redrawRate,
		     void *context, int drFlags)
{
	UNUSED_PARAMETER(redrawRate);
	UNUSED_PARAMETER(drFlags);
	struct moonlight_source *ctx = (struct moonlight_source *)context;

	blog(LOG_INFO, "[Rizip Moonlight] dr_setup: format=0x%x %dx%d",
	     videoFormat, width, height);

	enum AVCodecID id = codec_id_for_video_format(videoFormat);
	if (id == AV_CODEC_ID_NONE) {
		blog(LOG_ERROR, "[Rizip Moonlight] unsupported video format 0x%x",
		     videoFormat);
		return -1;
	}
	blog(LOG_INFO, "[Rizip Moonlight] dr_setup: codec=%d", id);

	/* Decoder selection based on user setting: 0=Auto, 1=HW(NVDEC), 2=SW(CPU) */
	const AVCodec *codec = NULL;
	AVBufferRef *hw_device_ctx = NULL;
	bool want_hw = (ctx->decoder_mode == 0 || ctx->decoder_mode == 1);
	bool want_sw = (ctx->decoder_mode == 0 || ctx->decoder_mode == 2);

	if (want_hw) {
		const char *cuvid_name = cuvid_decoder_name(id);
		if (cuvid_name) {
			codec = avcodec_find_decoder_by_name(cuvid_name);
			if (codec) {
				blog(LOG_INFO, "[Rizip Moonlight] found CUVID decoder: %s", cuvid_name);
				hw_device_ctx = create_cuda_device_ctx();
				if (!hw_device_ctx) {
					blog(LOG_WARNING, "[Rizip Moonlight] CUDA device failed");
					codec = NULL;
					if (ctx->decoder_mode == 1) {
						blog(LOG_ERROR, "[Rizip Moonlight] HW-only mode, cannot fallback");
						return -1;
					}
				}
			} else {
				blog(LOG_INFO, "[Rizip Moonlight] CUVID decoder '%s' not available", cuvid_name);
				if (ctx->decoder_mode == 1) {
					blog(LOG_ERROR, "[Rizip Moonlight] HW-only mode, cannot fallback");
					return -1;
				}
			}
		} else if (ctx->decoder_mode == 1) {
			blog(LOG_ERROR, "[Rizip Moonlight] no CUVID decoder for codec %d", id);
			return -1;
		}
	}

	if (!codec) {
		if (!want_sw) {
			blog(LOG_ERROR, "[Rizip Moonlight] no suitable decoder available");
			return -1;
		}
		codec = avcodec_find_decoder(id);
		if (!codec) {
			blog(LOG_ERROR, "[Rizip Moonlight] avcodec_find_decoder failed for id=%d", id);
			av_buffer_unref(&hw_device_ctx);
			return -1;
		}
		blog(LOG_INFO, "[Rizip Moonlight] using software decoder: %s", codec->name);
	}

	AVCodecContext *vctx = avcodec_alloc_context3(codec);
	if (!vctx) {
		av_buffer_unref(&hw_device_ctx);
		return -1;
	}
	vctx->width = width;
	vctx->height = height;
	vctx->thread_count = 1;

	if (hw_device_ctx) {
		vctx->hw_device_ctx = av_buffer_ref(hw_device_ctx);
		vctx->pix_fmt = AV_PIX_FMT_CUDA;
		blog(LOG_INFO, "[Rizip Moonlight] dr_setup: HW decode mode (NVDEC/CUDA)");
	} else {
		vctx->pix_fmt = AV_PIX_FMT_YUV420P;
		blog(LOG_INFO, "[Rizip Moonlight] dr_setup: SW decode mode");
	}

	if (avcodec_open2(vctx, codec, NULL) < 0) {
		blog(LOG_ERROR, "[Rizip Moonlight] avcodec_open2 failed for %s",
		     codec->name);
		av_buffer_unref(&hw_device_ctx);
		avcodec_free_context(&vctx);
		return -1;
	}
	blog(LOG_INFO, "[Rizip Moonlight] dr_setup: decoder opened OK, pix_fmt=%d", vctx->pix_fmt);

	AVPacket *pkt = av_packet_alloc();
	AVFrame *frame = av_frame_alloc();
	AVFrame *hw_transfer_frame = hw_device_ctx ? av_frame_alloc() : NULL;
	if (!pkt || !frame) {
		av_packet_free(&pkt);
		av_frame_free(&frame);
		av_frame_free(&hw_transfer_frame);
		av_buffer_unref(&hw_device_ctx);
		avcodec_free_context(&vctx);
		return -1;
	}

	pthread_mutex_lock(&ctx->decode_lock);
	ctx->video_codec = codec;
	ctx->video_ctx = vctx;
	ctx->video_pkt = pkt;
	ctx->video_frame = frame;
	ctx->hw_transfer_frame = hw_transfer_frame;
	ctx->hw_device_ctx = hw_device_ctx;
	ctx->hw_decode_active = (hw_device_ctx != NULL);
	ctx->current_video_format = videoFormat;
	pthread_mutex_unlock(&ctx->decode_lock);
	return DR_OK;
}

static void dr_start(void)
{
	blog(LOG_INFO, "[Rizip Moonlight] dr_start called, g_active_ctx=%p",
	     (void *)g_active_ctx);
	if (g_active_ctx)
		atomic_store(&g_active_ctx->streaming, true);
}

static void dr_stop(void)
{
	blog(LOG_INFO, "[Rizip Moonlight] dr_stop called");
	if (g_active_ctx)
		atomic_store(&g_active_ctx->streaming, false);
}

static void dr_cleanup(void)
{
	struct moonlight_source *ctx = g_active_ctx;
	if (!ctx)
		return;
	pthread_mutex_lock(&ctx->decode_lock);
	if (ctx->video_ctx)
		avcodec_free_context(&ctx->video_ctx);
	av_packet_free(&ctx->video_pkt);
	av_frame_free(&ctx->video_frame);
	av_frame_free(&ctx->hw_transfer_frame);
	av_buffer_unref(&ctx->hw_device_ctx);
	ctx->hw_decode_active = false;
	pthread_mutex_unlock(&ctx->decode_lock);
}

static int dr_submit_decode_unit(PDECODE_UNIT du)
{
	struct moonlight_source *ctx = g_active_ctx;
	if (!ctx)
		return DR_OK;

	static int frame_count = 0;
	if (frame_count == 0)
		blog(LOG_INFO, "[Rizip Moonlight] dr_submit_decode_unit: first frame, fullLen=%d, frameType=%d",
		     du->fullLength, du->frameType);
	frame_count++;
	if (frame_count % 300 == 0)
		blog(LOG_INFO, "[Rizip Moonlight] dr_submit_decode_unit: frame %d", frame_count);

	pthread_mutex_lock(&ctx->decode_lock);
	if (!ctx->video_ctx) {
		pthread_mutex_unlock(&ctx->decode_lock);
		return DR_OK;
	}

	if (av_new_packet(ctx->video_pkt, du->fullLength) < 0) {
		pthread_mutex_unlock(&ctx->decode_lock);
		return DR_OK;
	}

	int offset = 0;
	for (PLENTRY entry = du->bufferList; entry; entry = entry->next) {
		memcpy(ctx->video_pkt->data + offset, entry->data,
		       (size_t)entry->length);
		offset += entry->length;
	}

	int ret = avcodec_send_packet(ctx->video_ctx, ctx->video_pkt);
	av_packet_unref(ctx->video_pkt);
	if (ret < 0) {
		char errbuf[128];
		av_strerror(ret, errbuf, sizeof(errbuf));
		blog(LOG_ERROR, "[Rizip Moonlight] avcodec_send_packet FAILED: %s (frameType=%d, fullLen=%d)",
		     errbuf, du->frameType, du->fullLength);
		int rc = (du->frameType == FRAME_TYPE_IDR) ? DR_OK
							    : DR_NEED_IDR;
		pthread_mutex_unlock(&ctx->decode_lock);
		return rc;
	}

	int out_count = 0;
	while (avcodec_receive_frame(ctx->video_ctx, ctx->video_frame) == 0) {
		out_count++;

		AVFrame *display_frame = ctx->video_frame;

		/* If HW decode, transfer frame from GPU to CPU */
		if (ctx->hw_decode_active &&
		    ctx->video_frame->format == AV_PIX_FMT_CUDA) {
			if (!ctx->hw_transfer_frame) {
				ctx->hw_transfer_frame = av_frame_alloc();
			}
			av_frame_unref(ctx->hw_transfer_frame);
			int trc = av_hwframe_transfer_data(
				ctx->hw_transfer_frame, ctx->video_frame, 0);
			if (trc < 0) {
				char errbuf[128];
				av_strerror(trc, errbuf, sizeof(errbuf));
				blog(LOG_WARNING,
				     "[Rizip Moonlight] HW frame transfer failed: %s",
				     errbuf);
				av_frame_unref(ctx->video_frame);
				continue;
			}
			display_frame = ctx->hw_transfer_frame;
		}

		push_decoded_frame_to_obs(ctx, display_frame,
					   du->presentationTimeUs);
		av_frame_unref(ctx->video_frame);
	}
	if (out_count == 0 && du->frameType == FRAME_TYPE_IDR) {
		blog(LOG_WARNING, "[Rizip Moonlight] IDR submitted but decoder produced 0 frames");
	}
	pthread_mutex_unlock(&ctx->decode_lock);
	return DR_OK;
}

static DECODER_RENDERER_CALLBACKS video_callbacks = {
	.setup = dr_setup,
	.start = dr_start,
	.stop = dr_stop,
	.cleanup = dr_cleanup,
	.submitDecodeUnit = dr_submit_decode_unit,
	.capabilities = 0,
};

/* ============================== audio diagnostics ============================== */

static const char *opus_error_name(int err)
{
	switch (err) {
	case OPUS_OK:                return "OPUS_OK";
	case OPUS_BAD_ARG:           return "OPUS_BAD_ARG";
	case OPUS_BUFFER_TOO_SMALL:  return "OPUS_BUFFER_TOO_SMALL";
	case OPUS_INTERNAL_ERROR:    return "OPUS_INTERNAL_ERROR";
	case OPUS_INVALID_PACKET:    return "OPUS_INVALID_PACKET";
	case OPUS_UNIMPLEMENTED:     return "OPUS_UNIMPLEMENTED";
	case OPUS_INVALID_STATE:     return "OPUS_INVALID_STATE";
	case OPUS_ALLOC_FAIL:        return "OPUS_ALLOC_FAIL";
	default:                     return "UNKNOWN";
	}
}

/* ============================== audio callbacks (libopus direct) ============================== */

#define OPUS_MAX_FRAME_SIZE 5760 /* 120ms at 48kHz — max Opus frame duration per RFC 6716 */

static int ar_init(int audioConfiguration,
		   const POPUS_MULTISTREAM_CONFIGURATION opusConfig,
		   void *context, int arFlags)
{
	struct moonlight_source *ctx = (struct moonlight_source *)context;
	int error;

	blog(LOG_INFO, "[Rizip Moonlight] ar_init: libopus version=%s",
	     opus_get_version_string());
	blog(LOG_INFO, "[Rizip Moonlight] ar_init: opusConfig: sampleRate=%d channelCount=%d "
	     "streams=%d coupledStreams=%d samplesPerFrame=%d",
	     opusConfig->sampleRate, opusConfig->channelCount,
	     opusConfig->streams, opusConfig->coupledStreams,
	     opusConfig->samplesPerFrame);
	blog(LOG_INFO, "[Rizip Moonlight] ar_init: mapping=[%d,%d,%d,%d,%d,%d,%d,%d] "
	     "sizeof(OPUS_MULTISTREAM_CONFIGURATION)=%d",
	     (int)opusConfig->mapping[0], (int)opusConfig->mapping[1],
	     (int)opusConfig->mapping[2], (int)opusConfig->mapping[3],
	     (int)opusConfig->mapping[4], (int)opusConfig->mapping[5],
	     (int)opusConfig->mapping[6], (int)opusConfig->mapping[7],
	     (int)sizeof(OPUS_MULTISTREAM_CONFIGURATION));
	blog(LOG_INFO, "[Rizip Moonlight] ar_init: moonlight-qt comparison: "
	     "Fs=%d ch=%d streams=%d coupled=%d samplesPerFrame=%d",
	     opusConfig->sampleRate, opusConfig->channelCount,
	     opusConfig->streams, opusConfig->coupledStreams,
	     opusConfig->samplesPerFrame);

	ctx->audio_opus_decoder = opus_multistream_decoder_create(
		opusConfig->sampleRate,
		opusConfig->channelCount,
		opusConfig->streams,
		opusConfig->coupledStreams,
		opusConfig->mapping,
		&error);

	if (!ctx->audio_opus_decoder) {
		blog(LOG_ERROR, "[Rizip Moonlight] ar_init: opus_multistream_decoder_create "
		     "FAILED: %d (%s)", error, opus_error_name(error));
		return -1;
	}

	ctx->audio_channel_count = opusConfig->channelCount;
	ctx->audio_samples_per_frame = OPUS_MAX_FRAME_SIZE;
	ctx->audio_pcm_buffer = (float *)calloc(OPUS_MAX_FRAME_SIZE * opusConfig->channelCount,
						sizeof(float));
	ctx->audio_next_pts_ns = 0;
	ctx->audio_packet_count = 0;
	ctx->audio_last_pts_ns = 0;
	ctx->audio_last_decoded_samples = 0;
	ctx->audio_start_wall_ns = 0;
	ctx->audio_samples_since_start = 0;
	ctx->audio_high_priority_set = false;

	blog(LOG_INFO, "[Rizip Moonlight] ar_init: decoder OK, pcm_buffer: %d floats (%d bytes) "
	     "frame_size=%d (OPUS_MAX_FRAME_SIZE, covers up to 120ms) "
	     "requested samplesPerFrame=%d but Sunshine may override",
	     OPUS_MAX_FRAME_SIZE * opusConfig->channelCount,
	     (int)(OPUS_MAX_FRAME_SIZE * opusConfig->channelCount * sizeof(float)),
	     OPUS_MAX_FRAME_SIZE,
	     opusConfig->samplesPerFrame);
	return 0;
}

static void ar_start(void)
{
	blog(LOG_INFO, "[Rizip Moonlight] ar_start");
}

static void ar_stop(void)
{
	blog(LOG_INFO, "[Rizip Moonlight] ar_stop");
}

static void ar_cleanup(void)
{
	struct moonlight_source *ctx = g_active_ctx;
	if (!ctx)
		return;

	if (ctx->audio_opus_decoder) {
		opus_multistream_decoder_destroy(ctx->audio_opus_decoder);
		ctx->audio_opus_decoder = NULL;
	}
	if (ctx->audio_pcm_buffer) {
		free(ctx->audio_pcm_buffer);
		ctx->audio_pcm_buffer = NULL;
	}
	blog(LOG_INFO, "[Rizip Moonlight] ar_cleanup");
}

static void ar_decode_and_play_sample(char *sampleData, int sampleLength)
{
	struct moonlight_source *ctx = g_active_ctx;
	if (!ctx || !ctx->audio_opus_decoder)
		return;

	ctx->audio_packet_count++;

	/* Boost this thread to high priority on first packet (matching
	 * moonlight-qt's SDL_SetThreadPriority on first sample). */
#ifndef _WIN32
	if (!ctx->audio_high_priority_set)
#endif
	{
		ctx->audio_high_priority_set = true;
#ifdef _WIN32
		SetThreadPriority(GetCurrentThread(), 2 /* THREAD_PRIORITY_HIGH */);
#endif
		blog(LOG_INFO, "[Rizip Moonlight] audio thread priority boosted");
	}

	/* -- backpressure: drop frames when pending > 30ms (matching moonlight-qt) -- */
	int pendingFrames = LiGetPendingAudioFrames();
	int pendingDuration = LiGetPendingAudioDuration();
	if (pendingDuration > 30 && ctx->audio_packet_count > 100 &&
	    !(ctx->audio_packet_count % 99 == 0)) {
		/* moonlight-qt drops frames if pendingDuration > 30ms.
		 * We log the first few drops for diagnostics, then skip silently.
		 * The 99-mod exception ensures we still log an occasional sample even
		 * when dropping heavily (matching moonlight-qt's sampler logging). */
		static int drop_logged;
		if (drop_logged < 5) {
			blog(LOG_INFO, "[Rizip Moonlight] ar_decode: DROPPED pkt #%u "
			     "(pending=%d ms)", ctx->audio_packet_count, pendingDuration);
			drop_logged++;
		}
		return;
	}

	/* -- wall-clock-anchored PTS seed -- */
	if (ctx->audio_start_wall_ns == 0) {
		ctx->audio_start_wall_ns = os_gettime_ns();
		ctx->audio_samples_since_start = 0;
	}

	/* -- periodic drift resync: every ~2000 packets, realign PTS to wall clock -- */
	if (ctx->audio_packet_count % 2000 == 0) {
		uint64_t now_ns = os_gettime_ns();
		uint64_t ideal_samples = (now_ns - ctx->audio_start_wall_ns)
				       * 48000ULL / 1000000000ULL;
		int64_t drift = (int64_t)ctx->audio_samples_since_start
			      - (int64_t)ideal_samples;
		if (drift > (int64_t)(48000 * 50 / 1000) ||
		    drift < (int64_t)(-(48000 * 50 / 1000))) {
			blog(LOG_INFO, "[Rizip Moonlight] ar_decode: PTS drift=%lld samples "
			     "(~%lld ms), resyncing to wall clock",
			     (long long)drift, (long long)(drift * 1000 / 48000));
			ctx->audio_next_pts_ns = now_ns;
			ctx->audio_samples_since_start = ideal_samples;
		}
	}

	/* Zero the buffer before decode to eliminate stale data from previous
	 * frames. opus_multistream_decode_float only writes samplesDecoded
	 * samples per channel, leaving the rest uninitialized. */
	int total_floats = ctx->audio_samples_per_frame * ctx->audio_channel_count;
	memset(ctx->audio_pcm_buffer, 0, (size_t)total_floats * sizeof(float));

	/* For PLC (data==NULL), Opus docs say frame_size must be exactly the
	 * duration of audio that is missing. Use the last decoded sample count. */
	int frame_size = ctx->audio_samples_per_frame;
	if (!sampleData && ctx->audio_last_decoded_samples > 0)
		frame_size = ctx->audio_last_decoded_samples;

	int samplesDecoded = opus_multistream_decode_float(
		ctx->audio_opus_decoder,
		(unsigned char *)sampleData,
		sampleLength,
		ctx->audio_pcm_buffer,
		frame_size,
		0);

	if (samplesDecoded <= 0) {
		if (ctx->audio_packet_count <= 5 || (ctx->audio_packet_count % 500 == 0))
			blog(LOG_WARNING, "[Rizip Moonlight] ar_decode: decode FAILED #%u: "
			     "%d (%s) pktLen=%d",
			     ctx->audio_packet_count, samplesDecoded,
			     opus_error_name(samplesDecoded), sampleLength);
		return;
	}

	ctx->audio_last_decoded_samples = samplesDecoded;

	struct obs_source_audio audio = {0};
	audio.frames = (uint32_t)samplesDecoded;
	audio.samples_per_sec = 48000;
	audio.format = AUDIO_FORMAT_FLOAT;
	audio.speakers = ctx->audio_channel_count <= 2
		? SPEAKERS_STEREO
		: SPEAKERS_7POINT1;

	/* PTS: anchored to wall clock at session start, advanced by exact
	 * sample count per packet. Periodic (~every 2000 pkt) resync above
	 * keeps drift bounded at ~50ms-or-less via wall-clock realignment. */
	if (ctx->audio_next_pts_ns == 0)
		ctx->audio_next_pts_ns = ctx->audio_start_wall_ns;
	audio.timestamp = ctx->audio_next_pts_ns;
	uint64_t pts_advance = (uint64_t)samplesDecoded * 1000000000ULL / 48000ULL;
	ctx->audio_next_pts_ns += pts_advance;
	ctx->audio_samples_since_start += (uint64_t)samplesDecoded;

	/* opus_multistream_decode_float outputs interleaved L,R,L,R,...
	 * AUDIO_FORMAT_FLOAT is interleaved — pass the buffer directly. */
	audio.data[0] = (const uint8_t *)ctx->audio_pcm_buffer;

	/* Compute full-buffer min/max/RMS across all decoded samples to
	 * detect outliers that the 4-sample dump would miss. */
	float *p = ctx->audio_pcm_buffer;
	int total = samplesDecoded * ctx->audio_channel_count;
	float vmin = p[0], vmax = p[0];
	for (int i = 0; i < total; i++) {
		if (p[i] < vmin) vmin = p[i];
		if (p[i] > vmax) vmax = p[i];
	}
	bool clipped = (vmin < -1.0f || vmax > 1.0f);
	bool log_this = clipped
		|| ctx->audio_packet_count <= 50
		|| (ctx->audio_packet_count % 100 == 0);

	if (log_this) {
		double sum_sq = 0.0;
		for (int i = 0; i < total; i++)
			sum_sq += (double)p[i] * (double)p[i];
		float rms = (float)sqrt(sum_sq / (total > 0 ? total : 1));

		const RTP_AUDIO_STATS *rtp_stats = LiGetRTPAudioStats();

		uint64_t delta_ns = (ctx->audio_last_pts_ns != 0)
			? audio.timestamp - ctx->audio_last_pts_ns : 0;

		/* Hex dump input data for clipped packets */
		char hexBuf[128] = {0};
		if (clipped && sampleData) {
			unsigned char *d = (unsigned char *)sampleData;
			int hexLen = sampleLength > 32 ? 32 : sampleLength;
			for (int i = 0; i < hexLen; i++)
				sprintf(hexBuf + i * 3, "%02x ", d[i]);
		}

		blog(LOG_INFO,
		     "[Rizip Moonlight] ar_decode: pkt #%u len=%d -> samples=%d ch=%d "
		     "%s"
		     "min=%.4f max=%.4f rms=%.6f "
		     "rtp: audio=%u oos=%u "
		     "pcm[0..7]=[%.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f]"
		     "%s%s",
		     ctx->audio_packet_count, sampleLength,
		     samplesDecoded, ctx->audio_channel_count,
		     clipped ? "*** CLIPPED *** " : "",
		     vmin, vmax, rms,
		     rtp_stats->packetCountAudio,
		     rtp_stats->packetCountOOS,
		     total > 0 ? p[0] : 0.f, total > 1 ? p[1] : 0.f,
		     total > 2 ? p[2] : 0.f, total > 3 ? p[3] : 0.f,
		     total > 4 ? p[4] : 0.f, total > 5 ? p[5] : 0.f,
		     total > 6 ? p[6] : 0.f, total > 7 ? p[7] : 0.f,
		     clipped ? " input_hex=[" : "",
		     clipped ? hexBuf : "");
		if (clipped)
			blog(LOG_INFO, "[Rizip Moonlight]   input_hex_end]");
		ctx->audio_last_pts_ns = audio.timestamp;
	}

	obs_source_output_audio(ctx->source, &audio);
}

static AUDIO_RENDERER_CALLBACKS audio_callbacks = {
	.init = ar_init,
	.start = ar_start,
	.stop = ar_stop,
	.cleanup = ar_cleanup,
	.decodeAndPlaySample = ar_decode_and_play_sample,
	.capabilities = CAPABILITY_DIRECT_SUBMIT | CAPABILITY_SUPPORTS_ARBITRARY_AUDIO_DURATION,
};

/* ============================== connection listener callbacks ============================== */

static void cl_stage_starting(int stage) {
	blog(LOG_INFO, "[Rizip Moonlight] stage starting: %d (%s)", stage, LiGetStageName(stage));
}
static void cl_stage_complete(int stage) {
	blog(LOG_INFO, "[Rizip Moonlight] stage complete: %d (%s)", stage, LiGetStageName(stage));
}
static void cl_stage_failed(int stage, int errorCode) {
	blog(LOG_ERROR, "[Rizip Moonlight] stage FAILED: %d (%s) error=%d", stage, LiGetStageName(stage), errorCode);
}
static void cl_connection_started(void) {
	blog(LOG_INFO, "[Rizip Moonlight] connection started");
}
static void cl_connection_terminated(int errorCode) {
	blog(LOG_INFO, "[Rizip Moonlight] connection terminated, error=%d", errorCode);
}
static void cl_log_message(const char *format, ...) {
	char buf[1024];
	va_list args;
	va_start(args, format);
	vsnprintf(buf, sizeof(buf), format, args);
	va_end(args);
	blog(LOG_INFO, "[Rizip Moonlight] LC: %s", buf);
}

static CONNECTION_LISTENER_CALLBACKS conn_listener = {
	.stageStarting = cl_stage_starting,
	.stageComplete = cl_stage_complete,
	.stageFailed = cl_stage_failed,
	.connectionStarted = cl_connection_started,
	.connectionTerminated = cl_connection_terminated,
	.logMessage = cl_log_message,
};

/* ============================== streaming thread ============================== */

static void interruptible_sleep(struct moonlight_source *ctx, int ms)
{
	int slept = 0;
	while (slept < ms && !atomic_load(&ctx->should_stop)) {
		os_sleep_ms(200);
		slept += 200;
	}
}

static bool try_start_session(struct moonlight_source *ctx);

static void *stream_thread_fn(void *data)
{
	struct moonlight_source *ctx = (struct moonlight_source *)data;
	int backoff_ms = 2000;

	blog(LOG_INFO, "[Rizip Moonlight] stream_thread started, host='%s' app_id=%d",
	     ctx->host, ctx->app_id);

	while (!atomic_load(&ctx->should_stop)) {
		if (ctx->host[0] == '\0') {
			snprintf(ctx->connection_status,
				 sizeof(ctx->connection_status),
				 "No host configured");
			blog(LOG_INFO, "[Rizip Moonlight] stream_thread: no host configured, waiting...");
			interruptible_sleep(ctx, 2000);
			continue;
		}

		g_active_ctx = ctx;
		snprintf(ctx->connection_status, sizeof(ctx->connection_status),
			 "Waiting for host at %s...", ctx->host);

		char key_dir[1024];
		snprintf(key_dir, sizeof(key_dir),
			 "%s/RizipMoonlightStream/%s_%d",
			 os_get_config_path_ptr(""), ctx->host, ctx->port);

		blog(LOG_INFO, "[Rizip Moonlight] stream_thread: connecting to %s, key_dir=%s",
		     ctx->host, key_dir);

		bool connected_ok = false;
		int conn_rc = nvhttp_connect(&ctx->nvhttp, ctx->host, key_dir,
				   ctx->port);
		if (conn_rc != 0) {
			blog(LOG_WARNING, "[Rizip Moonlight] stream_thread: nvhttp_connect failed rc=%d", conn_rc);
		} else if (!ctx->nvhttp.server.paired) {
			blog(LOG_INFO, "[Rizip Moonlight] stream_thread: host reachable but not paired");
			snprintf(ctx->connection_status,
				 sizeof(ctx->connection_status),
				 "Reachable but not paired -- use Pair button");
			interruptible_sleep(ctx, 5000);
			continue;
		} else {
			blog(LOG_INFO, "[Rizip Moonlight] stream_thread: host paired, trying start_session (app_id=%d)",
			     ctx->app_id);
			connected_ok = try_start_session(ctx);
			blog(LOG_INFO, "[Rizip Moonlight] stream_thread: try_start_session returned %d",
			     connected_ok);
		}

		if (!connected_ok) {
			blog(LOG_INFO, "[Rizip Moonlight] stream_thread: not connected, retrying in %dms", backoff_ms);
			interruptible_sleep(ctx, backoff_ms);
			backoff_ms = (backoff_ms < 10000) ? backoff_ms * 2
							   : 10000;
			continue;
		}

		blog(LOG_INFO, "[Rizip Moonlight] stream_thread: session ended, resetting backoff");
		backoff_ms = 2000;
		g_active_ctx = NULL;
	}

	snprintf(ctx->connection_status, sizeof(ctx->connection_status),
		 "Stopped");
	return NULL;
}

static bool try_start_session(struct moonlight_source *ctx)
{
	STREAM_CONFIGURATION streamConfig;
	LiInitializeStreamConfiguration(&streamConfig);
	streamConfig.width = ctx->width;
	streamConfig.height = ctx->height;
	streamConfig.fps = ctx->fps;
	streamConfig.bitrate = ctx->bitrate_kbps;
	streamConfig.packetSize = 1024;
	streamConfig.streamingRemotely = STREAM_CFG_AUTO;
	streamConfig.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
	streamConfig.supportedVideoFormats =
		resolve_video_format(ctx->codec, ctx->hdr_enabled);
	streamConfig.colorSpace = COLORSPACE_REC_709;
	streamConfig.colorRange = COLOR_RANGE_FULL;
	streamConfig.encryptionFlags = ENCFLG_ALL;

	/* Generate random rikey for remote input encryption.
	 * Sunshine requires rikey + rikeyid in /launch. */
	unsigned char rikey[16];
	uint32_t rikeyid;
	RAND_bytes(rikey, sizeof(rikey));
	memcpy(streamConfig.remoteInputAesKey, rikey, 16);
	rikeyid = 0x12345678; /* arbitrary fixed ID */

	/* The audio/remote-input AES IV base is derived from the rikeyid.
	 * Sunshine encrypts audio with IV = (rikeyid + sequenceNumber) in
	 * big-endian; moonlight-common-c reads this base from
	 * remoteInputAesIv (AudioStream.c: avRiKeyId = BE32(remoteInputAesIv)).
	 * If we don't set it, avRiKeyId stays 0 and every audio packet
	 * decrypts to garbage. Write rikeyid big-endian into the first 4
	 * bytes so the client IV matches what Sunshine used to encrypt. */
	streamConfig.remoteInputAesIv[0] = (unsigned char)((rikeyid >> 24) & 0xFF);
	streamConfig.remoteInputAesIv[1] = (unsigned char)((rikeyid >> 16) & 0xFF);
	streamConfig.remoteInputAesIv[2] = (unsigned char)((rikeyid >> 8) & 0xFF);
	streamConfig.remoteInputAesIv[3] = (unsigned char)(rikeyid & 0xFF);

	blog(LOG_INFO, "[Rizip Moonlight] try_start_session: %dx%d@%d fps, codec=%d, app_id=%d, bitrate=%d",
	     ctx->width, ctx->height, ctx->fps, ctx->codec, ctx->app_id, ctx->bitrate_kbps);

	blog(LOG_INFO, "[Rizip Moonlight] Sending /cancel to clear any stale session...");
	nvhttp_cancel(&ctx->nvhttp);

	if (nvhttp_launch(&ctx->nvhttp, &streamConfig, ctx->app_id,
			  &rikey, rikeyid, ctx->connection_status) != 0) {
		blog(LOG_ERROR, "[Rizip Moonlight] nvhttp_launch failed: %s", ctx->connection_status);
		return false;
	}
	blog(LOG_INFO, "[Rizip Moonlight] nvhttp_launch OK, rtspUrl=%s",
	     ctx->nvhttp.server.serverInfo.rtspSessionUrl ? ctx->nvhttp.server.serverInfo.rtspSessionUrl : "(null)");

	blog(LOG_INFO, "[Rizip Moonlight] calling LiStartConnection...");
	int rc = LiStartConnection(&ctx->nvhttp.server.serverInfo,
				    &streamConfig, &conn_listener,
				    &video_callbacks, &audio_callbacks, ctx,
				    0, ctx, 0);
	blog(LOG_INFO, "[Rizip Moonlight] LiStartConnection returned %d", rc);
	if (rc != 0) {
		snprintf(ctx->connection_status, sizeof(ctx->connection_status),
			 "LiStartConnection failed (%d)", rc);
		return false;
	}

	snprintf(ctx->connection_status, sizeof(ctx->connection_status),
		 "Connected");
	while (!atomic_load(&ctx->should_stop) && atomic_load(&ctx->streaming))
		os_sleep_ms(100);

	LiStopConnection();
	if (!atomic_load(&ctx->should_stop))
		snprintf(ctx->connection_status, sizeof(ctx->connection_status),
			 "Host disconnected, reconnecting...");
	return true;
}

/* ============================== pairing ============================== */

struct pair_args {
	char host[256];
	char key_dir[1024];
	char pin[8];
	char devicename[128];
	obs_source_t *source;
};

static void set_pair_status(obs_source_t *source, const char *msg)
{
	obs_data_t *s = obs_source_get_settings(source);
	obs_data_set_string(s, "pair_status", msg);
	obs_source_update(source, s);
	obs_data_release(s);
	blog(LOG_INFO, "[Rizip Moonlight] Status: %s", msg);
}

static void *pair_thread_fn(void *arg)
{
	struct pair_args *a = arg;
	nvhttp_session_t session;
	char status[256] = {0};

	blog(LOG_INFO, "[Rizip Moonlight] Pairing with host=%s", a->host);

	set_pair_status(a->source, "Connecting...");

	int rc = nvhttp_connect(&session, a->host, a->key_dir, 47989);
	if (rc != ERR_OK) {
		snprintf(status, sizeof(status), "Connect failed: %s",
			 nvhttp_error_message(rc));
		set_pair_status(a->source, status);
		bfree(a);
		return NULL;
	}

	if (session.server.paired) {
		set_pair_status(a->source, "Already paired!");
		bfree(a);
		return NULL;
	}

	set_pair_status(a->source, "Pairing... enter PIN in Sunshine UI");

	rc = nvhttp_begin_pairing(&session, a->pin, a->devicename, status);
	if (rc != ERR_OK) {
		set_pair_status(a->source, status);
	} else {
		set_pair_status(a->source, "Paired successfully!");
		host_store_add(a->host);
	}

	bfree(a);
	return NULL;
}

/* ============================== source info ============================== */

static const char *ml_get_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return "Rizip Moonlight Stream";
}

static void ml_update(void *data, obs_data_t *settings)
{
	struct moonlight_source *ctx = data;
	if (!ctx)
		return;

	const char *host = obs_data_get_string(settings, "host");
	if (host)
		snprintf(ctx->host, sizeof(ctx->host), "%s", host);

	ctx->port = (int)obs_data_get_int(settings, "port");
	if (ctx->port <= 0)
		ctx->port = 47989;
	int new_app_id = (int)obs_data_get_int(settings, "app_id");
	ctx->codec = (int)obs_data_get_int(settings, "codec");
	ctx->decoder_mode = (int)obs_data_get_int(settings, "decoder_mode");

	ctx->hdr_enabled = (ctx->codec != CODEC_H264) &&
			    obs_data_get_bool(settings, "hdr");

	const char *res = obs_data_get_string(settings, "resolution");
	if (strcmp(res, "Custom") == 0) {
		ctx->width = (int)obs_data_get_int(settings, "width");
		ctx->height = (int)obs_data_get_int(settings, "height");
	} else {
		for (size_t i = 0; i < sizeof(RES_PRESETS) / sizeof(RES_PRESETS[0]); i++) {
			if (strcmp(res, RES_PRESETS[i].label) == 0) {
				ctx->width = RES_PRESETS[i].width;
				ctx->height = RES_PRESETS[i].height;
				break;
			}
		}
	}

	ctx->fps = (int)obs_data_get_int(settings, "fps");
	ctx->bitrate_kbps = (int)obs_data_get_int(settings, "bitrate_mbps") * 1000;

	if (ctx->width <= 0)
		ctx->width = 1920;
	if (ctx->height <= 0)
		ctx->height = 1080;
	if (ctx->fps <= 0)
		ctx->fps = 60;
	if (ctx->bitrate_kbps <= 0)
		ctx->bitrate_kbps = 20000;

	/* Only restart streaming thread if settings actually changed */
	bool settings_changed = (new_app_id != ctx->app_id) ||
				(strcmp(host, ctx->host) != 0) ||
				(ctx->port != (int)obs_data_get_int(settings, "port"));

	ctx->app_id = new_app_id;

	blog(LOG_INFO, "[Rizip Moonlight] ml_update: host='%s' port=%d app_id=%d codec=%d changed=%d",
	     ctx->host, ctx->port, ctx->app_id, ctx->codec, settings_changed);

	if (!settings_changed && !atomic_load(&ctx->should_stop) && !pthread_t_is_zero(ctx->stream_thread))
		return;

	/* Stop old thread before starting a new one */
	atomic_store(&ctx->should_stop, true);
	if (!pthread_t_is_zero(ctx->stream_thread)) {
		pthread_join(ctx->stream_thread, NULL);
		memset(&ctx->stream_thread, 0, sizeof(ctx->stream_thread));
	}
	atomic_store(&ctx->should_stop, false);
	pthread_create(&ctx->stream_thread, NULL, stream_thread_fn, ctx);
}

static void *ml_create(obs_data_t *settings, obs_source_t *source)
{
	struct moonlight_source *ctx = bzalloc(sizeof(*ctx));
	ctx->source = source;
	pthread_mutex_init(&ctx->decode_lock, NULL);
	g_active_ctx = ctx;
	blog(LOG_INFO, "[Rizip Moonlight] source created");
	ml_update(ctx, settings);
	return ctx;
}

static void ml_destroy(void *data)
{
	struct moonlight_source *ctx = data;
	if (!ctx)
		return;

	atomic_store(&ctx->should_stop, true);
	if (!pthread_t_is_zero(ctx->stream_thread))
		pthread_join(ctx->stream_thread, NULL);
	if (ctx->pairing_in_progress && !pthread_t_is_zero(ctx->pairing_thread))
		pthread_join(ctx->pairing_thread, NULL);

	pthread_mutex_destroy(&ctx->decode_lock);

	if (g_active_ctx == ctx)
		g_active_ctx = NULL;

	blog(LOG_INFO, "[Rizip Moonlight] source destroyed");
	bfree(ctx);
}

static void ml_get_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, "host", "");
	obs_data_set_default_int(settings, "port", 47989);
	obs_data_set_default_string(settings, "pin", "0000");
	obs_data_set_default_string(settings, "resolution", "1920x1080");
	obs_data_set_default_int(settings, "width", 1920);
	obs_data_set_default_int(settings, "height", 1080);
	obs_data_set_default_int(settings, "fps", 60);
	obs_data_set_default_int(settings, "bitrate_mbps", 20);
	obs_data_set_default_int(settings, "codec", CODEC_H264);
	obs_data_set_default_bool(settings, "hdr", false);
	obs_data_set_default_int(settings, "decoder_mode", 0);
	obs_data_set_default_int(settings, "app_id", -1);
	obs_data_set_default_string(settings, "pair_status", "Not paired");
	obs_data_set_default_string(settings, "running_game",
				    "Click 'Check Running Game'");
}

/* ============================== properties ============================== */

static bool ml_pair_clicked(obs_properties_t *props, obs_property_t *p,
			    void *data)
{
	(void)props;
	(void)p;

	struct moonlight_source *ctx = data;
	if (!ctx)
		return false;

	if (atomic_load(&ctx->pairing_in_progress))
		return false;

	obs_data_t *settings = obs_source_get_settings(ctx->source);

	const char *host = obs_data_get_string(settings, "host");
	const char *pin = obs_data_get_string(settings, "pin");
	if (!host || !host[0]) {
		obs_data_release(settings);
		set_pair_status(ctx->source, "Enter a host address first");
		return true;
	}
	if (!pin || strlen(pin) < 4) {
		obs_data_release(settings);
		set_pair_status(ctx->source, "Enter a 4-digit PIN");
		return true;
	}

	int port = (int)obs_data_get_int(settings, "port");
	if (port <= 0)
		port = 47989;

	char key_dir[1024];
	snprintf(key_dir, sizeof(key_dir), "%s/RizipMoonlightStream",
		 os_get_config_path_ptr(""));
	os_mkdir(key_dir);

	const char *clean_host = host;
	while (*clean_host == '/' || *clean_host == '\\')
		clean_host++;

	char host_dir[1152];
	snprintf(host_dir, sizeof(host_dir), "%s/%s_%d", key_dir, clean_host,
		 port);
	os_mkdir(host_dir);

	struct pair_args *a = bzalloc(sizeof(*a));
	snprintf(a->host, sizeof(a->host), "%s", host);
	snprintf(a->key_dir, sizeof(a->key_dir), "%s", host_dir);
	snprintf(a->pin, sizeof(a->pin), "%s", pin);
	snprintf(a->devicename, sizeof(a->devicename), "obs-moonlight");
	a->source = ctx->source;

	obs_data_release(settings);

	atomic_store(&ctx->pairing_in_progress, true);
	pthread_create(&ctx->pairing_thread, NULL, pair_thread_fn, a);

	return true;
}

static bool ml_resolution_modified(obs_properties_t *props,
				   obs_property_t *property,
				   obs_data_t *settings)
{
	UNUSED_PARAMETER(property);
	const char *sel = obs_data_get_string(settings, "resolution");
	bool is_custom = (strcmp(sel, "Custom") == 0);

	obs_property_set_visible(obs_properties_get(props, "width"), is_custom);
	obs_property_set_visible(obs_properties_get(props, "height"),
				  is_custom);
	return true;
}

static bool ml_codec_modified(obs_properties_t *props, obs_property_t *property,
			      obs_data_t *settings)
{
	UNUSED_PARAMETER(property);
	int codec = (int)obs_data_get_int(settings, "codec");
	bool supports_hdr = (codec != CODEC_H264);

	obs_property_t *hdr_prop = obs_properties_get(props, "hdr");
	obs_property_set_enabled(hdr_prop, supports_hdr);
	if (!supports_hdr)
		obs_data_set_bool(settings, "hdr", false);
	return true;
}

static bool ml_refresh_apps_clicked(obs_properties_t *props,
				    obs_property_t *property, void *data)
{
	(void)property;
	struct moonlight_source *ctx = data;
	obs_property_t *app_list = obs_properties_get(props, "app_id");
	obs_property_list_clear(app_list);

	if (!ctx->nvhttp.server.paired) {
		obs_property_list_add_int(app_list, "(pair with host first)",
					   0);
		return true;
	}

	PAPP_LIST list = NULL;
	if (nvhttp_get_applist(&ctx->nvhttp, &list) != 0 || !list) {
		obs_property_list_add_int(app_list, "(failed to load apps)",
					   0);
		return true;
	}
	for (PAPP_LIST app = list; app; app = app->next)
		obs_property_list_add_int(app_list, app->name, app->id);
	nvhttp_free_applist(list);

	return true;
}

static bool ml_reconnect_clicked(obs_properties_t *props,
				 obs_property_t *p, void *data)
{
	(void)props;
	(void)p;

	struct moonlight_source *ctx = data;
	if (!ctx)
		return false;

	blog(LOG_INFO, "[Rizip Moonlight] Reconnect requested from UI");

	/* Tell Sunshine to cancel any stale session */
	nvhttp_cancel(&ctx->nvhttp);

	/* Stop the current stream thread */
	atomic_store(&ctx->should_stop, true);
	if (!pthread_t_is_zero(ctx->stream_thread)) {
		pthread_join(ctx->stream_thread, NULL);
		memset(&ctx->stream_thread, 0, sizeof(ctx->stream_thread));
	}
	atomic_store(&ctx->should_stop, false);

	/* Update status */
	snprintf(ctx->connection_status, sizeof(ctx->connection_status),
		 "Reconnecting...");
	obs_data_t *settings = obs_source_get_settings(ctx->source);
	obs_data_set_string(settings, "connection_status",
			    ctx->connection_status);
	obs_source_update(ctx->source, settings);
	obs_data_release(settings);

	/* Start a fresh stream thread */
	pthread_create(&ctx->stream_thread, NULL, stream_thread_fn, ctx);

	return true;
}

static bool ml_check_running_clicked(obs_properties_t *props,
				     obs_property_t *p, void *data)
{
	(void)p;
	struct moonlight_source *ctx = data;
	if (!ctx || !ctx->source)
		return true;

	/* Query which app is running on the host, if any */
	PAPP_LIST list = NULL;
	int app_id = 0;
	const char *name = NULL;
	if (ctx->nvhttp.server.paired &&
	    nvhttp_get_running_app(&ctx->nvhttp, &app_id) == 0 && app_id > 0 &&
	    nvhttp_get_applist(&ctx->nvhttp, &list) == 0) {
		for (PAPP_LIST app = list; app; app = app->next) {
			if (app->id == app_id) {
				name = app->name;
				break;
			}
		}
	}
	if (list)
		nvhttp_free_applist(list);

	char label[300];
	if (name)
		snprintf(label, sizeof(label), "Running: %s (ID %d)", name,
			 app_id);
	else if (app_id > 0)
		snprintf(label, sizeof(label), "Game is running (ID %d)",
			 app_id);
	else
		snprintf(label, sizeof(label), "No game running");

	obs_data_t *settings = obs_source_get_settings(ctx->source);
	if (settings) {
		obs_data_set_string(settings, "running_game", label);
		obs_properties_apply_settings(props, settings);
		obs_data_release(settings);
	}

	return true;
}

static obs_properties_t *ml_get_properties(void *data)
{
	struct moonlight_source *ctx = data;
	obs_properties_t *props = obs_properties_create();

	/* ---- Connection ---- */
	obs_properties_t *conn_props = obs_properties_create();
	obs_properties_add_group(props, "conn_group", "Connection",
				  OBS_GROUP_NORMAL, conn_props);

	obs_properties_add_text(conn_props, "host", "Sunshine Host / IP",
				OBS_TEXT_DEFAULT);
	obs_properties_add_int(conn_props, "port", "Port", 1, 65535, 1);
	obs_properties_add_text(conn_props, "pin", "Pairing PIN",
				OBS_TEXT_PASSWORD);
	obs_properties_add_button(conn_props, "pair_btn", "Pair Device",
				  ml_pair_clicked);
	obs_properties_add_text(conn_props, "pair_status", "Pairing Status",
				OBS_TEXT_INFO);

	/* ---- Application ---- */
	obs_properties_t *app_props = obs_properties_create();
	obs_properties_add_group(props, "app_group", "Application",
				  OBS_GROUP_NORMAL, app_props);

	obs_property_t *app_list = obs_properties_add_list(
		app_props, "app_id", "App", OBS_COMBO_TYPE_LIST,
		OBS_COMBO_FORMAT_INT);

	if (ctx && ctx->nvhttp.server.paired) {
		PAPP_LIST list = NULL;
		if (nvhttp_get_applist(&ctx->nvhttp, &list) == 0 && list) {
			for (PAPP_LIST app = list; app; app = app->next)
				obs_property_list_add_int(app_list, app->name, app->id);
			nvhttp_free_applist(list);
		}
	}
	if (obs_property_list_item_count(app_list) == 0)
		obs_property_list_add_int(app_list, "(pair, then Refresh Apps)", -1);

	obs_properties_add_button(app_props, "refresh_apps", "Refresh Apps",
				  ml_refresh_apps_clicked);
	obs_properties_add_text(app_props, "running_game", "Running Game",
				OBS_TEXT_INFO);
	obs_properties_add_button(app_props, "check_running", "Check Running Game",
				  ml_check_running_clicked);

	/* ---- Stream Settings ---- */
	obs_properties_t *stream_props = obs_properties_create();
	obs_properties_add_group(props, "stream_group", "Stream Settings",
				  OBS_GROUP_NORMAL, stream_props);

	obs_property_t *res_list = obs_properties_add_list(
		stream_props, "resolution", "Resolution", OBS_COMBO_TYPE_LIST,
		OBS_COMBO_FORMAT_STRING);
	for (size_t i = 0; i < sizeof(RES_PRESETS) / sizeof(RES_PRESETS[0]); i++)
		obs_property_list_add_string(res_list, RES_PRESETS[i].label,
					      RES_PRESETS[i].label);
	obs_property_set_modified_callback(res_list, ml_resolution_modified);

	obs_properties_add_int(stream_props, "width", "Custom Width", 640, 7680, 2);
	obs_properties_add_int(stream_props, "height", "Custom Height", 360, 4320, 2);

	obs_property_t *fps_list = obs_properties_add_list(
		stream_props, "fps", "Frame Rate", OBS_COMBO_TYPE_LIST,
		OBS_COMBO_FORMAT_INT);
	for (size_t i = 0; i < sizeof(FPS_PRESETS) / sizeof(FPS_PRESETS[0]); i++) {
		char label[8];
		snprintf(label, sizeof(label), "%d", FPS_PRESETS[i]);
		obs_property_list_add_int(fps_list, label, FPS_PRESETS[i]);
	}

	obs_property_t *codec_list = obs_properties_add_list(
		stream_props, "codec", "Codec", OBS_COMBO_TYPE_LIST,
		OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(codec_list, "H.264", CODEC_H264);
	obs_property_list_add_int(codec_list, "HEVC", CODEC_HEVC);
	obs_property_list_add_int(codec_list, "AV1", CODEC_AV1);
	obs_property_set_modified_callback(codec_list, ml_codec_modified);

	obs_properties_add_bool(stream_props, "hdr", "HDR");
	if (ctx) {
		obs_property_set_enabled(obs_properties_get(stream_props, "hdr"),
					  ctx->codec != CODEC_H264);
	}

	obs_properties_add_int_slider(stream_props, "bitrate_mbps", "Bitrate (Mbps)",
				       1, 1000, 1);

	/* ---- Decoder ---- */
	obs_properties_t *dec_props = obs_properties_create();
	obs_properties_add_group(props, "dec_group", "Decoder",
				  OBS_GROUP_NORMAL, dec_props);

	obs_property_t *dec_list = obs_properties_add_list(
		dec_props, "decoder_mode", "Decoder Mode", OBS_COMBO_TYPE_LIST,
		OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(dec_list, "Auto (Recommended)", 0);
	obs_property_list_add_int(dec_list, "Hardware (NVDEC)", 1);
	obs_property_list_add_int(dec_list, "Software (CPU)", 2);

	/* ---- Status ---- */
	obs_properties_t *status_props = obs_properties_create();
	obs_properties_add_group(props, "status_group", "Status",
				  OBS_GROUP_NORMAL, status_props);

	obs_properties_add_button(status_props, "reconnect_btn", "Reconnect",
				  ml_reconnect_clicked);
	obs_properties_add_text(status_props, "connection_status", "Connection",
				OBS_TEXT_INFO);

	return props;
}

struct obs_source_info moonlight_source_info = {
	.id = "moonlight_source",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO,
	.get_name = ml_get_name,
	.create = ml_create,
	.destroy = ml_destroy,
	.update = ml_update,
	.get_defaults = ml_get_defaults,
	.get_properties = ml_get_properties,
};

// SONIC ROBO BLAST 2
//-----------------------------------------------------------------------------
// Copyright (C) 2023 by LJ Sonic
//
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  movie_decode_libav.c
/// \brief Movie decoding implementation using FFmpeg's libav

#include "movie_decode_libav.h"
#include "byteptr.h"
#include "doomdef.h"
#include "doomtype.h"
#include "libavutil/imgutils.h"
#include "s_sound.h"
#include "v_video.h"
#include "w_wad.h"

#if defined(__GNUC__) || defined(__clang__)
	// Because of swr_convert not using const on the input buffer's pointer
    #pragma GCC diagnostic ignored "-Wcast-qual"
#endif

#define IO_BUFFER_SIZE (8 * 1024)
#define STREAM_BUFFER_TIME 4000
#define NUM_PACKETS 32
#define SAMPLE_RATE 44100
#define MAX_AUDIO_DESYNC 200
#define MAX_SEEK_DISTANCE 10000

#define POST_MAX_HEIGHT 254
#define POST_BASE_BYTES 4

static void SwapAVImages(avimage_t *image1, avimage_t *image2)
{
	avimage_t tmp = *image1;
	*image1 = *image2;
	*image2 = tmp;
}

//
// CIRCULAR BUFFER
//

static void InitialiseBuffer(moviebuffer_t *buffer, INT32 capacity, INT32 slotsize)
{
	buffer->capacity = capacity;
	buffer->slotsize = slotsize;
	buffer->start = 0;
	buffer->size = 0;
	buffer->dynamic = false;

	buffer->data = calloc(capacity, slotsize);
	if (!buffer->data)
		I_Error("libav: cannot allocate buffer");
}

static void InitialiseDynamicBuffer(moviebuffer_t *buffer, INT32 capacity, INT32 slotsize)
{
	InitialiseBuffer(buffer, capacity, slotsize);
	buffer->dynamic = true;
}

static void UninitialiseBuffer(moviebuffer_t *buffer)
{
	free(buffer->data);
}

static void CloneBuffer(moviebuffer_t *dst, moviebuffer_t *src)
{
	memcpy(dst, src, sizeof(*dst));

	dst->data = calloc(dst->capacity, dst->slotsize);
	if (!dst->data)
		I_Error("libav: cannot allocate buffer");

	memcpy(dst->data, src->data, dst->capacity * dst->slotsize);
}

static void *GetBufferSlot(const moviebuffer_t *buffer, INT32 index)
{
	if (index < 0)
		return NULL;
	if (index >= buffer->size)
		I_Error("libav: buffer index out of bounds");

	index = (buffer->start + index) % buffer->capacity;
	return &((UINT8*)buffer->data)[index * buffer->slotsize];
}

static void *PeekBuffer(const moviebuffer_t *buffer)
{
	return GetBufferSlot(buffer, 0);
}

static void GrowBuffer(moviebuffer_t *buffer)
{
	INT32 oldcapacity = buffer->capacity;
	INT32 oldstart = buffer->start;
	INT32 slotsize = buffer->slotsize;

	buffer->capacity *= 2;

	buffer->data = realloc(buffer->data, buffer->capacity * slotsize);
	if (!buffer->data)
		I_Error("libav: cannot grow buffer");

	if (oldstart + buffer->size > oldcapacity)
	{
		buffer->start += buffer->capacity - oldcapacity;

		void *src = (UINT8*)buffer->data + oldstart * slotsize;
		void *dst = (UINT8*)buffer->data + buffer->start * slotsize;
		size_t size = (oldcapacity - oldstart) * slotsize;

		memmove(dst, src, size);
	}
}

static void *EnqueueBuffer(moviebuffer_t *buffer, void *srcslot)
{
	if (buffer->size == buffer->capacity)
	{
		if (buffer->dynamic)
			GrowBuffer(buffer);
		else
			I_Error("libav: buffer is full");
	}

	buffer->size++;
	void *slot = GetBufferSlot(buffer, buffer->size - 1);

	if (srcslot)
		memcpy(slot, srcslot, buffer->slotsize);

	return slot;
}

static void ShrinkBuffer(moviebuffer_t *buffer)
{
	INT32 oldcapacity = buffer->capacity;
	INT32 oldstart = buffer->start;
	INT32 slotsize = buffer->slotsize;

	if (buffer->capacity <= 1)
		return;

	buffer->capacity /= 2;

	if (oldstart + buffer->size > buffer->capacity)
	{
		INT32 offset = oldcapacity - buffer->capacity;

		if (buffer->start >= buffer->capacity)
			buffer->start -= offset;

		INT32 srcindex = max(oldstart, buffer->capacity);
		void *src = (UINT8*)buffer->data + srcindex * slotsize;
		void *dst = (UINT8*)src - offset * slotsize;
		size_t size = (min(oldstart + buffer->size, oldcapacity) - srcindex) * slotsize;

		memmove(dst, src, size);
	}

	buffer->data = realloc(buffer->data, buffer->capacity * slotsize);
	if (!buffer->data)
		I_Error("libav: cannot shrink buffer");
}

static void DequeueBuffer(moviebuffer_t *buffer, void *dstslot)
{
	if (dstslot)
		memcpy(dstslot, PeekBuffer(buffer), buffer->slotsize);

	buffer->start = (buffer->start + 1) % buffer->capacity;
	buffer->size--;

	if (buffer->dynamic && buffer->size <= buffer->capacity / 4)
		ShrinkBuffer(buffer);
}

static void *DequeueBufferIntoBuffer(moviebuffer_t *dst, moviebuffer_t *src)
{
	void *dstslot = EnqueueBuffer(dst, NULL);
	DequeueBuffer(src, dstslot);
	return dstslot;
}

static void DequeueWholeBufferIntoBuffer(moviebuffer_t *dst, moviebuffer_t *src)
{
	while (src->size > 0)
		DequeueBufferIntoBuffer(dst, src);
}

//
// TIME CONVERSION
//

static INT64 PTSToSamples(movie_t *movie, INT64 pts)
{
	AVRational oldtb = movie->audiostream.stream->time_base;
	AVRational newtb = { 1, SAMPLE_RATE };

	return av_rescale_q(pts, oldtb, newtb);
}

static INT64 SamplesToPTS(movie_t *movie, INT64 numsamples)
{
	AVRational oldtb = { 1, SAMPLE_RATE };
	AVRational newtb = movie->audiostream.stream->time_base;

	return av_rescale_q(numsamples, oldtb, newtb);
}

static INT64 SamplesToMS(INT64 numsamples)
{
	AVRational oldtb = { 1, SAMPLE_RATE };
	AVRational newtb = { 1, 1000 };

	return av_rescale_q(numsamples, oldtb, newtb);
}

static INT64 MSToSamples(INT64 ms)
{
	AVRational oldtb = { 1, 1000 };
	AVRational newtb = { 1, SAMPLE_RATE };

	return av_rescale_q(ms, oldtb, newtb);
}

static INT64 VideoPTSToMS(movie_t *movie, INT64 pts)
{
	AVRational oldtb = movie->videostream.stream->time_base;
	AVRational newtb = { 1, 1000 };

	return av_rescale_q(pts, oldtb, newtb);
}

static INT64 MSToVideoPTS(movie_t *movie, INT64 ms)
{
	AVRational oldtb = { 1, 1000 };
	AVRational newtb = movie->videostream.stream->time_base;

	return av_rescale_q(ms, oldtb, newtb);
}

static INT64 MSToAudioPTS(movie_t *movie, INT64 ms)
{
	AVRational oldtb = { 1, 1000 };
	AVRational newtb = movie->audiostream.stream->time_base;

	return av_rescale_q(ms, oldtb, newtb);
}

static INT64 MSToSubtitlePTS(movie_t *movie, INT64 ms)
{
	AVRational oldtb = { 1, 1000 };
	AVRational newtb = movie->subtitlestream.stream->time_base;

	return av_rescale_q(ms, oldtb, newtb);
}

static INT64 PTSToMS(INT64 pts)
{
	AVRational newtb = { 1, 1000 };

	return av_rescale_q(pts, AV_TIME_BASE_Q, newtb);
}

//
// MISCELLANEOUS GETTERS
//

static INT64 GetVideoFrameEndPTS(movievideoframe_t *frame)
{
	return frame->pts + frame->duration;
}

static INT64 GetAudioFrameEndPTS(movie_t *movie, movieaudioframe_t *frame)
{
	return frame->pts + SamplesToPTS(movie, frame->numsamples);
}

static INT64 GetSubtitleFrameEndPTS(moviesubtitleframe_t *frame)
{
	return frame->pts + frame->duration;
}

static INT64 GetAudioFrameEndSample(movieaudioframe_t *frame)
{
	return frame->firstsampleposition + frame->numsamples;
}

static INT32 GetBytesPerPatchColumn(const moviedecodeworker_t *worker)
{
	INT32 height = worker->videostream.codeccontext->height;
	INT32 numpostspercolumn = (height + POST_MAX_HEIGHT - 1) / POST_MAX_HEIGHT;
	return height + numpostspercolumn * POST_BASE_BYTES + 1;
}

static INT32 FindVideoBufferIndexForPosition(movie_t *movie, INT64 pts)
{
	INT32 i;

	for (i = movie->videostream.buffer.size - 1; i >= 0; i--)
	{
		movievideoframe_t *frame = GetBufferSlot(&movie->videostream.buffer, i);
		if (frame->pts <= pts)
			return i;
	}

	return -1;
}

static INT32 FindAudioBufferIndexForPosition(movie_t *movie, INT64 sample)
{
	INT32 i;

	for (i = 0; i < movie->audiostream.buffer.size; i++)
	{
		movieaudioframe_t *frame = GetBufferSlot(&movie->audiostream.buffer, i);
		if (frame->firstsampleposition <= sample && sample < GetAudioFrameEndSample(frame))
			return i;
	}

	return -1;
}

static boolean IsPTSInVideoBuffer(movie_t *movie, INT64 pts)
{
	moviebuffer_t *buffer = &movie->videostream.buffer;

	if (buffer->size == 0)
		return false;

	movievideoframe_t *firstframe = GetBufferSlot(buffer, 0);
	movievideoframe_t *lastframe = GetBufferSlot(buffer, buffer->size - 1);

	return (firstframe->pts <= pts && pts < GetVideoFrameEndPTS(lastframe));
}

static INT64 GetSamplesPerFrame(INT64 numsamples, INT64 inputsamplerate)
{
	return numsamples * SAMPLE_RATE / inputsamplerate + 1;
}

//
// DECODING WORKER INITIALISATION
//

static void AllocateAVImage(moviedecodeworker_t *worker, avimage_t *image, enum AVPixelFormat pixelformat, int alignment)
{
	AVCodecContext *context = worker->videostream.codeccontext;

	// IMPORTANT NOTE:
	// context->height + 1 is a hack I had to resort to because libav,
	// for some reason, writes slightly past the allocated buffer,
	// probably as a result of SSE2/AVX-related optimisations.
	// I suspect this is a bug specific to the 32-bit versions of libav.
	// Not very elegant, but this was the simplest sane solution I could
	// think of that has essentially no downsides beyond a ~1% memory waste.

	image->datasize = av_image_alloc(
		image->data, image->linesize,
		context->width, context->height + 1,
		pixelformat, alignment
	);
	if (image->datasize < 0)
		I_Error("libav: cannot allocate image");
}

static AVCodecContext *InitialiseDecoding(AVStream *stream)
{
	const AVCodec *codec;
	AVCodecContext *codeccontext;

	if (!stream)
		return NULL;

	codec = avcodec_find_decoder(stream->codecpar->codec_id);
	if (!codec)
		I_Error("libav: cannot find codec");

	codeccontext = avcodec_alloc_context3(codec);
	if (!codeccontext)
		I_Error("libav: cannot allocate codec context");

	if (avcodec_parameters_to_context(codeccontext, stream->codecpar) < 0)
		I_Error("libav: cannot copy parameters to codec context");

	if (avcodec_open2(codeccontext, codec, NULL) < 0)
		I_Error("libav: cannot open codec");

	return codeccontext;
}

static void InitialiseImages(moviedecodeworker_t *worker)
{
	for (INT32 i = 0; i < worker->videostream.framepool.capacity; i++)
	{
		movievideoframe_t frame;

		if (worker->usepatches)
		{
			INT32 size = worker->videostream.codeccontext->width * (sizeof(UINT32) + GetBytesPerPatchColumn(worker));
			frame.image.patch = malloc(size);
			if (!frame.image.patch)
				I_Error("libav: cannot allocate patch data");
		}
		else
		{
			AllocateAVImage(worker, &frame.image.rgba, AV_PIX_FMT_RGBA, 1);
		}

		EnqueueBuffer(&worker->videostream.framepool, &frame);
	}

	AllocateAVImage(worker, &worker->yuv444image, AV_PIX_FMT_YUV444P, 32); // 32-byte alignment, for SSE/AVX
	AllocateAVImage(worker, &worker->rgbaimage, AV_PIX_FMT_RGBA, 1);
}

static void InitialiseVideoBuffer(movie_t *movie)
{
	AVRational *fps = &movie->videostream.stream->avg_frame_rate;
	InitialiseBuffer(
		&movie->videostream.buffer,
		(INT64)STREAM_BUFFER_TIME / 1000 * fps->num / fps->den,
		sizeof(movievideoframe_t)
	);
}

static void InitialiseAudioBuffer(movie_t *movie)
{
	if (movie->audiostream.stream)
		InitialiseDynamicBuffer(&movie->audiostream.buffer, 1, sizeof(movieaudioframe_t));
}

static void InitialiseSubtitleBuffer(movie_t *movie)
{
	if (movie->subtitlestream.stream)
		InitialiseDynamicBuffer(&movie->subtitlestream.buffer, 1, sizeof(moviesubtitleframe_t));
}

static void InitialisePacketQueue(moviedecodeworker_t *worker)
{
	InitialiseBuffer(&worker->packetqueue, NUM_PACKETS, sizeof(AVPacket*));
	CloneBuffer(&worker->packetpool, &worker->packetqueue);
	for (INT32 i = 0; i < worker->packetpool.capacity; i++)
	{
		AVPacket *packet = av_packet_alloc();
		if (!packet)
			I_Error("libav: cannot allocate packet");

		EnqueueBuffer(&worker->packetpool, &packet);
	}
}

static void InitialiseVideoConversion(moviedecodeworker_t *worker)
{
	worker->frame = av_frame_alloc();
	if (!worker->frame)
		I_Error("libav: cannot allocate frame");

	int width = worker->videostream.codeccontext->width;
	int height = worker->videostream.codeccontext->height;

	worker->yuv444scalingcontext = sws_getContext(
		width, height, worker->videostream.codeccontext->pix_fmt,
		width, height, AV_PIX_FMT_YUV444P,
		SWS_BILINEAR,
		NULL,
		NULL,
		NULL
	);
	if (!worker->yuv444scalingcontext)
		I_Error("libav: cannot create YUV444 scaling context");

	worker->rgbascalingcontext = sws_getContext(
		width, height, worker->usedithering ? AV_PIX_FMT_YUV444P : worker->videostream.codeccontext->pix_fmt,
		width, height, AV_PIX_FMT_RGBA,
		SWS_BILINEAR,
		NULL,
		NULL,
		NULL
	);
	if (!worker->rgbascalingcontext)
		I_Error("libav: cannot create RGBA scaling context");

	InitColorLUT(&worker->colorlut, pMasterPalette, true);
}

static void InitialiseAudioConversion(moviedecodeworker_t *worker)
{
	if (worker->audiostream.index < 0)
		return;

	AVCodecContext *audiocodeccontext = worker->audiostream.codeccontext;

#if LIBAVUTIL_VERSION_MAJOR < 59 // FF_API_OLD_CHANNEL_LAYOUT
	worker->resamplingcontext = swr_alloc_set_opts(
		NULL,
		audiocodeccontext->channel_layout, AV_SAMPLE_FMT_S16, SAMPLE_RATE,
		audiocodeccontext->channel_layout, audiocodeccontext->sample_fmt, audiocodeccontext->sample_rate,
		0, NULL
	);
#else
	if (swr_alloc_set_opts2(
		&worker->resamplingcontext,
		&audiocodeccontext->ch_layout, AV_SAMPLE_FMT_S16, SAMPLE_RATE,
		&audiocodeccontext->ch_layout, audiocodeccontext->sample_fmt, audiocodeccontext->sample_rate,
		0, NULL
	))
		I_Error("libav: cannot allocate resampling context");
#endif
		

	if (!worker->resamplingcontext)
		I_Error("libav: cannot allocate resampling context");

	if (swr_init(worker->resamplingcontext))
		I_Error("libav: cannot initialise resampling context");
}

static void InitialiseDecodeWorker(movie_t *movie)
{
	moviedecodeworker_t *worker = &movie->decodeworker;
	moviestream_t *vstream = &movie->videostream;
	moviestream_t *astream = &movie->audiostream;
	moviestream_t *sstream = &movie->subtitlestream;

	worker->usepatches = movie->usepatches;
	worker->usedithering = movie->usedithering;
	worker->videostream.index = vstream->index;
	worker->audiostream.index = astream->index;
	worker->subtitlestream.index = sstream->index;
	worker->videostream.codeccontext = InitialiseDecoding(vstream->stream);
	worker->audiostream.codeccontext = InitialiseDecoding(astream->stream);
	worker->subtitlestream.codeccontext = InitialiseDecoding(sstream->stream);
	CloneBuffer(&worker->videostream.framequeue, &vstream->buffer);
	CloneBuffer(&worker->videostream.framepool, &vstream->buffer);
	CloneBuffer(&worker->audiostream.framequeue, &astream->buffer);
	CloneBuffer(&worker->subtitlestream.framequeue, &sstream->buffer);
	InitialiseImages(worker);
	InitialisePacketQueue(worker);
	InitialiseVideoConversion(worker);
	InitialiseAudioConversion(worker);
}

//
// DECODING WORKER DEINITIALISATION
//

static void FlushVideoFrameBuffers(movie_t *movie)
{
	moviedecodeworkerstream_t *workerstream = &movie->decodeworker.videostream;

	DequeueWholeBufferIntoBuffer(&workerstream->framepool, &movie->videostream.buffer);
	DequeueWholeBufferIntoBuffer(&workerstream->framepool, &workerstream->framequeue);
}

static void FlushAudioFrameQueue(moviebuffer_t *queue)
{
	while (queue->size > 0)
	{
		movieaudioframe_t *frame = PeekBuffer(queue);
		av_freep(&frame->samples[0]);
		DequeueBuffer(queue, NULL);
	}
}

static void FlushAudioFrameBuffers(movie_t *movie)
{
	FlushAudioFrameQueue(&movie->audiostream.buffer);
	FlushAudioFrameQueue(&movie->decodeworker.audiostream.framequeue);
}

static void FlushSubtitleFrameQueue(moviebuffer_t *queue)
{
	while (queue->size > 0)
	{
		moviesubtitleframe_t *frame = PeekBuffer(queue);
		avsubtitle_free(&frame->subtitle);
		free(frame->text);
		DequeueBuffer(queue, NULL);
	}
}

static void FlushSubtitleFrameBuffers(movie_t *movie)
{
	FlushSubtitleFrameQueue(&movie->subtitlestream.buffer);
	FlushSubtitleFrameQueue(&movie->decodeworker.subtitlestream.framequeue);
}

static void UninitialiseImages(movie_t *movie)
{
	moviedecodeworker_t *worker = &movie->decodeworker;

	FlushVideoFrameBuffers(movie);

	while (worker->videostream.framepool.size > 0)
	{
		movievideoframe_t *frame = PeekBuffer(&worker->videostream.framepool);

		if (movie->usepatches)
			free(frame->image.patch);
		else
			av_freep(&frame->image.rgba.data[0]);

		DequeueBuffer(&worker->videostream.framepool, NULL);
	}

	av_freep(&worker->yuv444image.data[0]);
	av_freep(&worker->rgbaimage.data[0]);
}

static void UninitialiseDecodeWorkerVideoStream(movie_t *movie)
{
	FlushVideoFrameBuffers(movie);
	UninitialiseImages(movie);
	UninitialiseBuffer(&movie->decodeworker.videostream.framepool);
	UninitialiseBuffer(&movie->decodeworker.videostream.framequeue);
	avcodec_free_context(&movie->decodeworker.videostream.codeccontext);
}

static void UninitialiseDecodeWorkerAudioStream(movie_t *movie)
{
	FlushAudioFrameBuffers(movie);
	UninitialiseBuffer(&movie->decodeworker.audiostream.framequeue);
	avcodec_free_context(&movie->decodeworker.audiostream.codeccontext);
}

static void UninitialiseDecodeWorkerSubtitleStream(movie_t *movie)
{
	FlushSubtitleFrameBuffers(movie);
	UninitialiseBuffer(&movie->decodeworker.subtitlestream.framequeue);
	avcodec_free_context(&movie->decodeworker.subtitlestream.codeccontext);
}

static void UninitialisePacketQueue(moviedecodeworker_t *worker)
{
	DequeueWholeBufferIntoBuffer(&worker->packetpool, &worker->packetqueue);
	while (worker->packetpool.size > 0)
	{
		av_packet_free(PeekBuffer(&worker->packetpool));
		DequeueBuffer(&worker->packetpool, NULL);
	}
	UninitialiseBuffer(&worker->packetpool);
	UninitialiseBuffer(&worker->packetqueue);
}

static void UninitialiseDecodeWorker(movie_t *movie)
{
	moviedecodeworker_t *worker = &movie->decodeworker;

	UninitialiseDecodeWorkerVideoStream(movie);
	UninitialiseDecodeWorkerAudioStream(movie);
	UninitialiseDecodeWorkerSubtitleStream(movie);
	UninitialisePacketQueue(worker);
	sws_freeContext(worker->yuv444scalingcontext);
	sws_freeContext(worker->rgbascalingcontext);
	swr_free(&worker->resamplingcontext);
	av_frame_free(&worker->frame);
}

static void StopDecoderThread(moviedecodeworker_t *worker)
{
	I_lock_mutex(&worker->mutex);
	worker->stopping = true;
	I_unlock_mutex(worker->mutex);

	I_wake_one_cond(&worker->cond);

	boolean stopping;
	do
	{
		I_lock_mutex(&worker->mutex);
		stopping = worker->stopping;
		I_unlock_mutex(worker->mutex);
	} while (stopping);
}

//
// DECODING WORKER THREAD
//

static void ParseSubtitleFrame(moviedecodeworker_t *worker, AVSubtitle *subtitle, AVPacket *packet)
{
	moviesubtitleframe_t frame;
	const char *textwithoutass = "";

	frame.pts = packet->pts;
	frame.duration = packet->duration;
	frame.subtitle = *subtitle;

	if (subtitle->num_rects > 0)
	{
		// Skip 8 commas to get only the text field
		const char *ass = subtitle->rects[0]->ass;
		for (size_t i = 0; i < 8; i++)
			ass = strchr(ass, ',') + 1;
		textwithoutass = ass;
	}

	frame.text = malloc(strlen(textwithoutass) + 1);
	if (!frame.text)
		I_Error("libav: cannot allocate subtitle text");

	// Copy and substitute "\N" with newlines
	INT32 pos = 0;
	INT32 len = 0;
	while (textwithoutass[pos] != '\0')
	{
		if (textwithoutass[pos] == '\\' && textwithoutass[pos + 1] == 'N')
		{
			frame.text[len] = '\n';
			len++;
			pos += 2;
		}
		else
		{
			frame.text[len] = textwithoutass[pos];
			len++;
			pos++;
		}
	}
	frame.text[len] = '\0';

	I_lock_mutex(&worker->mutex);
	EnqueueBuffer(&worker->subtitlestream.framequeue, &frame);
	I_unlock_mutex(worker->mutex);
}

static void SendPacket(moviedecodeworker_t *worker)
{
	AVCodecContext *context;
	AVPacket *packet;

	if (worker->packetqueue.size == 0)
		return;

	AVPacket **packetslot = DequeueBufferIntoBuffer(&worker->packetpool, &worker->packetqueue);
	packet = *packetslot;

	if (packet->stream_index == worker->videostream.index)
		context = worker->videostream.codeccontext;
	else if (packet->stream_index == worker->audiostream.index)
		context = worker->audiostream.codeccontext;
	else if (packet->stream_index == worker->subtitlestream.index)
		context = worker->subtitlestream.codeccontext;
	else
		I_Error("libav: unexpected packet");

	if (packet->stream_index == worker->subtitlestream.index)
	{
		AVSubtitle subtitle;
		int gotsubtitle;

		if (avcodec_decode_subtitle2(context, &subtitle, &gotsubtitle, packet) < 0)
			I_Error("libav: cannot send packet to the decoder");
		if (gotsubtitle)
			ParseSubtitleFrame(worker, &subtitle, packet);
	}
	else
	{
		if (avcodec_send_packet(context, packet) < 0)
			I_Error("libav: cannot send packet to the decoder");
	}

	av_packet_unref(packet);
}

static boolean ReceiveFrame(moviedecodeworker_t *worker, moviedecodeworkerstream_t *stream)
{
	if (stream->index < 0)
		return false;

	int error = avcodec_receive_frame(stream->codeccontext, worker->frame);

	if (error == 0) // Frame received successfully
		return true;
	else if (error == AVERROR_EOF) // End of movie reached
		return false;
	else if (error == AVERROR(EAGAIN)) // More packets needed
		return false;
	else // Error
		I_Error("libav: cannot receive frame");
}

static SINT8 dithermatrix[8][8] = {
	{ -31.5,   0.5, -23.5,   8.5, -27.5,   4.5, -19.5,  12.5 },
	{  16.5, -15.5,  24.5,  -7.5,  20.5, -11.5,  28.5,  -3.5 },
	{  -9.5,  22.5, -29.5,   2.5, -13.5,  18.5, -25.5,   6.5 },
	{  30.5,  -1.5,  14.5, -17.5,  26.5,  -5.5,  10.5, -21.5 },
	{ -28.5,   3.5, -20.5,  11.5, -32.5,   0.5, -24.5,   8.5 },
	{  19.5, -12.5,  27.5,  -4.5,  15.5, -16.5,  23.5,  -8.5 },
	{  -6.5,  25.5, -17.5,  14.5, -10.5,  21.5, -26.5,   5.5 },
	{  31.5,  -0.5,  13.5, -18.5,  29.5,  -2.5,   9.5, -22.5 },
};

// Assumes planar 4:4:4 Y'UV
static void DitherYUVImage(const moviedecodeworker_t *worker, UINT8 *restrict *restrict data, const int *restrict linesize)
{
	UINT8 *uplane = data[1];
	UINT8 *vplane = data[2];
	UINT32 width = worker->frame->width;
	UINT32 height = worker->frame->height;

	for (UINT32 y = 0; y < height; y++)
	{
		UINT32 i = y * linesize[1];

		for (UINT32 x = 0; x < width; x++)
		{
			INT32 offset = dithermatrix[y & 7][x & 7];
			uplane[i] = min(max(uplane[i] + offset, 0), 255);
			vplane[i] = min(max(vplane[i] - offset, 0), 255);

			i++;
		}
	}
}

static void ConvertRGBAToPatch(const moviedecodeworker_t *worker, const UINT8 * restrict src, UINT8 * restrict dst)
{
	INT32 width = worker->frame->width;
	INT32 height = worker->frame->height;
	const UINT16 *lut = worker->colorlut.table;
	INT32 stride = 4 * width;

	// Write column offsets
	INT32 bytespercolumn = GetBytesPerPatchColumn(worker);
	for (INT32 x = 0; x < width; x++)
		WRITEUINT32(dst, 8 + width * sizeof(UINT32) + x * bytespercolumn);

	for (INT32 x = 0; x < width; x++)
	{
		INT32 y = 0;
		const UINT8 *srcptr = &src[4 * x];

		// Write posts
		while (y < height)
		{
			INT32 postend = min(y + POST_MAX_HEIGHT, height);

			// Header
			WRITEUINT8(dst, y ? POST_MAX_HEIGHT : 0); // Top delta
			WRITEUINT8(dst, postend - y); // Length
			WRITEUINT8(dst, 0); // Unused

			// Pixel data
			while (y < postend)
			{
				UINT8 r = srcptr[0];
				UINT8 g = srcptr[1];
				UINT8 b = srcptr[2];
				UINT8 i = lut[CLUTINDEX(r, g, b)];
				WRITEUINT8(dst, i);

				srcptr += stride;
				y++;
			}

			// Unused trail byte
			WRITEUINT8(dst, 0);
		}

		// Terminate column
		WRITEUINT8(dst, 0xFF);
	}
}

static void ParseVideoFrame(moviedecodeworker_t *worker)
{
	movievideoframe_t *frame = PeekBuffer(&worker->videostream.framepool);

	frame->id = worker->nextframeid;
	worker->nextframeid++;

	frame->pts = worker->frame->pts;
	frame->duration = 
#if LIBAVUTIL_VERSION_MAJOR < 59 // FF_API_PKT_DURATION
	worker->frame->pkt_duration;
#else
	worker->frame->duration;
#endif

	if (worker->usedithering)
	{
		// Convert from original format to Y'UV 4:4:4, suitable for dithering
		sws_scale(
			worker->yuv444scalingcontext,
			(UINT8 const * const *)worker->frame->data,
			worker->frame->linesize,
			0,
			worker->frame->height,
			worker->yuv444image.data,
			worker->yuv444image.linesize
		);

		DitherYUVImage(worker, worker->yuv444image.data, worker->yuv444image.linesize);

		// Convert back to RGBA
		sws_scale(
			worker->rgbascalingcontext,
			(UINT8 const * const *)worker->yuv444image.data,
			worker->yuv444image.linesize,
			0,
			worker->frame->height,
			worker->rgbaimage.data,
			worker->rgbaimage.linesize
		);
	}
	else
	{
		// Convert from original format to RGBA
		sws_scale(
			worker->rgbascalingcontext,
			(UINT8 const * const *)worker->frame->data,
			worker->frame->linesize,
			0,
			worker->frame->height,
			worker->rgbaimage.data,
			worker->rgbaimage.linesize
		);
	}

	if (worker->usepatches)
		ConvertRGBAToPatch(worker, worker->rgbaimage.data[0], frame->image.patch);
	else
		SwapAVImages(&worker->rgbaimage, &frame->image.rgba);

	I_lock_mutex(&worker->mutex);
	DequeueBufferIntoBuffer(&worker->videostream.framequeue, &worker->videostream.framepool);
	I_unlock_mutex(worker->mutex);
}

static void ParseAudioFrame(moviedecodeworker_t *worker)
{
	movieaudioframe_t frame;

	INT64 maxsamples = GetSamplesPerFrame(worker->frame->nb_samples, worker->audiostream.codeccontext->sample_rate);

	if (!av_samples_alloc(
		frame.samples, NULL,
#if LIBAVUTIL_VERSION_MAJOR < 59 // FF_API_OLD_CHANNEL_LAYOUT
		worker->frame->channels,
#else
		worker->frame->ch_layout.nb_channels, 
#endif
		maxsamples,
		AV_SAMPLE_FMT_S16, 1
	))
		I_Error("libav: cannot allocate samples");

	int numoutputsamples = swr_convert(
		worker->resamplingcontext,
		frame.samples,
		maxsamples,
		(UINT8 const **)worker->frame->data,
		worker->frame->nb_samples
	);
	if (numoutputsamples < 0)
		I_Error("libav: cannot convert audio frame");

	frame.pts = worker->frame->pts;
	frame.numsamples = numoutputsamples;

	I_lock_mutex(&worker->mutex);
	EnqueueBuffer(&worker->audiostream.framequeue, &frame);
	I_unlock_mutex(worker->mutex);
}

static void FlushDecodeWorker(moviedecodeworker_t *worker)
{
	worker->flushing = true;
	DequeueWholeBufferIntoBuffer(&worker->packetpool, &worker->packetqueue);
	I_wake_one_cond(&worker->cond);
}

static void FlushStream(moviedecodeworker_t *worker, moviedecodeworkerstream_t *stream)
{
	if (!stream)
		return;

	// Flush the decoder
	if (avcodec_send_packet(stream->codeccontext, NULL) < 0)
		I_Error("libav: cannot flush decoder");

	while (true)
	{
		int error = avcodec_receive_frame(stream->codeccontext, worker->frame);
		if (error == 0)
			continue;
		else if (error == AVERROR_EOF)
			break;
		else
			I_Error("libav: cannot receive frame");
	}

	avcodec_flush_buffers(stream->codeccontext);

	I_lock_mutex(&worker->mutex);
	{
		if (stream == &worker->videostream)
			DequeueWholeBufferIntoBuffer(&stream->framepool, &stream->framequeue);
		else
			FlushAudioFrameQueue(&stream->framequeue);
	}
	I_unlock_mutex(worker->mutex);
}

static void FlushDecoding(moviedecodeworker_t *worker)
{
	FlushStream(worker, &worker->videostream);
	FlushStream(worker, &worker->audiostream);

	I_lock_mutex(&worker->mutex);
	worker->flushing = false;
	I_unlock_mutex(worker->mutex);
}

static void DecoderThread(moviedecodeworker_t *worker)
{
	I_lock_mutex(&worker->condmutex);

	while (true)
	{
		boolean stopping;
		INT64 flushing;
		boolean videoqueuefull;

		I_lock_mutex(&worker->mutex);
		{
			stopping = worker->stopping;
			flushing = worker->flushing;
			videoqueuefull = (worker->videostream.framepool.size == 0);
		}
		I_unlock_mutex(worker->mutex);

		if (stopping)
			break;
		if (flushing)
			FlushDecoding(worker);
		if (videoqueuefull)
		{
			I_hold_cond(&worker->cond, worker->condmutex);
			continue;
		}

		if (ReceiveFrame(worker, &worker->videostream))
		{
			ParseVideoFrame(worker);
		}
		else if (ReceiveFrame(worker, &worker->audiostream))
		{
			ParseAudioFrame(worker);
		}
		else
		{
			boolean sent = false;

			I_lock_mutex(&worker->mutex);
			{
				if (worker->packetqueue.size > 0)
				{
					SendPacket(worker);
					sent = true;
				}
			}
			I_unlock_mutex(worker->mutex);

			if (!sent)
				I_hold_cond(&worker->cond, worker->condmutex);
		}
	}

	I_lock_mutex(&worker->mutex);
	worker->stopping = false;
	I_unlock_mutex(worker->mutex);

	I_unlock_mutex(worker->condmutex);
}

//
// FRAME CLEARING
//

static void ClearOldestVideoFrame(movie_t *movie)
{
	DequeueBufferIntoBuffer(&movie->decodeworker.videostream.framepool, &movie->videostream.buffer);
	I_wake_one_cond(&movie->decodeworker.cond);
}

static void ClearOldestAudioFrame(movie_t *movie)
{
	movieaudioframe_t *frame = PeekBuffer(&movie->audiostream.buffer);
	av_freep(&frame->samples[0]);
	DequeueBuffer(&movie->audiostream.buffer, NULL);

	I_wake_one_cond(&movie->decodeworker.cond);
}

static void ClearOldestSubtitleFrame(movie_t *movie)
{
	moviesubtitleframe_t *frame = PeekBuffer(&movie->subtitlestream.buffer);
	avsubtitle_free(&frame->subtitle);
	free(frame->text);
	DequeueBuffer(&movie->subtitlestream.buffer, NULL);

	I_wake_one_cond(&movie->decodeworker.cond);
}

static void ClearOldVideoFrames(movie_t *movie)
{
	moviebuffer_t *buffer = &movie->videostream.buffer;
	INT64 limit = MSToVideoPTS(movie, movie->position - STREAM_BUFFER_TIME / 2);

	while (buffer->size > 0 && ((movievideoframe_t*)PeekBuffer(buffer))->pts < limit)
		ClearOldestVideoFrame(movie);
}

static void ClearOldAudioFrames(movie_t *movie)
{
	if (!movie->audiostream.stream)
		return;

	moviebuffer_t *buffer = &movie->audiostream.buffer;
	INT64 limit = max(MSToAudioPTS(movie, movie->position - STREAM_BUFFER_TIME / 2), 0);

	while (buffer->size > 0 && GetAudioFrameEndPTS(movie, PeekBuffer(buffer)) < limit)
		ClearOldestAudioFrame(movie);
}

static void ClearOldSubtitleFrames(movie_t *movie)
{
	if (!movie->subtitlestream.stream)
		return;

	moviebuffer_t *buffer = &movie->subtitlestream.buffer;
	INT64 limit = max(MSToSubtitlePTS(movie, movie->position - STREAM_BUFFER_TIME / 2), 0);

	while (buffer->size > 0 && GetSubtitleFrameEndPTS(PeekBuffer(buffer)) < limit)
		ClearOldestSubtitleFrame(movie);
}

static void ClearAllFrames(movie_t *movie)
{
	while (movie->videostream.buffer.size != 0)
		ClearOldestVideoFrame(movie);

	while (movie->audiostream.buffer.size != 0)
		ClearOldestAudioFrame(movie);

	while (movie->subtitlestream.buffer.size != 0)
		ClearOldestSubtitleFrame(movie);
}

//
// DEMUXING AND I/O
//

static lumpnum_t FindMovieLumpNum(const char *name)
{
	INT32 wadnum;

	for (wadnum = numwadfiles - 1; wadnum >= 0; wadnum--)
	{
		char fullname[256];
		UINT16 lumpnum;

		snprintf(fullname, sizeof(fullname), "Movies/%s", name);
		lumpnum = W_CheckNumForFullNamePK3(fullname, wadnum, 0);
		if (lumpnum != INT16_MAX)
			return (wadnum << 16) + lumpnum;
	}

	return LUMPERROR;
}

static void CacheMovieLump(movie_t *movie, const char *name)
{
	lumpnum_t lumpnum;

	lumpnum = FindMovieLumpNum(name);
	if (lumpnum == LUMPERROR)
		I_Error("libav: cannot find movie lump");

	lumpinfo_t *lumpinfo = &wadfiles[WADFILENUM(lumpnum)]->lumpinfo[LUMPNUM(lumpnum)];

	movie->lumpnum = lumpnum;
	movie->lumpsize = W_LumpLength(lumpnum);

	// Only cache the content if the lump is compressed
	// Otherwise we can simply read from the file directly,
	// without having to store the entire lump in the memory
	if (lumpinfo->compression != CM_NOCOMPRESSION)
	{
		CONS_Alert(CONS_NOTICE, M_GetText("Caching a compressed movie lump (%s) is not recommended.\n"), lumpinfo->longname);

		movie->lumpdata = malloc(movie->lumpsize);
		if (!movie->lumpdata)
			I_Error("libav: cannot allocate lump data");

		W_ReadLump(lumpnum, movie->lumpdata);
	}
}

static int ReadStream(void *owner, uint8_t *buffer, int buffersize)
{
	movie_t *movie = owner;

	size_t bs = buffersize;
	buffersize = min(bs, movie->lumpsize - movie->lumpposition);

	if (movie->lumpdata)
		memcpy(buffer, &movie->lumpdata[movie->lumpposition], buffersize);
	else
		W_ReadLumpHeader(movie->lumpnum, buffer, buffersize, movie->lumpposition);

	movie->lumpposition += buffersize;

	return buffersize;
}

static INT64 SeekStream(void *owner, int64_t offset, int whence)
{
	movie_t *movie = owner;

	if (whence == SEEK_CUR)
		offset += movie->lumpposition;
	else if (whence == SEEK_END)
		offset += movie->lumpsize;
	else if (whence == AVSEEK_SIZE)
		return movie->lumpsize;

	movie->lumpposition = offset;

	return 0;
}

static void InitialiseDemuxing(movie_t *movie)
{
	movie->formatcontext = avformat_alloc_context();
	if (!movie->formatcontext)
		I_Error("libav: cannot allocate format context");

	UINT8 *streambuffer = av_malloc(IO_BUFFER_SIZE);
	if (!streambuffer)
		I_Error("libav: cannot allocate stream buffer");
	movie->lumpposition = 0;

	movie->formatcontext->pb = avio_alloc_context(streambuffer, IO_BUFFER_SIZE, 0, movie, ReadStream, NULL, SeekStream);
	if (!movie->formatcontext->pb)
		I_Error("libav: cannot allocate I/O context");

	if (avformat_open_input(&movie->formatcontext, NULL, NULL, NULL) != 0)
		I_Error("libav: cannot open format context");

	if (avformat_find_stream_info(movie->formatcontext, NULL) < 0)
		I_Error("libav: cannot find stream information");

	movie->videostream.index = av_find_best_stream(movie->formatcontext, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
	if (movie->videostream.index < 0)
		I_Error("libav: cannot find video stream");
	movie->videostream.stream = movie->formatcontext->streams[movie->videostream.index];

	movie->audiostream.index = av_find_best_stream(movie->formatcontext, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
	if (movie->audiostream.index >= 0)
		movie->audiostream.stream = movie->formatcontext->streams[movie->audiostream.index];

	movie->subtitlestream.index = av_find_best_stream(movie->formatcontext, AVMEDIA_TYPE_SUBTITLE, -1, -1, NULL, 0);
	if (movie->subtitlestream.index >= 0)
		movie->subtitlestream.stream = movie->formatcontext->streams[movie->subtitlestream.index];
}

static void UninitialiseDemuxing(movie_t *movie)
{
	av_freep(&movie->formatcontext->pb->buffer);
	avio_context_free(&movie->formatcontext->pb);
	free(movie->lumpdata);

	avformat_close_input(&movie->formatcontext);
}

//
// MAIN THREAD
//

static boolean ReadPacket(movie_t *movie)
{
	moviedecodeworker_t *worker = &movie->decodeworker;
	AVPacket **packetslot = PeekBuffer(&worker->packetpool);
	AVPacket *packet = *packetslot;

	int error = av_read_frame(movie->formatcontext, packet);

	if (error == AVERROR_EOF)
		return false;
	else if (error < 0)
		I_Error("libav: cannot read packet");
	else if (packet->stream_index == movie->videostream.index
		|| packet->stream_index == movie->audiostream.index
		|| packet->stream_index == movie->subtitlestream.index)
	{
		DequeueBufferIntoBuffer(&worker->packetqueue, &worker->packetpool);
		I_wake_one_cond(&worker->cond);
	}
	else
		av_packet_unref(packet);

	return true;
}

static void PollVideoFrameQueue(movie_t *movie)
{
	moviedecodeworker_t *worker = &movie->decodeworker;

	if (worker->videostream.framequeue.size != 0)
	{
		DequeueWholeBufferIntoBuffer(&movie->videostream.buffer, &worker->videostream.framequeue);
		I_wake_one_cond(&worker->cond);
	}
}

static void PollAudioFrameQueue(movie_t *movie)
{
	moviedecodeworker_t *worker = &movie->decodeworker;
	moviebuffer_t *buffer = &movie->audiostream.buffer;

	if (worker->audiostream.framequeue.size != 0)
	{
		while (worker->audiostream.framequeue.size > 0)
		{
			movieaudioframe_t *frame = DequeueBufferIntoBuffer(buffer, &worker->audiostream.framequeue);

			if (buffer->size > 1)
			{
				movieaudioframe_t *prevframe = GetBufferSlot(buffer, buffer->size - 2);
				frame->firstsampleposition = prevframe->firstsampleposition + prevframe->numsamples;
			}
			else
			{
				frame->firstsampleposition = PTSToSamples(movie, frame->pts);
			}
		}

		I_wake_one_cond(&worker->cond);
	}
}

static void PollSubtitleFrameQueue(movie_t *movie)
{
	moviedecodeworker_t *worker = &movie->decodeworker;
	moviebuffer_t *buffer = &movie->subtitlestream.buffer;

	if (worker->subtitlestream.framequeue.size != 0)
	{
		DequeueWholeBufferIntoBuffer(buffer, &worker->subtitlestream.framequeue);
		I_wake_one_cond(&worker->cond);
	}
}

static void Seek(movie_t *movie)
{
	movie->seeking = true;

	ClearAllFrames(movie);

	if (avformat_seek_file(
		movie->formatcontext,
		movie->videostream.index,
		MSToVideoPTS(movie, max(movie->position - 5000, 0)),
		MSToVideoPTS(movie, movie->position),
		MSToVideoPTS(movie, movie->position),
		0
	) < 0)
		I_Error("libav: cannot seek");

	FlushDecodeWorker(&movie->decodeworker);
}

static void UpdateSeeking(movie_t *movie)
{
	moviebuffer_t *buffer = &movie->videostream.buffer;

	if (movie->seeking && buffer->size > 0)
	{
		movievideoframe_t *lastframe = GetBufferSlot(buffer, buffer->size - 1);
		INT64 target = movie->position + 250;
		INT64 targetdist = target - VideoPTSToMS(movie, GetVideoFrameEndPTS(lastframe));

		if (targetdist <= 0 || targetdist > MAX_SEEK_DISTANCE)
			movie->seeking = false;
	}

	boolean inbuffer = IsPTSInVideoBuffer(movie, MSToVideoPTS(movie, movie->position));
	if (!(inbuffer || movie->seeking || movie->decodeworker.flushing || buffer->size == 0))
		Seek(movie);

	if (movie->audioposition != -1)
	{
		INT64 desync = llabs(SamplesToMS(movie->audioposition) - movie->position);
		if (desync > MAX_AUDIO_DESYNC)
			movie->audioposition = -1;
	}
}

//
// API
//

movie_t *MovieDecode_Play(const char *name, boolean usepatches, boolean usedithering)
{
	movie_t *movie;

	movie = calloc(1, sizeof(*movie));
	if (!movie)
		I_Error("libav: cannot allocate movie object");

	movie->lastvideoframeusedid = 0;
	movie->position = 0;
	movie->audioposition = 0;
	movie->usepatches = usepatches;
	movie->usedithering = usedithering;

	CacheMovieLump(movie, name);
	InitialiseDemuxing(movie);
	InitialiseVideoBuffer(movie);
	InitialiseAudioBuffer(movie);
	InitialiseSubtitleBuffer(movie);
	InitialiseDecodeWorker(movie);

	if (!I_spawn_thread("decode-movie", (I_thread_fn)DecoderThread, &movie->decodeworker))
		I_Error("libav: cannot spawn decode worker thread");

	return movie;
}

void MovieDecode_Stop(movie_t **movieptr)
{
	movie_t *movie = *movieptr;

	if (!movie)
		return;

	StopDecoderThread(&movie->decodeworker);

	if (S_MusicType() == MU_MOVIE)
		S_StopMusic();

	UninitialiseDecodeWorker(movie);
	UninitialiseBuffer(&movie->videostream.buffer);
	UninitialiseBuffer(&movie->audiostream.buffer);
	UninitialiseBuffer(&movie->subtitlestream.buffer);
	UninitialiseDemuxing(movie);

	free(movie);
	*movieptr = NULL;
}

void MovieDecode_SetPosition(movie_t *movie, INT64 ms)
{
	movie->position = ms;

	if (movie->audioposition == -1)
		movie->audioposition = MSToSamples(movie->position);
}

void MovieDecode_Seek(movie_t *movie, INT64 ms)
{
	movie->position = ms;

	if (movie->audioposition == -1)
		movie->audioposition = MSToSamples(movie->position);
}

void MovieDecode_Update(movie_t *movie)
{
	moviedecodeworker_t *worker = &movie->decodeworker;

	I_lock_mutex(&worker->mutex);
	{
		while (worker->packetpool.size > 0 && ReadPacket(movie))
			;

		if (!worker->flushing)
		{
			PollVideoFrameQueue(movie);
			PollAudioFrameQueue(movie);
			PollSubtitleFrameQueue(movie);
		}

		UpdateSeeking(movie);

		if (movie->videostream.buffer.size > 0)
		{
			ClearOldVideoFrames(movie);
			ClearOldAudioFrames(movie);
			ClearOldSubtitleFrames(movie);
		}
	}
	I_unlock_mutex(worker->mutex);
}

void MovieDecode_SetImageFormat(movie_t *movie, boolean usepatches)
{
	moviedecodeworker_t *worker = &movie->decodeworker;

	if (usepatches == movie->usepatches)
		return;

	StopDecoderThread(worker);
	UninitialiseImages(movie);
	ClearAllFrames(movie);

	movie->usepatches = usepatches;
	worker->usepatches = usepatches;

	InitialiseImages(worker);
	if (!I_spawn_thread("decode-movie", (I_thread_fn)DecoderThread, worker))
		I_Error("libav: cannot spawn decode worker thread");
}

INT64 MovieDecode_GetDuration(movie_t *movie)
{
	return PTSToMS(movie->formatcontext->duration);
}

void MovieDecode_GetDimensions(movie_t *movie, INT32 *width, INT32 *height)
{
	AVCodecContext *context = movie->decodeworker.videostream.codeccontext;
	*width = context->width;
	*height = context->height;
}

UINT8 *MovieDecode_GetImage(movie_t *movie)
{
	INT32 bufferindex = FindVideoBufferIndexForPosition(movie, MSToVideoPTS(movie, movie->position));
	movievideoframe_t *frame = GetBufferSlot(&movie->videostream.buffer, bufferindex);

	if (frame && movie->lastvideoframeusedid != frame->id)
	{
		movie->lastvideoframeusedid = frame->id;
		return movie->usepatches ? frame->image.patch : frame->image.rgba.data[0];
	}
	else
	{
		return NULL;
	}
}

INT32 MovieDecode_GetPatchBytes(movie_t *movie)
{
	AVCodecContext *context = movie->decodeworker.videostream.codeccontext;
	return context->width * (4 + GetBytesPerPatchColumn(&movie->decodeworker));
}

void MovieDecode_CopyAudioSamples(movie_t *movie, void *mem, size_t size)
{
	moviestream_t *stream = &movie->audiostream;

	if (!stream->stream)
		return;

	moviebuffer_t *buffer = &stream->buffer;
	AVCodecContext *codeccontext = movie->decodeworker.audiostream.codeccontext;
	UINT8 *membytes = mem;

	if (movie->audioposition == -1)
		return;

	// Here, if using packed audio, the sample size includes both channels
	INT32 samplesize = av_get_bytes_per_sample(AV_SAMPLE_FMT_S16);
	if (!av_sample_fmt_is_planar(AV_SAMPLE_FMT_S16))
		samplesize *= 
#if LIBAVUTIL_VERSION_MAJOR < 59 // FF_API_OLD_CHANNEL_LAYOUT
		codeccontext->channels;
#else
		codeccontext->ch_layout.nb_channels;
#endif
	INT64 numsamples = size / samplesize;

	INT32 startbufferindex = FindAudioBufferIndexForPosition(movie, movie->audioposition);
	INT32 endbufferindex = FindAudioBufferIndexForPosition(movie, movie->audioposition + numsamples);
	size_t mempos = 0;

	if (startbufferindex != -1 && endbufferindex != -1)
	{
		INT32 i;
		for (i = startbufferindex; i <= endbufferindex; i++)
		{
			movieaudioframe_t *frame = GetBufferSlot(buffer, i);
			INT32 startsample = max(movie->audioposition - frame->firstsampleposition, 0);
			INT32 sizeforframe = min(size, (frame->numsamples - startsample) * samplesize);
			void *ptr = &frame->samples[0][startsample * samplesize];

			memcpy(&membytes[mempos], ptr, sizeforframe);
			mempos += sizeforframe;
			size -= sizeforframe;
		}
	}

	movie->audioposition += numsamples;
}

const char *MovieDecode_GetSubtitleText(movie_t *movie)
{
	moviestream_t *stream = &movie->subtitlestream;

	if (!stream->stream)
		return NULL;

	INT64 pts = MSToSubtitlePTS(movie, movie->position);

	for (INT32 i = 0; i < stream->buffer.size; i++)
	{
		moviesubtitleframe_t *frame = GetBufferSlot(&stream->buffer, i);
		if (frame->pts <= pts && pts < GetSubtitleFrameEndPTS(frame))
			return frame->text;
	}

	return NULL;
}

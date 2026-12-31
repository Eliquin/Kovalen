/*
 * avtest.c - FFmpeg's libraries and dav1d, built unchanged with Kovalen's
 * musl (user/musl/ffmpeg.mk, docs/MUSL.md section 8.5), decoding real
 * files: what a media player will do, without the window and the sound.
 *
 *   avtest FILE                    every stream's frames, decoded, each as
 *                                  one line with an MD5 of its contents
 *                                  (like ffmpeg -f framemd5): video
 *                                  converted to yuv420p by libswscale,
 *                                  sound to interleaved s16 by
 *                                  libswresample, subtitles as their times
 *                                  and text or pixels
 *   avtest --verify DIR            for every name in DIR/list.txt, the
 *                                  above for DIR/NAME compared with
 *                                  DIR/NAME.ref, made on the build machine
 *                                  by the same FFmpeg and dav1d built for
 *                                  it (tests/make-video-clips.sh): decoding
 *                                  is bit-exact, so every line must match
 *   avtest --hostile DIR           runs itself on every file in DIR
 *                                  (truncated and damaged clips), each in
 *                                  its own process: each must end by
 *                                  itself, with exit 0 or 1 - never a
 *                                  crash, never a hang
 *   avtest --bench FILE [SECONDS]  decodes the video as fast as it can
 *                                  with all processors (default 10 s; 0 =
 *                                  once through), then again converting
 *                                  each picture to BGRA as a player
 *                                  would; prints pictures per second and
 *                                  the real-time factor
 *   avtest --cpuflags FLAGS ...    first, any mode: FFmpeg's processor
 *                                  features as av_parse_cpu_caps reads
 *                                  them ("0" = plain C, "sse2", "-avx2")
 *
 * Decoders run with FFmpeg's automatic thread count (av_cpu_count(): the
 * processors sched_getaffinity reports) and frame and slice threads, as a
 * player should; dav1d through libavcodec the same way. Exit 0 when the
 * file was read (a damaged packet is counted, not fatal), 1 when it can't
 * be opened or a check failed, 2 for a wrong command line. A file in a
 * format Kovalen's FFmpeg leaves out on purpose (K1164: RealMedia, Indeo,
 * Cinepak ...; user/include/av_removed.h) is named with the rule that
 * decided - "avtest: FILE: RealMedia video is not supported: its
 * decoders were removed for security" - on its stream's line and, when
 * nothing else in the file decodes, on stderr with exit 1.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/cpu.h>
#include <libavutil/imgutils.h>
#include <libavutil/md5.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>

#include "av_removed.h"          /* the formats left out on purpose (K1164) */

extern char **environ;

/* dav1d chooses its SIMD itself; av_force_cpu_flags doesn't reach it.
 * dav1d_set_cpu_flags_mask is what dav1d's own tool uses for that
 * (exported by libdav1d, declared only in its source's src/cpu.h), with
 * its x86 flags (src/x86/cpu.h): SSE2, SSSE3, SSE4.1, AVX2, AVX-512
 * (Ice Lake's set), and "gathers are slow", a hint always kept. */
void dav1d_set_cpu_flags_mask(unsigned mask);

static unsigned dav1d_mask(unsigned av_flags)
{
	unsigned mask = 1u << 5;
	mask |= av_flags & AV_CPU_FLAG_SSE2 ? 1u << 0 : 0;
	mask |= av_flags & AV_CPU_FLAG_SSSE3 ? 1u << 1 : 0;
	mask |= av_flags & AV_CPU_FLAG_SSE4 ? 1u << 2 : 0;
	mask |= av_flags & AV_CPU_FLAG_AVX2 ? 1u << 3 : 0;
	mask |= av_flags & AV_CPU_FLAG_AVX512ICL ? 1u << 4 : 0;
	return mask;
}

/* The fixed formats every frame is hashed in. */
#define HASH_PIX_FMT  AV_PIX_FMT_YUV420P
#define HASH_SMP_FMT  AV_SAMPLE_FMT_S16
#define MAX_STREAMS   64

struct stream {
	AVCodecContext *dec;
	struct SwsContext *sws;
	struct SwrContext *swr;
	enum AVSampleFormat swr_fmt;     /* what swr was made for */
	int swr_rate;
	AVChannelLayout swr_layout;
	uint8_t *audio;                  /* swr's output */
	int audio_size;
	long frames;
	long errors;
	FILE *lines;                     /* its listing, until the end */
	char *text;
	size_t text_len;
};

static struct AVMD5 *md5;

static double now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void md5_hex(char out[33])
{
	uint8_t sum[16];
	av_md5_final(md5, sum);
	for (int i = 0; i < 16; i++)
		snprintf(out + 2 * i, 3, "%02x", sum[i]);
}

static const char *media_name(enum AVMediaType type)
{
	const char *name = av_get_media_type_string(type);
	return name != NULL ? name : "other";
}

/* ---- hashing decoded frames ---------------------------------------------- */

/* A picture: converted to yuv420p at its own size (a plain copy when it
 * already is), then the visible rows of the three planes hashed. The
 * conversion is libswscale's bit-exact mode, so every processor gives
 * the same bytes. */
static int hash_video(FILE *out, int index, struct stream *s, AVFrame *frame, AVFrame *tmp)
{
	if (s->sws == NULL) {
		s->sws = sws_alloc_context();
		if (s->sws == NULL)
			return AVERROR(ENOMEM);
		s->sws->flags = SWS_BILINEAR | SWS_BITEXACT | SWS_ACCURATE_RND;
		s->sws->threads = 1;
	}
	av_frame_unref(tmp);
	tmp->format = HASH_PIX_FMT;
	tmp->width = frame->width;
	tmp->height = frame->height;
	int err = sws_scale_frame(s->sws, tmp, frame);
	if (err < 0)
		return err;
	av_md5_init(md5);
	for (int plane = 0; plane < 3; plane++) {
		int w = plane == 0 ? tmp->width : (tmp->width + 1) / 2;
		int h = plane == 0 ? tmp->height : (tmp->height + 1) / 2;
		for (int y = 0; y < h; y++)
			av_md5_update(md5, tmp->data[plane] + (ptrdiff_t)y * tmp->linesize[plane],
			              (size_t)w);
	}
	char hex[33];
	md5_hex(hex);
	fprintf(out, "%d, %lld, %dx%d %s, %s\n", index, (long long)frame->pts, frame->width,
	        frame->height, av_get_pix_fmt_name((enum AVPixelFormat)frame->format), hex);
	return 0;
}

/* Sound: converted to interleaved s16 with the same channels and rate. */
static int hash_audio(FILE *out, int index, struct stream *s, AVFrame *frame)
{
	if (s->swr == NULL || s->swr_fmt != frame->format || s->swr_rate != frame->sample_rate ||
	    av_channel_layout_compare(&s->swr_layout, &frame->ch_layout) != 0) {
		swr_free(&s->swr);
		av_channel_layout_uninit(&s->swr_layout);
		int err = swr_alloc_set_opts2(&s->swr, &frame->ch_layout, HASH_SMP_FMT,
		                              frame->sample_rate, &frame->ch_layout,
		                              (enum AVSampleFormat)frame->format,
		                              frame->sample_rate, 0, NULL);
		if (err >= 0)
			err = swr_init(s->swr);
		if (err < 0)
			return err;
		s->swr_fmt = (enum AVSampleFormat)frame->format;
		s->swr_rate = frame->sample_rate;
		av_channel_layout_copy(&s->swr_layout, &frame->ch_layout);
	}
	int channels = frame->ch_layout.nb_channels;
	int room = swr_get_out_samples(s->swr, frame->nb_samples);
	if (room < 0)
		return room;
	int need = room * channels * 2;
	if (need > s->audio_size) {
		av_freep(&s->audio);
		s->audio = av_malloc((size_t)need);
		if (s->audio == NULL)
			return AVERROR(ENOMEM);
		s->audio_size = need;
	}
	uint8_t *planes[1] = { s->audio };
	int got = swr_convert(s->swr, planes, room, (const uint8_t **)frame->extended_data,
	                      frame->nb_samples);
	if (got < 0)
		return got;
	av_md5_init(md5);
	av_md5_update(md5, s->audio, (size_t)got * (size_t)channels * 2);
	char hex[33];
	md5_hex(hex);
	/* And the sum of the samples' sizes: a float decoder's SIMD code
	 * rounds otherwise than its C code, so its samples may differ by one
	 * here and there between processors (see compare_line). */
	long long sum = 0;
	const int16_t *sample = (const int16_t *)s->audio;
	for (long i = 0; i < (long)got * channels; i++)
		sum += sample[i] < 0 ? -sample[i] : sample[i];
	fprintf(out, "%d, %lld, %d x %d at %d, %s, sum %lld\n", index, (long long)frame->pts, got,
	        channels, frame->sample_rate, hex, sum);
	return 0;
}

/* A subtitle: its times, and every part's text, or its picture's pixels
 * and palette. */
static void hash_subtitle(FILE *out, int index, const AVSubtitle *sub)
{
	av_md5_init(md5);
	uint32_t times[2] = { sub->start_display_time, sub->end_display_time };
	av_md5_update(md5, (const uint8_t *)times, sizeof times);
	for (unsigned i = 0; i < sub->num_rects; i++) {
		const AVSubtitleRect *r = sub->rects[i];
		int shape[5] = { r->type, r->x, r->y, r->w, r->h };
		av_md5_update(md5, (const uint8_t *)shape, sizeof shape);
		if (r->text != NULL)
			av_md5_update(md5, (const uint8_t *)r->text, strlen(r->text));
		if (r->ass != NULL)
			av_md5_update(md5, (const uint8_t *)r->ass, strlen(r->ass));
		if (r->type == SUBTITLE_BITMAP && r->data[0] != NULL) {
			for (int y = 0; y < r->h; y++)
				av_md5_update(md5, r->data[0] + (ptrdiff_t)y * r->linesize[0],
				              (size_t)r->w);
			if (r->data[1] != NULL)
				av_md5_update(md5, r->data[1], (size_t)r->nb_colors * 4);
		}
	}
	char hex[33];
	md5_hex(hex);
	fprintf(out, "%d, %lld, %u rects, %s\n", index, (long long)sub->pts, sub->num_rects, hex);
}

/* Every frame the decoder has ready. */
static int drain(FILE *out, int index, struct stream *s, AVFrame *frame, AVFrame *tmp)
{
	for (;;) {
		int err = avcodec_receive_frame(s->dec, frame);
		if (err == AVERROR(EAGAIN) || err == AVERROR_EOF)
			return 0;
		if (err < 0) {
			s->errors++;
			return 0;
		}
		s->frames++;
		if (s->dec->codec_type == AVMEDIA_TYPE_VIDEO)
			err = hash_video(out, index, s, frame, tmp);
		else
			err = hash_audio(out, index, s, frame);
		av_frame_unref(frame);
		if (err < 0) {
			fprintf(out, "%d, conversion failed: %s\n", index, av_err2str(err));
			s->errors++;
		}
	}
}

static int open_decoder(AVStream *st, struct stream *s, int threads, int bitexact)
{
	const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
	if (codec == NULL)
		return AVERROR_DECODER_NOT_FOUND;
	s->dec = avcodec_alloc_context3(codec);
	if (s->dec == NULL)
		return AVERROR(ENOMEM);
	int err = avcodec_parameters_to_context(s->dec, st->codecpar);
	if (err < 0)
		return err;
	s->dec->pkt_timebase = st->time_base;
	s->dec->thread_count = threads;          /* 0: one per processor */
	s->dec->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
	if (bitexact)
		s->dec->flags |= AV_CODEC_FLAG_BITEXACT;
	return avcodec_open2(s->dec, codec, NULL);
}

/* A decoder whose samples are floating point: its SIMD code and its C
 * code needn't agree to the last bit (FFmpeg's own tests compare these
 * with a tolerance too). */
static int is_float(const AVCodecContext *dec)
{
	if (dec->codec_type != AVMEDIA_TYPE_AUDIO)
		return 0;
	enum AVSampleFormat f = av_get_packed_sample_fmt(dec->sample_fmt);
	return f == AV_SAMPLE_FMT_FLT || f == AV_SAMPLE_FMT_DBL;
}

static void close_streams(struct stream *streams, unsigned count)
{
	for (unsigned i = 0; i < count; i++) {
		avcodec_free_context(&streams[i].dec);
		sws_free_context(&streams[i].sws);
		swr_free(&streams[i].swr);
		av_channel_layout_uninit(&streams[i].swr_layout);
		av_freep(&streams[i].audio);
	}
}

/* The hash listing of one file, written to `out`. 0, or 1 when the file
 * could not be opened or has nothing to decode. */
static int hash_file(const char *path, FILE *out)
{
	AVFormatContext *fmt = NULL;
	int err = avformat_open_input(&fmt, path, NULL, NULL);
	if (err < 0) {
		/* A container that was removed (RealMedia, raw H.261) is named,
		 * not reported as bad data (K1164). */
		const char *removed = err == AVERROR_INVALIDDATA ? av_removed_file(path) : NULL;
		fprintf(stderr, "avtest: %s: %s\n", path, removed ? removed : av_err2str(err));
		return 1;
	}
	err = avformat_find_stream_info(fmt, NULL);
	if (err < 0) {
		fprintf(stderr, "avtest: %s: %s\n", path, av_err2str(err));
		avformat_close_input(&fmt);
		return 1;
	}
	const char *refused = NULL;      /* a stream's removed format, for the summary */
	unsigned count = fmt->nb_streams < MAX_STREAMS ? fmt->nb_streams : MAX_STREAMS;
	struct stream *streams = calloc(count ? count : 1, sizeof *streams);
	AVPacket *pkt = av_packet_alloc();
	AVFrame *frame = av_frame_alloc();
	AVFrame *tmp = av_frame_alloc();
	if (streams == NULL || pkt == NULL || frame == NULL || tmp == NULL) {
		fprintf(stderr, "avtest: out of memory\n");
		exit(1);
	}
	fprintf(out, "#format %s, %u streams\n", fmt->iformat->name, fmt->nb_streams);
	unsigned usable = 0;
	for (unsigned i = 0; i < count; i++) {
		AVStream *st = fmt->streams[i];
		enum AVMediaType type = st->codecpar->codec_type;
		if (type != AVMEDIA_TYPE_VIDEO && type != AVMEDIA_TYPE_AUDIO &&
		    type != AVMEDIA_TYPE_SUBTITLE)
			continue;
		err = open_decoder(st, &streams[i], 0, 1);
		const char *removed = err == AVERROR_DECODER_NOT_FOUND
		                      ? av_removed_codec(st->codecpar->codec_id) : NULL;
		if (removed != NULL) {
			fprintf(out, "#stream %u %s %s: %s\n", i, media_name(type),
			        avcodec_get_name(st->codecpar->codec_id), removed);
			refused = removed;
			avcodec_free_context(&streams[i].dec);
			continue;
		}
		if (err < 0) {
			fprintf(out, "#stream %u %s %s: no decoder (%s)\n", i, media_name(type),
			        avcodec_get_name(st->codecpar->codec_id), av_err2str(err));
			avcodec_free_context(&streams[i].dec);
			continue;
		}
		/* Each stream's lines are kept apart and written stream by
		 * stream at the end: how the streams' frames interleave
		 * depends on how many threads the decoders have. */
		streams[i].lines = open_memstream(&streams[i].text, &streams[i].text_len);
		if (streams[i].lines == NULL) {
			fprintf(stderr, "avtest: out of memory\n");
			exit(1);
		}
		usable++;
		fprintf(out, "#stream %u %s %s%s, time base %d/%d\n", i, media_name(type),
		        streams[i].dec->codec->name, is_float(streams[i].dec) ? " (float)" : "",
		        st->time_base.num, st->time_base.den);
	}
	long bad_packets = 0;
	while ((err = av_read_frame(fmt, pkt)) >= 0 || err == AVERROR(EAGAIN)) {
		if (err < 0)
			continue;
		unsigned i = (unsigned)pkt->stream_index;
		struct stream *s = i < count ? &streams[i] : NULL;
		if (s == NULL || s->dec == NULL) {
			av_packet_unref(pkt);
			continue;
		}
		if (s->dec->codec_type == AVMEDIA_TYPE_SUBTITLE) {
			AVSubtitle sub;
			int got = 0;
			if (avcodec_decode_subtitle2(s->dec, &sub, &got, pkt) < 0) {
				s->errors++;
			} else if (got) {
				s->frames++;
				hash_subtitle(s->lines, (int)i, &sub);
				avsubtitle_free(&sub);
			}
		} else {
			err = avcodec_send_packet(s->dec, pkt);
			if (err < 0 && err != AVERROR(EAGAIN))
				s->errors++;
			drain(s->lines, (int)i, s, frame, tmp);
		}
		av_packet_unref(pkt);
	}
	if (err != AVERROR_EOF) {
		bad_packets++;
		fprintf(out, "#read ended: %s\n", av_err2str(err));
	}
	/* The frames the decoders still hold. */
	for (unsigned i = 0; i < count; i++) {
		struct stream *s = &streams[i];
		if (s->dec == NULL || s->dec->codec_type == AVMEDIA_TYPE_SUBTITLE)
			continue;
		avcodec_send_packet(s->dec, NULL);
		drain(s->lines, (int)i, s, frame, tmp);
	}
	for (unsigned i = 0; i < count; i++) {
		if (streams[i].lines == NULL)
			continue;
		fclose(streams[i].lines);
		fwrite(streams[i].text, 1, streams[i].text_len, out);
		free(streams[i].text);
		fprintf(out, "#stream %u: %ld frames, %ld errors\n", i, streams[i].frames,
		        streams[i].errors);
	}
	close_streams(streams, count);
	free(streams);
	av_packet_free(&pkt);
	av_frame_free(&frame);
	av_frame_free(&tmp);
	avformat_close_input(&fmt);
	(void)bad_packets;
	if (usable == 0 && refused != NULL)
		fprintf(stderr, "avtest: %s: %s\n", path, refused);
	return usable > 0 ? 0 : 1;
}

/* ---- --verify -------------------------------------------------------------- */

static char *read_file(const char *path, size_t *size)
{
	FILE *f = fopen(path, "rb");
	if (f == NULL)
		return NULL;
	size_t cap = 1 << 16, len = 0;
	char *data = malloc(cap + 1);
	size_t got;
	while (data != NULL && (got = fread(data + len, 1, cap - len, f)) > 0) {
		len += got;
		if (len == cap) {
			char *bigger = realloc(data, cap * 2 + 1);
			if (bigger == NULL) {
				free(data);
				data = NULL;
				break;
			}
			data = bigger;
			cap *= 2;
		}
	}
	fclose(f);
	if (data != NULL) {
		data[len] = '\0';
		*size = len;
	}
	return data;
}

/* Two lines of a listing the same, or - for a stream of a float decoder
 * (`floats`, a bit per stream) - the same but for the MD5, with the sums
 * of the samples' sizes within one per sample: rounding, not another
 * sound. 0: the same; 1: within rounding; -1: different. */
static int compare_line(const char *got, size_t g_len, const char *want, size_t w_len,
                        uint64_t floats)
{
	if (g_len == w_len && memcmp(got, want, g_len) == 0)
		return 0;
	char g[256], w[256];
	if (g_len >= sizeof g || w_len >= sizeof w)
		return -1;
	memcpy(g, got, g_len);
	g[g_len] = '\0';
	memcpy(w, want, w_len);
	w[w_len] = '\0';
	int gi, wi, gn, wn, gc, wc, gr, wr;
	long long gp, wp, gs, ws;
	char gm[33], wm[33];
	if (sscanf(g, "%d, %lld, %d x %d at %d, %32[0-9a-f], sum %lld", &gi, &gp, &gn, &gc, &gr,
	           gm, &gs) != 7 ||
	    sscanf(w, "%d, %lld, %d x %d at %d, %32[0-9a-f], sum %lld", &wi, &wp, &wn, &wc, &wr,
	           wm, &ws) != 7)
		return -1;
	if (gi != wi || gi < 0 || gi >= 64 || !(floats >> gi & 1) || gp != wp || gn != wn ||
	    gc != wc || gr != wr)
		return -1;
	long long diff = gs > ws ? gs - ws : ws - gs;
	return diff <= (long long)gn * gc ? 1 : -1;
}

/* Compare a listing with its reference: 0 when they match (*close
 * counts the float lines that matched only within rounding); else the
 * first line that differs is printed and 1 returned. */
static int compare(const char *name, const char *got, const char *want, int *close)
{
	uint64_t floats = 0;
	int line = 1;
	*close = 0;
	for (;;) {
		const char *g_end = strchr(got, '\n'), *w_end = strchr(want, '\n');
		size_t g_len = g_end ? (size_t)(g_end - got) : strlen(got);
		size_t w_len = w_end ? (size_t)(w_end - want) : strlen(want);
		unsigned index;
		if (sscanf(want, "#stream %u ", &index) == 1 && index < 64 &&
		    memmem(want, w_len, " (float)", 8) != NULL)
			floats |= 1ull << index;
		int r = compare_line(got, g_len, want, w_len, floats);
		if (r < 0) {
			printf("FAIL %s, line %d:\n  got  %.*s\n  want %.*s\n", name, line, (int)g_len,
			       got, (int)w_len, want);
			return 1;
		}
		*close += r;
		if (g_end == NULL || w_end == NULL) {
			if ((g_end == NULL) == (w_end == NULL))
				return 0;
			printf("FAIL %s: the listing is %s than the reference\n", name,
			       g_end == NULL ? "shorter" : "longer");
			return 1;
		}
		got = g_end + 1;
		want = w_end + 1;
		line++;
	}
}

/* Decode DIR/NAME and compare its listing with DIR/NAME + suffix. 0 when
 * they match; the lines, those within rounding and the time taken in
 * *lines, *close and *seconds. */
static int check_clip(const char *dir, const char *name, const char *suffix, int *lines,
                      int *close, double *seconds)
{
	char path[1024];
	char *got = NULL;
	size_t got_size = 0;
	FILE *out = open_memstream(&got, &got_size);
	if (out == NULL) {
		printf("avtest: open_memstream: %s\n", strerror(errno));
		return 1;
	}
	snprintf(path, sizeof path, "%s/%s", dir, name);
	double t0 = now_s();
	int code = hash_file(path, out);
	fclose(out);
	*seconds = now_s() - t0;
	snprintf(path, sizeof path, "%s/%s%s", dir, name, suffix);
	size_t want_size;
	char *want = read_file(path, &want_size);
	int failed = 1;
	*lines = 0;
	if (code != 0 || want == NULL) {
		printf("FAIL %s: %s\n", name, code != 0 ? "not decoded" : "no reference file");
	} else if (compare(name, got, want, close) == 0) {
		failed = 0;
		for (const char *c = got; *c; c++)
			*lines += *c == '\n';
	}
	free(got);
	free(want);
	return failed;
}

#define MAX_CLIPS 256

/* Every clip of DIR/list.txt against its reference made with all of the
 * build machine's processor features (NAME.ref): video, subtitles and the
 * integer sound decoders to the bit, float sound decoders within
 * rounding. Then the clips with float sound again, with FFmpeg's plain C
 * code only, against the reference made with plain C (NAME.cref): mostly
 * to the bit, but musl's libm and glibc's may differ in a last bit of the
 * tables a decoder computes (WMA's), so within rounding too. */
static int verify(const char *dir)
{
	char path[1024];
	snprintf(path, sizeof path, "%s/list.txt", dir);
	size_t size;
	char *list = read_file(path, &size);
	if (list == NULL) {
		printf("avtest: no %s\n", path);
		return 1;
	}
	const char *names[MAX_CLIPS];
	int count = 0;
	for (char *name = strtok(list, "\r\n"); name != NULL && count < MAX_CLIPS;
	     name = strtok(NULL, "\r\n"))
		if (name[0] != '#')
			names[count++] = name;
	int failed = 0, rounded = 0, in_c = 0, in_c_exact = 0;
	for (int pass = 0; pass < 2; pass++) {
		if (pass == 1) {
			av_force_cpu_flags(0);          /* FFmpeg's and dav1d's C code only */
			dav1d_set_cpu_flags_mask(dav1d_mask(0));
		}
		for (int i = 0; i < count; i++) {
			snprintf(path, sizeof path, "%s/%s.cref", dir, names[i]);
			if (pass == 1 && access(path, F_OK) != 0)
				continue;
			int lines = 0, close = 0;
			double seconds = 0;
			int bad = check_clip(dir, names[i], pass == 0 ? ".ref" : ".cref", &lines,
			                     &close, &seconds);
			failed += bad;
			rounded += pass == 0 && !bad && close > 0;
			in_c += pass == 1 && !bad;
			in_c_exact += pass == 1 && !bad && close == 0;
			if (!bad)
				printf("ok   %s%s: %d lines match, %d of them within rounding (%.1f s)\n",
				       names[i], pass == 1 ? " in plain C" : "", lines, close, seconds);
			fflush(stdout);
		}
	}
	free(list);
	if (count == 0 || failed != 0) {
		printf("avtest: %d checks of %d clips FAILED\n", failed, count);
		return 1;
	}
	printf("avtest: %d clips decoded as on the build machine (%d with float sound within "
	       "rounding); %d with float sound again in plain C, %d of them to the bit\n",
	       count, rounded, in_c, in_c_exact);
	printf("avtest: all checks passed\n");
	return 0;
}

/* ---- --hostile ----------------------------------------------------------- */

#define HOSTILE_LIMIT_S 120

static int hostile(const char *self, const char *dir)
{
	DIR *d = opendir(dir);
	if (d == NULL) {
		printf("avtest: %s: %s\n", dir, strerror(errno));
		return 1;
	}
	int runs = 0, bad = 0, errors = 0;
	struct dirent *e;
	while ((e = readdir(d)) != NULL) {
		if (e->d_name[0] == '.')
			continue;
		char path[1024];
		snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
		posix_spawn_file_actions_t fa;
		posix_spawn_file_actions_init(&fa);
		posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
		posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
		char *argv[] = { (char *)self, path, NULL };
		pid_t pid;
		int r = posix_spawn(&pid, self, &fa, NULL, argv, environ);
		posix_spawn_file_actions_destroy(&fa);
		runs++;
		if (r != 0) {
			printf("FAIL %s: posix_spawn: %s\n", e->d_name, strerror(r));
			bad++;
			continue;
		}
		/* Wait, with a limit: a hang is a failure too. */
		double start = now_s();
		int status = 0;
		pid_t w;
		while ((w = waitpid(pid, &status, WNOHANG)) == 0 &&
		       now_s() - start < HOSTILE_LIMIT_S) {
			struct timespec ts = { 0, 20 * 1000 * 1000 };
			nanosleep(&ts, NULL);
		}
		if (w == 0) {
			kill(pid, SIGKILL);
			waitpid(pid, &status, 0);
			printf("FAIL %s: still running after %d s\n", e->d_name, HOSTILE_LIMIT_S);
			bad++;
		} else if (WIFSIGNALED(status)) {
			printf("FAIL %s: crashed, signal %d\n", e->d_name, WTERMSIG(status));
			bad++;
		} else if (WEXITSTATUS(status) > 1) {
			printf("FAIL %s: exit %d\n", e->d_name, WEXITSTATUS(status));
			bad++;
		} else {
			errors += WEXITSTATUS(status) == 1;
			printf("ok   %s: exit %d (%.1f s)\n", e->d_name, WEXITSTATUS(status),
			       now_s() - start);
		}
		fflush(stdout);
	}
	closedir(d);
	if (runs == 0 || bad != 0) {
		printf("avtest: %d of %d damaged files FAILED\n", bad, runs);
		return 1;
	}
	printf("avtest: %d damaged files, each ended by itself (%d refused as unreadable)\n",
	       runs, errors);
	printf("avtest: all checks passed\n");
	return 0;
}

/* --threads N: the decoder threads for --bench (0: one per processor and
 * one more, FFmpeg's choice). Tells a threading problem from others. */
static int bench_threads;

/* ---- --bench ---------------------------------------------------------------- */

/* Decode the video for `seconds` (0: once through the file), going back
 * to the start at the end, converting each picture to BGRA if `convert`.
 * Pictures decoded; the time taken in *elapsed. */
static long bench_run(AVFormatContext *fmt, int index, AVCodecContext *dec, double seconds,
                      int convert, double *elapsed)
{
	AVPacket *pkt = av_packet_alloc();
	AVFrame *frame = av_frame_alloc();
	AVFrame *bgra = av_frame_alloc();
	SwsContext *sws = sws_alloc_context();
	if (pkt == NULL || frame == NULL || bgra == NULL || sws == NULL) {
		fprintf(stderr, "avtest: out of memory\n");
		exit(1);
	}
	sws->flags = SWS_BILINEAR;
	sws->threads = 0;
	long frames = 0;
	int draining = 0;
	double start = now_s();
	avformat_seek_file(fmt, index, INT64_MIN, 0, 0, 0);
	avcodec_flush_buffers(dec);
	for (;;) {
		if (!draining) {
			int err = av_read_frame(fmt, pkt);
			if (err == AVERROR(EAGAIN))
				continue;
			if (err < 0) {
				avcodec_send_packet(dec, NULL);      /* the end: drain */
				draining = 1;
			} else {
				if (pkt->stream_index == index)
					avcodec_send_packet(dec, pkt);
				av_packet_unref(pkt);
			}
		}
		int err;
		while ((err = avcodec_receive_frame(dec, frame)) >= 0) {
			frames++;
			if (convert) {
				av_frame_unref(bgra);
				bgra->format = AV_PIX_FMT_BGRA;
				bgra->width = frame->width;
				bgra->height = frame->height;
				sws_scale_frame(sws, bgra, frame);
			}
			av_frame_unref(frame);
		}
		if (draining && err == AVERROR_EOF) {
			if (seconds <= 0 || now_s() - start >= seconds)
				break;
			avformat_seek_file(fmt, index, INT64_MIN, 0, 0, 0);
			avcodec_flush_buffers(dec);
			draining = 0;
		} else if (draining && err != AVERROR(EAGAIN) && err < 0) {
			break;                                  /* a broken file: stop */
		}
		if (!draining && seconds > 0 && now_s() - start >= seconds)
			break;
	}
	*elapsed = now_s() - start;
	sws_free_context(&sws);
	av_frame_free(&bgra);
	av_frame_free(&frame);
	av_packet_free(&pkt);
	return frames;
}

static int bench(const char *path, double seconds)
{
	AVFormatContext *fmt = NULL;
	int err = avformat_open_input(&fmt, path, NULL, NULL);
	if (err == AVERROR_INVALIDDATA && av_removed_file(path) != NULL) {
		fprintf(stderr, "avtest: %s: %s\n", path, av_removed_file(path));
		return 1;
	}
	if (err >= 0)
		err = avformat_find_stream_info(fmt, NULL);
	if (err < 0) {
		fprintf(stderr, "avtest: %s: %s\n", path, av_err2str(err));
		return 1;
	}
	int index = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
	if (index < 0) {
		fprintf(stderr, "avtest: %s: no video stream\n", path);
		return 1;
	}
	AVStream *st = fmt->streams[index];
	struct stream s = { 0 };
	err = open_decoder(st, &s, bench_threads, 0);
	if (err < 0) {
		const char *removed = err == AVERROR_DECODER_NOT_FOUND
		                      ? av_removed_codec(st->codecpar->codec_id) : NULL;
		fprintf(stderr, "avtest: %s: %s\n", path, removed ? removed : av_err2str(err));
		return 1;
	}
	for (unsigned i = 0; i < fmt->nb_streams; i++)
		if ((int)i != index)
			fmt->streams[i]->discard = AVDISCARD_ALL;
	AVRational rate = av_guess_frame_rate(fmt, st, NULL);
	double fps_file = rate.num > 0 && rate.den > 0 ? av_q2d(rate) : 0;
	printf("avtest bench: %s\n", path);
	printf("  %s %dx%d %s, %.3f pictures/s; %d processors, decoder threads %d (%s)\n",
	       s.dec->codec->name, st->codecpar->width, st->codecpar->height,
	       av_get_pix_fmt_name((enum AVPixelFormat)st->codecpar->format), fps_file,
	       av_cpu_count(), s.dec->thread_count,
	       s.dec->active_thread_type == FF_THREAD_FRAME ? "frame threads" :
	       s.dec->active_thread_type == FF_THREAD_SLICE ? "slice threads" : "one thread");
	for (int convert = 0; convert <= 1; convert++) {
		double elapsed;
		long frames = bench_run(fmt, index, s.dec, seconds, convert, &elapsed);
		double fps = elapsed > 0 ? (double)frames / elapsed : 0;
		printf("  %-22s %6ld pictures in %6.2f s = %8.2f pictures/s",
		       convert ? "decode + BGRA:" : "decode:", frames, elapsed, fps);
		if (fps_file > 0)
			printf(", %.2fx real time", fps / fps_file);
		printf("\n");
		fflush(stdout);
	}
	close_streams(&s, 1);
	avformat_close_input(&fmt);
	return 0;
}

/* ---- main --------------------------------------------------------------------- */

static int usage(void)
{
	fprintf(stderr,
	        "usage: avtest [--cpuflags FLAGS] FILE\n"
	        "       avtest [--cpuflags FLAGS] --verify DIR\n"
	        "       avtest --hostile DIR\n"
	        "       avtest [--cpuflags FLAGS] [--threads N] --bench FILE [SECONDS]\n");
	return 2;
}

int main(int argc, char **argv)
{
	const char *self = argv[0];
	av_log_set_level(AV_LOG_ERROR);
	md5 = av_md5_alloc();
	if (md5 == NULL)
		return 1;
	if (argc >= 3 && strcmp(argv[1], "--cpuflags") == 0) {
		unsigned flags = 0;
		if (av_parse_cpu_caps(&flags, argv[2]) < 0) {
			fprintf(stderr, "avtest: bad --cpuflags %s\n", argv[2]);
			return 2;
		}
		av_force_cpu_flags((int)flags);
		dav1d_set_cpu_flags_mask(dav1d_mask(flags));
		argc -= 2;
		argv += 2;
	}
	if (argc >= 3 && strcmp(argv[1], "--threads") == 0) {
		bench_threads = atoi(argv[2]);
		if (bench_threads < 0 || bench_threads > 64) {
			fprintf(stderr, "avtest: bad --threads %s\n", argv[2]);
			return 2;
		}
		argc -= 2;
		argv += 2;
	}
	if (argc == 3 && strcmp(argv[1], "--verify") == 0) {
		av_log_set_level(AV_LOG_FATAL);     /* the listings say what matters */
		return verify(argv[2]);
	}
	if (argc == 3 && strcmp(argv[1], "--hostile") == 0)
		return hostile(self, argv[2]);
	if ((argc == 3 || argc == 4) && strcmp(argv[1], "--bench") == 0)
		return bench(argv[2], argc == 4 ? atof(argv[3]) : 10.0);
	if (argc == 2 && argv[1][0] != '-')
		return hash_file(argv[1], stdout);
	return usage();
}

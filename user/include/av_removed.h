/*
 * av_removed.h - the video and sound formats Kovalen's FFmpeg leaves out
 * on purpose, and the sentence a program says when it meets one (K1164).
 *
 * WHY. Kovalen's FFmpeg (user/musl/ffmpeg.mk) had RealMedia, Indeo,
 * Sorenson, Cinepak, QuickTime-era, H.261, MS-MPEG-4 v1/v2 and On2
 * VP6/VP7 decoders (K890). The owner removed them on 31 December 2026
 * (K1164, audit 14): they have a long record of security holes, they run
 * unsandboxed inside the app that plays the file, and nothing tracks
 * FFmpeg's advisories for the pinned version. Without its decoder a file
 * in one of these formats would only fail with FFmpeg's generic words
 * ("Invalid data found when processing input", "no decoder for rv40").
 * A person - or an agent reading the player's state (docs/AI.md 3.1) -
 * should instead be told which format it is and which rule decided, so
 * every program that opens media through Kovalen's FFmpeg (avtest, the
 * Video Player in Kovalen-apps) uses this one list:
 *
 *   av_removed_codec(id)        a stream's codec: the sentence for a
 *                               removed one ("Cinepak video is not
 *                               supported: its decoders were removed
 *                               for security"), else NULL. Ask it when
 *                               avcodec_find_decoder() returned NULL.
 *   av_removed_head(buf, n)     a file whose CONTAINER was removed too
 *                               (RealMedia, raw H.261): FFmpeg can't
 *                               even open it, so the file's first bytes
 *                               are looked at here. Ask it when
 *                               avformat_open_input() failed with
 *                               AVERROR_INVALIDDATA; never before, so a
 *                               file FFmpeg can open is never refused.
 *   av_removed_file(path)       the same, reading the first
 *                               AV_REMOVED_HEAD bytes of the file.
 *
 * The sentences have no full stop: the caller ends or embeds them. The
 * file's bytes are hostile input: every read is bounded by `n`, nothing
 * is allocated, and a file that can't be read is simply "not removed"
 * (the caller's own error then stands).
 *
 * Header-only (static inline): the Video Player gets it through the app
 * SDK (user/include is on KOVALEN_MUSL_CFLAGS), avtest through -iquote;
 * neither needs another library. Needs FFmpeg's headers for AVCodecID.
 */
#ifndef KOVALEN_AV_REMOVED_H
#define KOVALEN_AV_REMOVED_H

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>

#include <libavcodec/codec_id.h>

/* What follows every format's name. */
#define AV_REMOVED_WHY " is not supported: its decoders were removed for security"

/* How much of a file av_removed_file reads: enough for H.261's first
 * picture header and its first three group headers (a QCIF test clip's
 * third group starts 3.7 KB in; a sharp CIF picture's can be tens of
 * KB in). */
#define AV_REMOVED_HEAD (64 * 1024)

/* The removed decoders, by the codec id the (kept) containers give their
 * streams - an AVI with Indeo, a MOV with Sorenson, an MKV with RealVideo
 * still name them. The list is K1164's, kept in step with the decoders
 * user/musl/ffmpeg.mk no longer enables. */
static inline const char *av_removed_codec(enum AVCodecID id)
{
	switch (id) {
	case AV_CODEC_ID_RV10:
	case AV_CODEC_ID_RV20:
	case AV_CODEC_ID_RV30:
	case AV_CODEC_ID_RV40:
		return "RealMedia video" AV_REMOVED_WHY;
	case AV_CODEC_ID_COOK:
	case AV_CODEC_ID_RA_144:
	case AV_CODEC_ID_RA_288:
	case AV_CODEC_ID_SIPR:
		return "RealAudio sound" AV_REMOVED_WHY;
	case AV_CODEC_ID_ATRAC3:
		return "ATRAC3 sound" AV_REMOVED_WHY;
	case AV_CODEC_ID_ATRAC3P:
		return "ATRAC3plus sound" AV_REMOVED_WHY;
	case AV_CODEC_ID_INDEO3:
	case AV_CODEC_ID_INDEO4:
	case AV_CODEC_ID_INDEO5:
		return "Indeo video" AV_REMOVED_WHY;
	case AV_CODEC_ID_SVQ1:
	case AV_CODEC_ID_SVQ3:
		return "Sorenson video" AV_REMOVED_WHY;
	case AV_CODEC_ID_CINEPAK:
		return "Cinepak video" AV_REMOVED_WHY;
	case AV_CODEC_ID_MJPEGB:
		return "Motion JPEG-B video" AV_REMOVED_WHY;
	case AV_CODEC_ID_QTRLE:
		return "QuickTime Animation video" AV_REMOVED_WHY;
	case AV_CODEC_ID_H261:
		return "H.261 video" AV_REMOVED_WHY;
	case AV_CODEC_ID_H263I:
		return "Intel H.263 video" AV_REMOVED_WHY;
	case AV_CODEC_ID_MSMPEG4V1:
		return "MS-MPEG-4 v1 video" AV_REMOVED_WHY;
	case AV_CODEC_ID_MSMPEG4V2:
		return "MS-MPEG-4 v2 video" AV_REMOVED_WHY;
	case AV_CODEC_ID_VP6:
	case AV_CODEC_ID_VP6F:
	case AV_CODEC_ID_VP6A:
		return "On2 VP6 video" AV_REMOVED_WHY;
	case AV_CODEC_ID_VP7:
		return "On2 VP7 video" AV_REMOVED_WHY;
	default:
		return NULL;
	}
}

/* `bits` bits (at most 32) of buf starting at bit `at`, most significant
 * first. The caller keeps at + bits within 8 * n. */
static inline uint32_t av_removed_bits_(const unsigned char *buf, size_t at, unsigned bits)
{
	uint32_t v = 0;
	for (unsigned i = 0; i < bits; i++, at++)
		v = v << 1 | ((buf[at >> 3] >> (7 - (at & 7))) & 1u);
	return v;
}

/* Raw H.261 (ITU-T H.261 section 4.2): a picture starts with the 20-bit
 * picture start code 0000 0000 0000 0001 0000, and each group of blocks
 * with the 16-bit 0000 0000 0000 0001 and its 4-bit group number;
 * neither is byte-aligned. The groups come in a fixed order: 1, 2, 3 ...
 * 12 in a CIF picture, 1, 3, 5 in a QCIF one. A file is taken for H.261
 * when it starts with a picture start code and the first three group
 * starts after it are 1, 2, 3 or 1, 3, 5. Random data after such a
 * start passes 12 times in 3000 (64 KB each); an arbitrary file starts
 * with those 20 bits once in a million, and only a file FFmpeg has
 * already refused is looked at, so a wrong name is a few in a billion -
 * and costs only the wording of a refusal that happens anyway. Our own
 * check, read from the standard. */
static inline int av_removed_is_h261_(const unsigned char *buf, size_t n)
{
	if (n < 3 || buf[0] != 0x00 || buf[1] != 0x01 || (buf[2] & 0xF0) != 0x00)
		return 0;
	unsigned seen[3];
	unsigned groups = 0;
	size_t bits = n * 8;
	for (size_t at = 20; at + 20 <= bits && groups < 3; at++) {
		uint32_t code = av_removed_bits_(buf, at, 20);
		if ((code >> 4) == 0x0001 && (code & 0xF) != 0) {
			seen[groups++] = code & 0xF;
			at += 19;           /* the next code starts after this one */
		}
	}
	return groups == 3 && seen[0] == 1 &&
	       ((seen[1] == 2 && seen[2] == 3) || (seen[1] == 3 && seen[2] == 5));
}

/* A file's first `n` bytes: the sentence for a removed container, or
 * NULL. RealMedia's header object starts ".RMF" (".RMP" in some
 * streams) and two zero bytes of its version; a bare RealAudio file
 * starts ".ra" and 0xFD. */
static inline const char *av_removed_head(const unsigned char *buf, size_t n)
{
	if (buf == NULL)
		return NULL;
	if (n >= 6 && buf[0] == '.' && buf[1] == 'R' && buf[2] == 'M' &&
	    (buf[3] == 'F' || buf[3] == 'P') && buf[4] == 0 && buf[5] == 0)
		return "RealMedia video" AV_REMOVED_WHY;
	if (n >= 4 && buf[0] == '.' && buf[1] == 'r' && buf[2] == 'a' && buf[3] == 0xFD)
		return "RealAudio sound" AV_REMOVED_WHY;
	if (av_removed_is_h261_(buf, n))
		return "H.261 video" AV_REMOVED_WHY;
	return NULL;
}

/* The same for the file at `path` (its first AV_REMOVED_HEAD bytes).
 * NULL when it can't be read or isn't a removed format. */
static inline const char *av_removed_file(const char *path)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return NULL;
	unsigned char *buf = malloc(AV_REMOVED_HEAD);   /* not on a thread's stack */
	if (buf == NULL) {
		close(fd);
		return NULL;
	}
	size_t got = 0;
	while (got < AV_REMOVED_HEAD) {
		ssize_t r = read(fd, buf + got, AV_REMOVED_HEAD - got);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			break;              /* the end, or an error: judge what was read */
		got += (size_t)r;
	}
	close(fd);
	const char *removed = av_removed_head(buf, got);
	free(buf);
	return removed;
}

#endif

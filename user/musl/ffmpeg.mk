# =============================================================================
# ffmpeg.mk - FFmpeg's libraries and dav1d for Kovalen's musl: what a media
# player links (docs/MUSL.md section 8.5). Included by musl.mk.
#
#   make ffmpeg       build/musl/av: include/ and lib/ with libavformat.a,
#                     libavcodec.a, libswscale.a, libswresample.a,
#                     libavutil.a and libdav1d.a, built for Kovalen
#   make avtest       build/musl/bin/avtest, the test and benchmark program
#
# HOW IT IS BUILT
# The release tarballs (tools/fetch_ffmpeg.sh, tools/fetch_dav1d.sh,
# SHA-256 checked; external/) are unpacked into build/musl/ffmpeg-src and
# build/musl/dav1d-src and built by their own build systems, no file
# changed, with tools/kovalen-musl-gcc as the compiler:
#   dav1d    meson and ninja, cross-built (build/musl/dav1d-cross.txt says
#            "linux, x86_64": musl's interface is Linux's), static, 8- and
#            10/12-bit, with its assembly (nasm). meson is not a tool of
#            this machine: it is installed at a fixed version, hash
#            checked, into a Python venv in build/meson-venv.
#   FFmpeg   its configure (LGPL only: no --enable-gpl, no nonfree) and
#            Makefile, out of tree in build/musl/ffmpeg-obj; it finds
#            dav1d through pkg-config (the build machine's) in
#            build/musl/av/lib/pkgconfig. FFMPEG_CONFIGURE, below, is
#            the whole list of what is in: everything off, then what
#            playing films and series needs.
# Both install into build/musl/av. A program for Kovalen links them with
#     $(MUSL_CC) $(FFMPEG_CFLAGS) -o prog prog.c $(FFMPEG_LIBS)
# and depends on $(FFMPEG_STAMP).
#
# The SAME two sources are built a second time for THIS machine (its own
# gcc and C library, build/host-av), only for the tests: avtest built
# against them makes the reference listings of the test clips
# (tests/make-video-clips.py), which Kovalen's avtest must reproduce.
# =============================================================================

FFMPEG_VERSION := 9.1
DAV1D_VERSION  := 1.5.5
FFMPEG_TARBALL := external/ffmpeg-$(FFMPEG_VERSION).tar.xz
DAV1D_TARBALL  := external/dav1d-$(DAV1D_VERSION).tar.xz
FFMPEG_SRC     := $(MUSL_DIR)/ffmpeg-src
DAV1D_SRC      := $(MUSL_DIR)/dav1d-src
AV_DIR         := $(MUSL_DIR)/av
HOST_AV_DIR    := build/host-av
FFMPEG_STAMP   := $(AV_DIR)/.installed
HOST_AV_STAMP  := $(HOST_AV_DIR)/av/.installed

# What a Kovalen program links (static; the order matters).
AV_LIB_NAMES  := avformat avcodec swscale swresample avutil dav1d
FFMPEG_CFLAGS := -I$(AV_DIR)/include
FFMPEG_LIBS   := $(foreach l,$(AV_LIB_NAMES),$(AV_DIR)/lib/lib$(l).a) -lm -lpthread

# meson, for dav1d: one version, its wheel's SHA-256 as PyPI lists it.
MESON_VENV    := build/meson-venv
MESON         := $(MESON_VENV)/bin/meson
MESON_PIN     := meson==1.12.1 --hash=sha256:930bc7542cbd9f57009e182fd014eba48cf1a0180a7b9006d2d32d8f168d8b02

# dav1d: static, both bit depths (8, and 16 for 10- and 12-bit video),
# its x86 assembly (SSE2 to AVX-512, chosen at run time), no tools.
DAV1D_OPTIONS := --buildtype release --default-library static -Dbitdepths=8,16 \
                 -Denable_asm=true -Denable_tools=false -Denable_tests=false \
                 -Denable_examples=false -Denable_docs=false

# FFmpeg's configure, for both builds. Why each:
#   --disable-everything       nothing is in unless named below
#   --disable-autodetect       no library of the build machine slips in
#                              (zlib, xlib, vaapi ...): Kovalen has none
#   --disable-programs/-doc/-avdevice/-avfilter/-network/-hwaccels
#                              libraries only; no devices, filters, sockets
#                              or GPU decoding (Kovalen has no GPU driver)
#   --disable-debug            no DWARF in the libraries (about 4 times
#                              their size); symbols stay
#   --enable-pthreads          frame and slice threads: 1080p needs every
#                              processor
#   --enable-x86asm            the SIMD code (SSE2 ... AVX2, AVX-512),
#                              chosen at run time by CPUID; with nasm
#   --enable-libdav1d          AV1 through dav1d (FFmpeg's own AV1 decoder
#                              only drives GPUs)
# and the parts: the containers and codecs of films and series, their
# parsers and bitstream filters, subtitles, and files as the only protocol.
# configure adds what these need (h263 for mpeg4/msmpeg4v3, vp3 for theora).
# The second set of each (December 2026, the Video Player's maturing, K890):
# the Windows Media, studio (ProRes, DNxHD, DV, FFV1), lossless audio (APE,
# WavPack, TTA, TAK) and text-subtitle formats.
# LEFT OUT ON PURPOSE (owner, 31 December 2026, K1164, audit 14): K890 also
# had RealMedia (the rm demuxer; RealVideo 1-4, Cook, RealAudio 14.4/28.8,
# SIPR, ATRAC3/3+ and their parsers), Indeo 3-5, Sorenson SVQ1/SVQ3,
# Cinepak, Motion JPEG-B, QuickTime Animation, H.261 (demuxer, decoder,
# parser), Intel H.263, MS-MPEG-4 v1/v2 and On2 VP6/VP7. These old decoders
# have a long record of security holes, run unsandboxed inside the player,
# and nothing tracks FFmpeg's advisories for the pinned version; few files
# still need them. Programs name such a file's format instead of failing
# with FFmpeg's generic words (user/include/av_removed.h, which keeps the
# same list). Kept: the realtext subtitle format (plain text, its own
# demuxer), H.263 and Sorenson H.263 in FLV (the flv decoder), MS-MPEG-4 v3
# and WMV1-3. No part kept here selects a removed one (configure's
# _select lines checked for FFmpeg 9.1).
# Everything enabled is LGPL 2.1+: without --enable-gpl configure refuses any GPL-only
# part, and the build checks configure's own "License:" line; a name
# configure doesn't know stops the build (it would only warn).
FFMPEG_CONFIGURE := \
    --enable-static --disable-shared --disable-programs --disable-doc \
    --disable-avdevice --disable-avfilter --disable-network --disable-autodetect \
    --disable-hwaccels --disable-debug --enable-pthreads --enable-x86asm --x86asmexe=nasm \
    --disable-everything --enable-libdav1d --enable-protocol=file \
    --enable-demuxer=matroska,mov,avi,mpegts,mpegps,mpegvideo,ogg,flv,wav,mp3,aac,flac,srt,ass,webvtt,asf \
    --enable-demuxer=h264,hevc,vvc,m4v,obu,ivf,mxf,nut,yuv4mpegpipe,dv,wtv,vc1,vc1t,h263 \
    --enable-demuxer=caf,aiff,ape,tta,wv,dts,truehd,eac3,ac3,mlp,w64,amr,mpc,mpc8,xwma \
    --enable-demuxer=microdvd,subviewer,subviewer1,sami,mpl2,realtext,pjs,jacosub,vplayer,stl \
    --enable-decoder=h264,hevc,vp8,vp9,libdav1d,mpeg4,mpeg2video,mpeg1video,msmpeg4v3,theora,mjpeg \
    --enable-decoder=vvc,vc1,wmv1,wmv2,wmv3,h263,h263p,flv \
    --enable-decoder=prores,dnxhd,dvvideo,ffv1,huffyuv,ffvhuff,utvideo,rawvideo \
    --enable-decoder=aac,aac_latm,ac3,eac3,dca,mp3,mp2,opus,vorbis,flac,alac,truehd,wmav2,'pcm_*' \
    --enable-decoder=wmav1,wmapro,wmalossless,amrnb,amrwb \
    --enable-decoder=ape,wavpack,tta,tak,mp1,gsm,adpcm_ms,adpcm_ima_wav,speex,mlp \
    --enable-decoder=subrip,srt,ass,ssa,movtext,webvtt,dvdsub,pgssub \
    --enable-decoder=dvbsub,text,microdvd,subviewer,subviewer1,sami,xsub,mpl2,realtext,pjs \
    --enable-decoder=jacosub,vplayer,stl,ccaption \
    --enable-parser=h264,hevc,vp8,vp9,av1,mpeg4video,mpegvideo,mjpeg,vp3,aac,aac_latm,ac3,dca \
    --enable-parser=mpegaudio,opus,vorbis,flac,mlp,dvdsub \
    --enable-parser=vvc,vc1,h263,dnxhd,prores,dvbsub,gsm,amr,tak,ffv1 \
    --enable-bsf=h264_mp4toannexb,hevc_mp4toannexb,aac_adtstoasc,vp9_superframe_split \
    --enable-bsf=extract_extradata,av1_frame_split

.PHONY: ffmpeg avtest
ffmpeg: $(FFMPEG_STAMP)
avtest: $(MUSL_DIR)/bin/avtest

$(FFMPEG_TARBALL): tools/fetch_ffmpeg.sh
	tools/fetch_ffmpeg.sh
	@touch $@
$(DAV1D_TARBALL): tools/fetch_dav1d.sh
	tools/fetch_dav1d.sh
	@touch $@

$(FFMPEG_SRC)/.unpacked: $(FFMPEG_TARBALL)
	@echo "  FFMPEG unpack $(FFMPEG_VERSION)"
	@[ ! -d $(FFMPEG_SRC) ] || find $(FFMPEG_SRC) -delete
	@mkdir -p $(FFMPEG_SRC)
	@tar -xJf $(FFMPEG_TARBALL) -C $(FFMPEG_SRC) --strip-components=1
	@touch $@
$(DAV1D_SRC)/.unpacked: $(DAV1D_TARBALL)
	@echo "  DAV1D unpack $(DAV1D_VERSION)"
	@[ ! -d $(DAV1D_SRC) ] || find $(DAV1D_SRC) -delete
	@mkdir -p $(DAV1D_SRC)
	@tar -xJf $(DAV1D_TARBALL) -C $(DAV1D_SRC) --strip-components=1
	@touch $@

$(MESON): user/musl/ffmpeg.mk
	@echo "  MESON venv ($(firstword $(MESON_PIN)))"
	@python3 -m venv $(MESON_VENV)
	@echo "$(MESON_PIN)" > $(MESON_VENV)/requirements.txt
	@$(MESON_VENV)/bin/pip install -q --disable-pip-version-check --require-hashes \
	    -r $(MESON_VENV)/requirements.txt
	@touch $@

# build_dav1d(build dir, prefix, cross file or nothing)
define build_dav1d
	@[ ! -d $(1) ] || find $(1) -delete
	@mkdir -p $(dir $(1))
	@$(MESON) setup $(if $(3),--cross-file $(3)) $(DAV1D_OPTIONS) --prefix=$(abspath $(2)) \
	    -Dlibdir=lib $(1) $(DAV1D_SRC) > $(1).log 2>&1 && \
	    ninja -C $(1) >> $(1).log 2>&1 && \
	    $(MESON) install -C $(1) --quiet >> $(1).log 2>&1 || { tail -30 $(1).log; exit 1; }
endef

# build_ffmpeg(build dir, prefix, extra configure options)
define build_ffmpeg
	@[ ! -d $(1) ] || find $(1) -delete
	@mkdir -p $(1)
	@cd $(1) && PKG_CONFIG_LIBDIR=$(abspath $(2))/lib/pkgconfig \
	    $(abspath $(FFMPEG_SRC))/configure --prefix=$(abspath $(2)) \
	        --pkg-config=pkg-config --pkg-config-flags=--static $(3) $(FFMPEG_CONFIGURE) \
	        > configure.log 2>&1 || { tail -30 configure.log; exit 1; }
	@grep -q '^License: LGPL version 2.1 or later' $(1)/configure.log || \
	    { echo "ffmpeg.mk: FFmpeg's configure no longer says LGPL 2.1"; exit 1; }
	@! grep 'did not match anything' $(1)/configure.log || \
	    { echo "ffmpeg.mk: a part named above is unknown to FFmpeg $(FFMPEG_VERSION)"; exit 1; }
	@$(MAKE) -C $(1) install > $(1)/build.log 2>&1 || { tail -30 $(1)/build.log; exit 1; }
endef

# --- for Kovalen ---------------------------------------------------------------
$(MUSL_DIR)/dav1d-cross.txt: user/musl/ffmpeg.mk
	@mkdir -p $(dir $@)
	@printf "%s\n" "[binaries]" "c = '$(abspath $(MUSL_CC))'" "ar = 'ar'" "strip = 'strip'" \
	    "nasm = 'nasm'" "" "[host_machine]" "system = 'linux'" "cpu_family = 'x86_64'" \
	    "cpu = 'x86_64'" "endian = 'little'" > $@

$(AV_DIR)/.dav1d: $(DAV1D_SRC)/.unpacked $(MUSL_DIR)/dav1d-cross.txt $(MESON) $(MUSL_LIBC) \
                  $(MUSL_SPECS) $(MUSL_CC)
	@echo "  MUSLCC libdav1d.a (dav1d $(DAV1D_VERSION), meson and ninja)"
	$(call build_dav1d,$(MUSL_DIR)/dav1d-obj,$(AV_DIR),$(MUSL_DIR)/dav1d-cross.txt)
	@touch $@

$(FFMPEG_STAMP): $(FFMPEG_SRC)/.unpacked $(AV_DIR)/.dav1d user/musl/ffmpeg.mk $(MUSL_LIBC) $(MUSL_SPECS) $(MUSL_CC)
	@echo "  MUSLCC FFmpeg $(FFMPEG_VERSION)'s libraries (its own configure and Makefile)"
	$(call build_ffmpeg,$(MUSL_DIR)/ffmpeg-obj,$(AV_DIR),--enable-cross-compile \
	    --arch=x86_64 --target-os=linux --cc=$(abspath $(MUSL_CC)))
	@touch $@

# avtest (user/musl/tests/avtest.c): an 8 MiB main stack, as on Linux
# (the decoders run in the main thread too when a file has no threads).
$(MUSL_DIR)/bin/avtest: user/musl/tests/avtest.c user/include/av_removed.h $(FFMPEG_STAMP) $(MUSL_LIBC) $(MUSL_SPECS) \
                        $(MUSL_CC)
	@echo "  MUSLCC $@ (FFmpeg $(FFMPEG_VERSION), dav1d $(DAV1D_VERSION))"
	@mkdir -p $(dir $@)
	@$(MUSL_CC) -O2 -g -Wall -Wextra -Werror $(FFMPEG_CFLAGS) -iquote user/include \
	    -Wl,-z,stack-size=8388608 -o $@ $< $(FFMPEG_LIBS)

# --- for this machine, for the tests ---------------------------------------------
$(HOST_AV_DIR)/av/.dav1d: $(DAV1D_SRC)/.unpacked $(MESON)
	@echo "  CC   libdav1d.a for this machine (the tests' references)"
	$(call build_dav1d,$(HOST_AV_DIR)/dav1d-obj,$(HOST_AV_DIR)/av,)
	@touch $@
$(HOST_AV_STAMP): $(FFMPEG_SRC)/.unpacked $(HOST_AV_DIR)/av/.dav1d user/musl/ffmpeg.mk
	@echo "  CC   FFmpeg $(FFMPEG_VERSION)'s libraries for this machine (the tests' references)"
	$(call build_ffmpeg,$(HOST_AV_DIR)/ffmpeg-obj,$(HOST_AV_DIR)/av,)
	@touch $@
$(HOST_AV_DIR)/avtest: user/musl/tests/avtest.c user/include/av_removed.h $(HOST_AV_STAMP)
	@echo "  CC   $@ (host)"
	@gcc -O2 -g -Wall -Wextra -Werror -I$(HOST_AV_DIR)/av/include -iquote user/include -o $@ $< \
	    $(foreach l,$(AV_LIB_NAMES),$(HOST_AV_DIR)/av/lib/lib$(l).a) -lm -lpthread

# The test clips, their references and their damaged copies
# (tests/make-video-clips.py, with this machine's ffmpeg; nothing is
# committed). Without an ffmpeg here they are not made, and
# tests/run-tests.sh leaves them off the test disk.
build/video-clips/.made: tests/make-video-clips.py $(HOST_AV_DIR)/avtest
	@if command -v ffmpeg >/dev/null 2>&1; then \
	    echo "  GEN  $(dir $@) (this machine's ffmpeg; references by FFmpeg $(FFMPEG_VERSION))"; \
	    python3 tests/make-video-clips.py $(dir $@) $(HOST_AV_DIR)/avtest && touch $@; \
	else echo "note: no ffmpeg on this machine: no video test clips"; fi
test-plain test-iommu test-one: build/video-clips/.made

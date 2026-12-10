# =============================================================================
# video.mk - the Video Player (user/musl/video; docs/MUSL.md section 3.1),
# included by the GNUmakefile after musl.mk (it uses ffmpeg.mk's and
# musl.mk's variables; kept apart so changing it rebuilds neither FFmpeg
# nor musl).
#
#   make video        build/musl/bin/video
#
# FFmpeg's libraries and the bridge (libkovalen-musl.a: the window,
# drawing and sound), with an 8 MiB main stack like avtest's.
# =============================================================================
VIDEO_SOURCES := $(sort $(wildcard user/musl/video/*.c))
.PHONY: video
video: $(MUSL_DIR)/bin/video
$(MUSL_DIR)/bin/video: $(VIDEO_SOURCES) user/musl/video/video.h user/musl/video/video.mk \
                       $(FFMPEG_STAMP) $(KOVALEN_MUSL_LIB) $(MUSL_LIBC) $(MUSL_SPECS) $(MUSL_CC)
	@echo "  MUSLCC $@ (FFmpeg $(FFMPEG_VERSION), dav1d $(DAV1D_VERSION), with the bridge)"
	@mkdir -p $(dir $@)
	@$(MUSL_CC) -O2 -g -Wall -Wextra -Werror $(KOVALEN_MUSL_CFLAGS) $(FFMPEG_CFLAGS) \
	    -Wl,-z,stack-size=8388608 -o $@ $(VIDEO_SOURCES) $(FFMPEG_LIBS) $(KOVALEN_MUSL_LIBS)

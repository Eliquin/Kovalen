# tools/fuzz/images/fuzz.mk - host-side fuzzing of the picture decoders
# (user/gfx: BMP, PNG and inflate, JPEG and EXIF, GIF and its player).
# Every program that shows a picture reads outside data with them, the
# desktop too (audit 15, r2 F2 / r4 X6). The fuzzer also holds each
# decode to its memory limit (fuzz_images.c).
# Included by the GNUmakefile after the storage fuzzers, whose FUZZ_*
# settings and tools/fuzz/driver.c it uses.
#
#   make fuzz-images-quick   a few seconds; part of `make test`
#   make fuzz-images         FUZZ_TIME seconds (default 300)
#
# Seeds: the self-test's pictures, BMPs of each layout and the costly
# hostile files audit 15 found (make_seeds.py), made into
# build/fuzz/seeds-images; crashes land in build/fuzz/crashes/images.

FUZZ_IMAGES_SRC  := tools/fuzz/images
FUZZ_IMAGES_GFX  := $(addprefix user/gfx/,image.c inflate.c png.c jpeg.c gif.c exif.c bmp.c \
                      surface.c blit.c)

$(FUZZ_DIR)/fuzz-images: $(FUZZ_IMAGES_SRC)/fuzz_images.c $(FUZZ_IMAGES_GFX) \
                         $(wildcard user/gfx/*.h) $(FUZZ_DIR)/obj/driver.o $(FUZZ_IMAGES_SRC)/fuzz.mk
	@mkdir -p $(dir $@)
	@echo "  CC   $@"
	@$(FUZZ_CC) $(FUZZ_BASE) $(FUZZ_COV) -Wextra -Werror -Iuser -Iuser/include \
	    $(FUZZ_IMAGES_SRC)/fuzz_images.c $(FUZZ_IMAGES_GFX) $(FUZZ_DIR)/obj/driver.o -lm -o $@

$(FUZZ_DIR)/seeds-images/.done: $(FUZZ_IMAGES_SRC)/make_seeds.py $(FUZZ_IMAGES_SRC)/fuzz.mk \
                                user/programs/imgview/testdata.c
	@echo "  GEN  $(FUZZ_DIR)/seeds-images"
	@python3 $(FUZZ_IMAGES_SRC)/make_seeds.py $(FUZZ_DIR)/seeds-images
	@touch $@

.PHONY: fuzz-images fuzz-images-quick
fuzz-images: $(FUZZ_DIR)/fuzz-images $(FUZZ_DIR)/seeds-images/.done
	@mkdir -p $(FUZZ_DIR)/corpus/images $(FUZZ_DIR)/crashes/images
	$(FUZZ_DIR)/fuzz-images -corpus $(FUZZ_DIR)/seeds-images -corpus $(FUZZ_DIR)/corpus/images \
	    -save $(FUZZ_DIR)/corpus/images -crashes $(FUZZ_DIR)/crashes/images -max_len 16384 \
	    -timeout 5 -time $(FUZZ_TIME) -runs 0
fuzz: fuzz-images

ifeq ($(FUZZ_HAVE),yes)
fuzz-images-quick: $(FUZZ_DIR)/fuzz-images $(FUZZ_DIR)/seeds-images/.done
	@mkdir -p $(FUZZ_DIR)/crashes/images
	@printf '  FUZZ images         '
	@$(FUZZ_DIR)/fuzz-images -quiet -corpus $(FUZZ_DIR)/seeds-images -seed 1 \
	    -time $(FUZZ_CHECK_TIME) -runs 0 -max_len 16384 -timeout 5 \
	    -crashes $(FUZZ_DIR)/crashes/images
else
fuzz-images-quick:
	@echo "  FUZZ skipped: $(FUZZ_CC) with AddressSanitizer is not installed"
endif

test: fuzz-images-quick

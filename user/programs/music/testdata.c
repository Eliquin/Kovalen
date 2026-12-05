/*
 * testdata.c - the sound files the self-test decodes, built into the
 * program (made by tools/make_music_tests.py from a signal selftest.c can
 * compute; see there). The assembler's .incbin copies each file in
 * whole; the GNUmakefile rebuilds this file when one changes.
 */
#include "core.h"

#define EMBED(symbol, file)                                                  \
    __asm__(".section .rodata\n"                                             \
            ".balign 16\n"                                                   \
            ".global " #symbol "\n"                                          \
            #symbol ":\n"                                                    \
            ".incbin \"user/programs/music/testdata/" file "\"\n"            \
            ".global " #symbol "_end\n"                                      \
            #symbol "_end:\n"                                                \
            ".previous\n")

EMBED(test_f16s_flac, "f16s.flac");
EMBED(test_f24m_flac, "f24m.flac");
EMBED(test_m1cbr_mp3, "m1cbr.mp3");
EMBED(test_m1cbr_ref, "m1cbr.mp3.ref");
EMBED(test_m1vbr_mp3, "m1vbr.mp3");
EMBED(test_m1vbr_ref, "m1vbr.mp3.ref");
EMBED(test_m2mono_mp3, "m2mono.mp3");
EMBED(test_m2mono_ref, "m2mono.mp3.ref");
EMBED(test_m25mono_mp3, "m25mono.mp3");
EMBED(test_m25mono_ref, "m25mono.mp3.ref");

extern const uint8_t test_f16s_flac[], test_f16s_flac_end[];
extern const uint8_t test_f24m_flac[], test_f24m_flac_end[];
extern const uint8_t test_m1cbr_mp3[], test_m1cbr_mp3_end[], test_m1cbr_ref[], test_m1cbr_ref_end[];
extern const uint8_t test_m1vbr_mp3[], test_m1vbr_mp3_end[], test_m1vbr_ref[], test_m1vbr_ref_end[];
extern const uint8_t test_m2mono_mp3[], test_m2mono_mp3_end[], test_m2mono_ref[], test_m2mono_ref_end[];
extern const uint8_t test_m25mono_mp3[], test_m25mono_mp3_end[], test_m25mono_ref[],
    test_m25mono_ref_end[];

const struct test_file music_test_files[] = {
    { "f16s.flac", test_f16s_flac, test_f16s_flac_end, NULL, NULL },
    { "f24m.flac", test_f24m_flac, test_f24m_flac_end, NULL, NULL },
    { "m1cbr.mp3", test_m1cbr_mp3, test_m1cbr_mp3_end, test_m1cbr_ref, test_m1cbr_ref_end },
    { "m1vbr.mp3", test_m1vbr_mp3, test_m1vbr_mp3_end, test_m1vbr_ref, test_m1vbr_ref_end },
    { "m2mono.mp3", test_m2mono_mp3, test_m2mono_mp3_end, test_m2mono_ref, test_m2mono_ref_end },
    { "m25mono.mp3", test_m25mono_mp3, test_m25mono_mp3_end, test_m25mono_ref,
      test_m25mono_ref_end },
};
const size_t music_test_file_count = sizeof music_test_files / sizeof music_test_files[0];

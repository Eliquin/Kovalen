/* target_name.c - names a TLS fuzz target for tools/fuzz/net/driver.c
 * (Mbed TLS's own harnesses don't; fuzz.mk passes -DFUZZ_NAME). */
const char *fuzz_target_name = FUZZ_NAME;

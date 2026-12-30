/* MP3 for libSceAjm is not built in: Diablo III's FMOD decodes ATRAC9 through Ajm and its other
 * formats in software (hypothesis, docs/01-research.md). Instances of the MP3 codec fail to
 * create (ERR_OUT_OF_RESOURCES in runtime_ajm.c) and the first attempt is logged. */
#include "runtime.h"
#include <stdio.h>

static int warned;
static void warn(void) {
    if (!__atomic_exchange_n(&warned, 1, __ATOMIC_RELAXED)) puts("Runtime: Ajm MP3 requested; MP3 decoding is not built in");
}
int runtime_mp3_parse(const unsigned char *data, uint32_t size, int parse_ofl, int layer3_only, Mp3Frame *frame) {
    (void)data; (void)size; (void)parse_ofl; (void)layer3_only; (void)frame;
    warn();
    return -1;
}
Mp3Decoder *runtime_mp3_open(void) { warn(); return NULL; }
void runtime_mp3_close(Mp3Decoder *decoder) { (void)decoder; }
void runtime_mp3_reset(Mp3Decoder *decoder) { (void)decoder; }
int runtime_mp3_decode(Mp3Decoder *decoder, const unsigned char *data, int size, float *pcm, int max_samples, int *channels) {
    (void)decoder; (void)data; (void)size; (void)pcm; (void)max_samples; (void)channels;
    return -1;
}

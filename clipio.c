#include "clipio.h"
#include <opusfile.h>
#include <stdlib.h>

float *clip_load_region(const char *path, double start_s, double len_s, size_t *frames) {
    int err = 0;
    OggOpusFile *of = op_open_file(path, &err);
    if (!of) return NULL;
    size_t want = (size_t)(len_s * 48000);
    float *out = malloc(want * 2 * sizeof(float));
    if (!out) { op_free(of); return NULL; }
    if (start_s > 0) op_pcm_seek(of, (ogg_int64_t)(start_s * 48000));
    size_t got = 0;
    while (got < want) {
        int n = op_read_float_stereo(of, out + got * 2, (int)((want - got) * 2));
        if (n <= 0) break;
        got += (size_t)n;
    }
    op_free(of);
    if (got == 0) { free(out); return NULL; }
    *frames = got;
    return out;
}

double clip_duration_s(const char *path) {
    int err = 0;
    OggOpusFile *of = op_open_file(path, &err);
    if (!of) return -1;
    ogg_int64_t n = op_pcm_total(of, -1);
    op_free(of);
    return n > 0 ? (double)n / 48000.0 : -1;
}

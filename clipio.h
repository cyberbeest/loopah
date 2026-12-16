#ifndef CLIPIO_H
#define CLIPIO_H
#include <stddef.h>

/* Decodes part of a clip to 48 kHz interleaved stereo float. Returns a malloc'd
 * buffer (free it) and sets *frames, or NULL on failure. A region that runs past
 * the end of the clip is returned shorter. */
float *clip_load_region(const char *path, double start_s, double len_s, size_t *frames);
double clip_duration_s(const char *path);           /* seconds, or -1 */
#endif

#ifndef ENGINE_H
#define ENGINE_H
#include <stdbool.h>

typedef struct { char name[256]; char desc[256]; } DevInfo;

/* Device lists (blocking until the server answered). Returns count. */
int  engine_list_sources(DevInfo *out, int max);
int  engine_list_sinks(DevInfo *out, int max);

/* Start passing input to output. Returns true on success, else fills err. */
/* out_ms: playback buffer, in_ms: capture chunk, prime_ms: audio buffered before output starts */
bool engine_start(const char *source, const char *sink, int out_ms, int in_ms, int prime_ms, char *err, int errlen);
void engine_stop(void);
bool engine_running(void);
float engine_peak(void);          /* input peak since last call, 0..1 */
double engine_latency_ms(void);   /* reported stream latency in+out */
int engine_underruns(void);
#endif

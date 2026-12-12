/* Command-line test for the analysis: ./analyze clip.opus ... */
#include "analyze.h"
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        Analysis a;
        analyze_clip(argv[i], &a);
        const char *name = strrchr(argv[i], '/');
        name = name ? name + 1 : argv[i];
        if (!a.ok)
            printf("%-28s %5.1f s  no result (%s)\n", name, a.duration_s, a.note);
        else
            printf("%-28s %5.1f s  %6.1f BPM  conf %3.0f%%   grid %.1f pattern %.1f gap %.2f   z %.1f strength %.3f multiples %d/%d rival %.2f %s\n",
                   name, a.duration_s, a.bpm, a.confidence * 100, a.bpm_grid, a.bpm_pattern, a.agree, a.z, a.strength,
                   a.matched, a.possible, a.rival, a.note);
    }
    return 0;
}

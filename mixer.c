#include "mixer.h"
#include <alsa/asoundlib.h>
#include <stdio.h>

static snd_mixer_t *open_mixer(int card) {
    snd_mixer_t *m = NULL;
    char dev[16];
    snprintf(dev, sizeof dev, "hw:%d", card);
    if (snd_mixer_open(&m, 0) < 0) return NULL;
    if (snd_mixer_attach(m, dev) < 0 || snd_mixer_selem_register(m, NULL, NULL) < 0 || snd_mixer_load(m) < 0) {
        snd_mixer_close(m);
        return NULL;
    }
    return m;
}

static snd_mixer_elem_t *find(snd_mixer_t *m, const char *name) {
    snd_mixer_selem_id_t *id;
    snd_mixer_selem_id_alloca(&id);
    snd_mixer_selem_id_set_index(id, 0);
    snd_mixer_selem_id_set_name(id, name);
    return snd_mixer_find_selem(m, id);
}

/* The capture element of the input the card is currently set to record from. */
static snd_mixer_elem_t *input_elem(snd_mixer_t *m) {
    char active[64] = "";
    snd_mixer_elem_t *src = find(m, "PCM Capture Source");
    if (src && snd_mixer_selem_is_enumerated(src)) {
        unsigned idx;
        if (snd_mixer_selem_get_enum_item(src, 0, &idx) == 0)
            snd_mixer_selem_get_enum_item_name(src, idx, sizeof active, active);
    }
    const char *cands[] = { active, "Capture", "Mic", NULL };
    for (int i = 0; cands[i]; i++) {
        if (!cands[i][0]) continue;
        snd_mixer_elem_t *e = find(m, cands[i]);
        if (e && snd_mixer_selem_has_capture_volume(e)) return e;
    }
    return NULL;
}

int mixer_input_get_pct(int card) {
    snd_mixer_t *m = open_mixer(card);
    if (!m) return -1;
    int r = -1;
    snd_mixer_elem_t *e = input_elem(m);
    if (e) {
        long lo, hi, v;
        snd_mixer_selem_get_capture_volume_range(e, &lo, &hi);
        if (hi > lo && snd_mixer_selem_get_capture_volume(e, SND_MIXER_SCHN_FRONT_LEFT, &v) == 0)
            r = (int)(((v - lo) * 100 + (hi - lo) / 2) / (hi - lo));
    }
    snd_mixer_close(m);
    return r;
}

int mixer_input_set_pct(int card, int pct) {
    snd_mixer_t *m = open_mixer(card);
    if (!m) return -1;
    int r = -1;
    snd_mixer_elem_t *e = input_elem(m);
    if (e) {
        long lo, hi;
        snd_mixer_selem_get_capture_volume_range(e, &lo, &hi);
        r = snd_mixer_selem_set_capture_volume_all(e, lo + (hi - lo) * pct / 100);
        if (snd_mixer_selem_has_capture_switch(e)) snd_mixer_selem_set_capture_switch_all(e, 1);
    }
    snd_mixer_close(m);
    return r;
}

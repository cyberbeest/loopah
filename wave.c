#include "app.h"

static gboolean track_audible(int t);

/* The display splits into equal lanes: the live input (track 0) and every track that is playing. */
static gboolean track_audible(int t) {
    return engine_transport_running() && outline[t].n && engine_track_audible(t);
}

gboolean draw_wave(GtkWidget *w, cairo_t *cr, gpointer u) {
    (void)u;
    int W = gtk_widget_get_allocated_width(w), H = gtk_widget_get_allocated_height(w);
    GtkStyleContext *sc = gtk_widget_get_style_context(w);
    GdkRGBA fg; gtk_style_context_get_color(sc, gtk_style_context_get_state(sc), &fg);
    int iw = W - 2;                               /* inside the border */
    int nowx = iw * 3 / 4;                        /* "now" sits 25% from the right; the rest is the future */
    int lane_track[ENGINE_MAX_TRACKS + 1], nl = 0;
    lane_track[nl++] = -1;                        /* the live input */
    for (int t = 0; t < ENGINE_MAX_TRACKS; t++) if (track_audible(t)) lane_track[nl++] = t;
    double LH = (double)(H - 2) / nl;
    cairo_set_line_width(cr, 1);
    cairo_select_font_face(cr, "sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 10);
    static const struct { double lin; const char *label; } th[] = { { 0.7079, "-3 dB" }, { 0.5012, "-6 dB" } };
    int64_t head = (int64_t)engine_wave_head();
    for (int l = 0; l < nl; l++) {
        int t = lane_track[l];
        double top = 1 + l * LH, mid = top + LH / 2, half = LH / 2 - 1;      /* lane edges = full scale */
        cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.05);          /* the future, tinted */
        cairo_rectangle(cr, 1 + nowx, top, iw - nowx, LH); cairo_fill(cr);
        cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.25);
        cairo_move_to(cr, 1, mid); cairo_line_to(cr, W - 1, mid); cairo_stroke(cr);
        double dash[] = { 4, 4 };
        cairo_set_dash(cr, dash, 2, 0);
        cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.2);
        for (int k = 0; k < 2; k++)
            for (int sgn = -1; sgn <= 1; sgn += 2) {
                double y = mid + sgn * th[k].lin * half + 0.5;
                cairo_move_to(cr, 1, y); cairo_line_to(cr, W - 1, y); cairo_stroke(cr);
            }
        cairo_set_dash(cr, NULL, 0, 0);
        if (LH >= 90) {
            cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.45);
            for (int k = 0; k < 2; k++) {
                cairo_move_to(cr, 4, mid - th[k].lin * half - 2); cairo_show_text(cr, th[k].label);
                cairo_move_to(cr, 4, mid + th[k].lin * half + 11); cairo_show_text(cr, th[k].label);
            }
        }
        if (t < 0 && is_on(cr_btn)) {            /* gate: the level a clip starts at (RMS, shown as the equivalent sine peak) */
            double lin = pow(10.0, recorder_open_db() / 20.0) * 1.414;
            if (lin < 1) {
                cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.35);
                for (int sgn = -1; sgn <= 1; sgn += 2) {
                    double y = mid + sgn * lin * half + 0.5;
                    cairo_move_to(cr, 1, y); cairo_line_to(cr, W - 1, y); cairo_stroke(cr);
                }
                cairo_move_to(cr, 4, mid - lin * half - 2); cairo_show_text(cr, "gate");
            }
        }
        if (t < 0) {                              /* live input, as it comes in */
            gdk_cairo_set_source_rgba(cr, &fg);
            for (int x = 0; x < nowx; x++) {
                int64_t idx = head - nowx + x;
                if (idx < 0) continue;
                float mn, mx; engine_wave_get((uint64_t)idx, &mn, &mx);
                double y1 = mid - mx * half, y2 = mid - mn * half;
                if (y2 - y1 < 1) { y1 -= 0.5; y2 += 0.5; }
                cairo_move_to(cr, 1 + x + 0.5, y1); cairo_line_to(cr, 1 + x + 0.5, y2);
            }
            cairo_stroke(cr);
        } else {                                  /* a track's loop runs through "now": the right side is what is coming up */
            double vol = trk[t].vol ? gtk_range_get_value(GTK_RANGE(trk[t].vol)) / 100.0 : 1.0;
            long cur = (long)(engine_track_position(t) / (48 * WAVE_COL_MS)) - spin_i(sp_out) / WAVE_COL_MS;
            cairo_set_source_rgba(cr, 0.20, 0.52, 0.89, 0.75);
            for (int x = 0; x < iw; x++) {
                long c = ((cur + (x - nowx)) % outline[t].n + outline[t].n) % outline[t].n;
                double y1 = mid - outline[t].mx[c] * vol * half, y2 = mid - outline[t].mn[c] * vol * half;
                if (y2 - y1 < 1) { y1 -= 0.5; y2 += 0.5; }
                cairo_move_to(cr, 1 + x + 0.5, y1); cairo_line_to(cr, 1 + x + 0.5, y2);
            }
            cairo_stroke(cr);
        }
        cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.6);           /* lane name, just right of "now" */
        cairo_move_to(cr, 1 + nowx + 6, top + 12);
        cairo_show_text(cr, t < 0 ? live_name_text : trk[t].lane);
        if (l < nl - 1) {                                                    /* lane separator */
            cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.5);
            cairo_move_to(cr, 0, top + LH); cairo_line_to(cr, W, top + LH); cairo_stroke(cr);
        }
    }
    cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.6);
    cairo_rectangle(cr, 0.5, 0.5, W - 1, H - 1); cairo_stroke(cr);
    cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.9);
    cairo_set_line_width(cr, 2);
    cairo_move_to(cr, 1 + nowx, 1); cairo_line_to(cr, 1 + nowx, H - 1); cairo_stroke(cr);
    if (recorder_recording()) {
        cairo_set_source_rgb(cr, 0.85, 0.12, 0.12);
        cairo_arc(cr, W - 44, 14, 5, 0, 6.2832); cairo_fill(cr);
        cairo_move_to(cr, W - 34, 18); cairo_show_text(cr, "REC");
    }
    return FALSE;
}

/* ================= mixer mirrors ================= */

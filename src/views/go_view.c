#include "go_view.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

struct GoView {
    View* view;
    GoViewInputCallback input_cb;
    void* input_ctx;
};

static bool go_view_input_callback(InputEvent* event, void* context) {
    GoView* go_view = context;
    if(go_view && go_view->input_cb) {
        return go_view->input_cb(event, go_view->input_ctx);
    }
    return false;
}

static const char* hot_cold_word(int32_t percent, bool valid) {
    if(!valid) return "SEARCHING...";
    if(percent >= 85) return "ON TOP OF IT!";
    if(percent >= 65) return "HOT!";
    if(percent >= 40) return "WARM";
    if(percent >= 15) return "COLD";
    return "FREEZING";
}

static void go_view_draw_callback(Canvas* canvas, void* model) {
    GoViewModel* m = model;

    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);

    // --- header: type + config summary ---
    canvas_set_font(canvas, FontSecondary);
    char header[80];
    snprintf(header, sizeof(header), "%s  %s", m->type_name, m->config_summary);
    canvas_draw_str(canvas, 2, 9, header);
    canvas_draw_line(canvas, 0, 11, 128, 11);

    if(!m->link_ok) {
        const char* title = m->link_error_title[0] != '\0' ? m->link_error_title : "No ESP32 link";
        const char* detail =
            m->link_error_detail[0] != '\0' ? m->link_error_detail : "Check wiring & firmware";
        canvas_set_font(canvas, FontPrimary);
        canvas_draw_str_aligned(canvas, 64, 30, AlignCenter, AlignCenter, title);
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str_aligned(canvas, 64, 42, AlignCenter, AlignCenter, detail);
        return;
    }

    // --- big number ---
    char big[16];
    if(!m->valid) {
        snprintf(big, sizeof(big), "--");
    } else if(m->is_dbm) {
        snprintf(big, sizeof(big), "%ld", (long)m->value);
    } else {
        snprintf(big, sizeof(big), "%ld%%", (long)m->value);
    }
    canvas_set_font(canvas, FontBigNumbers);
    canvas_draw_str_aligned(canvas, 64, 34, AlignCenter, AlignCenter, big);

    if(m->valid && m->is_dbm) {
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str_aligned(canvas, 118, 34, AlignRight, AlignCenter, "dBm");
    }

    if(m->show_coax_hud && m->valid) {
        canvas_set_font(canvas, FontSecondary);
        char pk[16];
        char fl[16];
        snprintf(pk, sizeof(pk), "Pk:%ld", (long)m->peak_dbm);
        snprintf(fl, sizeof(fl), "Fl:%ld", (long)m->floor_dbm);
        canvas_draw_str(canvas, 2, 23, pk);
        canvas_draw_str(canvas, 2, 34, fl);
        if(m->pulse_detected) {
            canvas_draw_disc(canvas, 121, 20, 3);
        } else {
            canvas_draw_circle(canvas, 121, 20, 3);
        }
        if(m->muted) {
            canvas_draw_str_aligned(canvas, 125, 58, AlignRight, AlignCenter, "MUTE");
        }
    }

    // --- proximity bar ---
    int32_t percent = m->percent;
    if(percent < 0) percent = 0;
    if(percent > 100) percent = 100;
    const uint8_t bar_x = 4, bar_y = 46, bar_w = 120, bar_h = 8;
    canvas_draw_frame(canvas, bar_x, bar_y, bar_w, bar_h);
    uint8_t fill_w = (uint8_t)((bar_w - 2) * percent / 100);
    if(fill_w > 0) {
        canvas_draw_box(canvas, bar_x + 1, bar_y + 1, fill_w, bar_h - 2);
    }

    // --- hot/cold word / unmistakable GPIO 17 vs RF banner ---
    if(m->touch_detected) {
        canvas_draw_box(canvas, 0, 51, 128, 13);
        canvas_set_color(canvas, ColorWhite);
        canvas_set_font(canvas, FontPrimary);
        canvas_draw_str_aligned(canvas, 64, 58, AlignCenter, AlignCenter, "PIN17 TOUCH!");
        canvas_set_color(canvas, ColorBlack);
    } else {
        canvas_set_font(canvas, FontPrimary);
        char status[24];
        if(m->is_cable_finder && m->valid) {
            snprintf(status, sizeof(status), "RF: %s", hot_cold_word(percent, m->valid));
        } else {
            snprintf(status, sizeof(status), "%s", hot_cold_word(percent, m->valid));
        }
        canvas_draw_str_aligned(canvas, 64, 58, AlignCenter, AlignCenter, status);
    }

    if(m->below_threshold) {
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str_aligned(canvas, 4, 58, AlignLeft, AlignCenter, "!");
    }

    // --- corner label (small, top-right, e.g. the channel) ---
    if(m->corner_text[0] != '\0') {
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str_aligned(canvas, 126, 9, AlignRight, AlignCenter, m->corner_text);
    }
}

GoView* go_view_alloc(void) {
    GoView* go_view = malloc(sizeof(GoView));
    go_view->view = view_alloc();
    go_view->input_cb = NULL;
    go_view->input_ctx = NULL;
    view_allocate_model(go_view->view, ViewModelTypeLocking, sizeof(GoViewModel));
    view_set_context(go_view->view, go_view);
    view_set_draw_callback(go_view->view, go_view_draw_callback);
    view_set_input_callback(go_view->view, go_view_input_callback);

    with_view_model(
        go_view->view, GoViewModel * model, { memset(model, 0, sizeof(GoViewModel)); }, false);

    return go_view;
}

void go_view_free(GoView* go_view) {
    view_free(go_view->view);
    free(go_view);
}

View* go_view_get_view(GoView* go_view) {
    return go_view->view;
}

void go_view_set_model(GoView* go_view, const GoViewModel* new_model) {
    with_view_model(
        go_view->view, GoViewModel * model, { *model = *new_model; }, true);
}

void go_view_set_input_callback(GoView* go_view, GoViewInputCallback callback, void* context) {
    go_view->input_cb = callback;
    go_view->input_ctx = context;
}

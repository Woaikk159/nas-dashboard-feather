#pragma once

#include <windows.h>

#define FM_MARGIN 10.0f
#define FM_COMPACT_W 448.0f
#define FM_COMPACT_H 72.0f
#define FM_FULL_W 420.0f

typedef struct {
    float x, y, w, h;
} FmRect;

typedef struct {
    BOOL compact;
    int vol_rows;       /* 1..3 visible volume rows in full mode */
    float w, h;         /* panel size in logical pixels (without shadow margin) */
    FmRect btn_mode;    /* collapse (full) / expand (compact) */
    FmRect btn_close;   /* hide to tray */
    FmRect drag_area;   /* dragging region */
} FmLayout;

void fm_layout_compute(FmLayout *L, BOOL compact, int vol_rows);
BOOL fm_rect_contains(FmRect r, float x, float y);
int fm_clamp_vol_rows(int volume_count);

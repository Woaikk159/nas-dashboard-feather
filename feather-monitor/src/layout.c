#include "layout.h"

int fm_clamp_vol_rows(int volume_count)
{
    if (volume_count < 1) return 1;
    if (volume_count > 3) return 3;
    return volume_count;
}

void fm_layout_compute(FmLayout *L, BOOL compact, int vol_rows)
{
    ZeroMemory(L, sizeof(*L));
    L->compact = compact;
    if (compact) {
        L->vol_rows = 1;
        L->w = FM_COMPACT_W;
        L->h = FM_COMPACT_H;
        L->btn_close = (FmRect){FM_COMPACT_W - 14.0f - 26.0f - 6.0f - 26.0f, 23.0f, 26.0f, 26.0f};
        L->btn_mode = (FmRect){FM_COMPACT_W - 14.0f - 26.0f, 23.0f, 26.0f, 26.0f};
        L->drag_area = (FmRect){0.0f, 0.0f, L->btn_close.x, FM_COMPACT_H};
    } else {
        int rows = vol_rows < 1 ? 1 : (vol_rows > 3 ? 3 : vol_rows);
        L->vol_rows = rows;
        L->w = FM_FULL_W;
        L->h = 634.0f + 42.0f * (float)rows; /* 676 / 718 / 760 */
        L->btn_close = (FmRect){FM_FULL_W - 14.0f - 26.0f, 18.0f, 26.0f, 26.0f};
        L->btn_mode = (FmRect){L->btn_close.x - 6.0f - 26.0f, 18.0f, 26.0f, 26.0f};
        L->drag_area = (FmRect){0.0f, 0.0f, L->btn_mode.x - 4.0f, 64.0f};
    }
}

BOOL fm_rect_contains(FmRect r, float x, float y)
{
    return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h;
}

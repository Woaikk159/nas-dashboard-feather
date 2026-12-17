#define _WIN32_WINNT 0x0A00
#define WINVER 0x0A00
#define NTDDI_VERSION 0x0A000000
#define WIN32_LEAN_AND_MEAN

#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

#include "render.h"

/* ------------------------------------------------------------------------- */
/* palette                                                                    */
/* ------------------------------------------------------------------------- */
#define C_ARGB(a, r, g, b) ((DWORD)(((DWORD)(a) << 24) | ((DWORD)(r) << 16) | ((DWORD)(g) << 8) | (DWORD)(b)))
#define C_RGB(r, g, b) C_ARGB(255, r, g, b)
#define PI_F 3.14159265358979323846f

#define COL_TEXT       C_RGB(242, 247, 255)
#define COL_TEXT2      C_RGB(180, 196, 218)
#define COL_MUTED      C_RGB(123, 144, 173)
#define COL_FAINT      C_RGB(81, 99, 126)
#define COL_CPU        C_RGB(95, 227, 230)
#define COL_CPU2       C_RGB(91, 168, 255)
#define COL_GPU        C_RGB(158, 147, 255)
#define COL_GPU2       C_RGB(192, 139, 255)
#define COL_MEM        C_RGB(255, 194, 102)
#define COL_MEM2       C_RGB(255, 158, 107)
#define COL_NET        C_RGB(91, 184, 255)
#define COL_DOWN       C_RGB(99, 217, 245)
#define COL_DOWN_TXT   C_RGB(155, 235, 245)
#define COL_UP         C_RGB(255, 127, 174)
#define COL_UP_TXT     C_RGB(255, 165, 194)
#define COL_STO        C_RGB(110, 231, 183)
#define COL_ROW2       C_RGB(127, 187, 255)
#define COL_WARN       C_RGB(255, 180, 84)
#define COL_DANGER     C_RGB(255, 107, 129)
#define COL_CARD_TOP   C_RGB(18, 28, 47)
#define COL_CARD_BOT   C_RGB(13, 22, 38)
#define COL_CARD_LINE  C_RGB(32, 48, 74)
#define COL_TRACK      C_RGB(26, 39, 64)
#define COL_GRID       C_ARGB(12, 255, 255, 255)
#define COL_WHITE      C_RGB(255, 255, 255)

struct FmRenderer {
    FmLayout L;
    float scale;
    int px_w, px_h, stride;
    HDC dc;
    HBITMAP dib;
    void *bits;
    BYTE *base_pixels;
    GpBitmap *frame_bmp;
    BOOL base_ready;

    GpFontFamily *fam_ui;
    GpFontFamily *fam_num;
    GpFont *f_title, *f_sub, *f_sec, *f_micro, *f_small, *f_tiny;
    GpFont *f_hero, *f_ring;
    GpFont *f_net, *f_info, *f_info_unit, *f_name_num, *f_name_ui;
    GpFont *f_mem_used, *f_mem_total, *f_ring_label;
    GpFont *f_compact_label_ui, *f_compact_label_num, *f_compact_num, *f_compact_net;
    GpFont *f_drive, *f_vol_label, *f_vol_num, *f_vol_usage;
    GpStringFormat *fmt[3][2]; /* [align: 0 near 1 center 2 far][0 top, 1 middle] */
};

/* ------------------------------------------------------------------------- */
/* small utilities                                                            */
/* ------------------------------------------------------------------------- */
static double clampd(double v, double lo, double hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static DWORD with_alpha(DWORD c, int a)
{
    if (a < 0) a = 0;
    if (a > 255) a = 255;
    return (c & 0x00FFFFFFu) | ((DWORD)a << 24);
}

static DWORD lighten(DWORD c, int add)
{
    int r = (int)((c >> 16) & 0xFF) + add;
    int g = (int)((c >> 8) & 0xFF) + add;
    int b = (int)(c & 0xFF) + add;
    if (r > 255) r = 255;
    if (g > 255) g = 255;
    if (b > 255) b = 255;
    return C_RGB(r, g, b);
}

static DWORD heat_color(double pct, DWORD base)
{
    if (pct >= 90.0) return COL_DANGER;
    if (pct >= 80.0) return (base == COL_MEM) ? COL_MEM : COL_WARN;
    return base;
}

static DWORD row_accent(int i)
{
    if (i == 0) return COL_STO;
    if (i == 1) return COL_ROW2;
    return COL_GPU;
}

static BOOL is_ascii(const wchar_t *s)
{
    for (; *s; s++) if (*s > 0x7F) return FALSE;
    return TRUE;
}

static void fmt_speed(double bps, wchar_t *buf, size_t n)
{
    if (bps < 0.0 || !isfinite(bps)) bps = 0.0;
    if (bps < 1024.0) {
        swprintf(buf, n, L"%.0f B/s", bps);
    } else if (bps < 1024.0 * 1024.0) {
        double v = bps / 1024.0;
        if (v < 10.0) swprintf(buf, n, L"%.2f KB/s", v);
        else if (v < 100.0) swprintf(buf, n, L"%.1f KB/s", v);
        else swprintf(buf, n, L"%.0f KB/s", v);
    } else if (bps < 1024.0 * 1024.0 * 1024.0) {
        double v = bps / (1024.0 * 1024.0);
        if (v < 10.0) swprintf(buf, n, L"%.2f MB/s", v);
        else if (v < 100.0) swprintf(buf, n, L"%.1f MB/s", v);
        else swprintf(buf, n, L"%.0f MB/s", v);
    } else {
        swprintf(buf, n, L"%.2f GB/s", bps / (1024.0 * 1024.0 * 1024.0));
    }
}

static void fmt_speed_compact(double bps, wchar_t *buf, size_t n)
{
    if (bps < 0.0 || !isfinite(bps)) bps = 0.0;
    if (bps < 1024.0) {
        swprintf(buf, n, L"%.0fB/s", bps);
    } else if (bps < 1024.0 * 1024.0) {
        double v = bps / 1024.0;
        if (v < 10.0) swprintf(buf, n, L"%.1fK/s", v);
        else swprintf(buf, n, L"%.0fK/s", v);
    } else if (bps < 1024.0 * 1024.0 * 1024.0) {
        double v = bps / (1024.0 * 1024.0);
        if (v < 10.0) swprintf(buf, n, L"%.1fM/s", v);
        else swprintf(buf, n, L"%.0fM/s", v);
    } else {
        swprintf(buf, n, L"%.1fG/s", bps / (1024.0 * 1024.0 * 1024.0));
    }
}

static void fmt_volume_pair(unsigned long long used, unsigned long long total, wchar_t *buf, size_t n)
{
    const double GB = 1024.0 * 1024.0 * 1024.0;
    const double TB = GB * 1024.0;
    if (total <= 0) {
        wcsncpy(buf, L"—", n - 1);
        buf[n - 1] = 0;
        return;
    }
    if ((double)total >= TB) {
        double t = (double)total / TB;
        double u = (double)used / TB;
        if (t >= 10.0) swprintf(buf, n, L"%.1f / %.1f TB", u, t);
        else swprintf(buf, n, L"%.2f / %.2f TB", u, t);
    } else {
        double t = (double)total / GB;
        double u = (double)used / GB;
        if (t >= 100.0) swprintf(buf, n, L"%.1f / %.0f GB", u, t);
        else if (t >= 10.0) swprintf(buf, n, L"%.1f / %.1f GB", u, t);
        else swprintf(buf, n, L"%.2f / %.2f GB", u, t);
    }
}

static void fmt_uptime(unsigned long long ms, wchar_t *buf, size_t n)
{
    unsigned long long total_min = ms / 60000ULL;
    unsigned long long days = total_min / 1440ULL;
    unsigned long long hours = (total_min % 1440ULL) / 60ULL;
    unsigned long long mins = total_min % 60ULL;
    if (days > 0) swprintf(buf, n, L"已运行 %llu 天 %llu 小时", days, hours);
    else if (hours > 0) swprintf(buf, n, L"已运行 %llu 小时 %02llu 分", hours, mins);
    else swprintf(buf, n, L"已运行 %llu 分钟", mins);
}

/* ------------------------------------------------------------------------- */
/* GDI+ helpers                                                               */
/* ------------------------------------------------------------------------- */
static BOOL g_gdiplus_started = FALSE;
static ULONG_PTR g_gdiplus_token = 0;

static void ensure_gdiplus(void)
{
    if (g_gdiplus_started) return;
    GdiplusStartupInput input = {1, NULL, FALSE, FALSE};
    GdiplusStartup(&g_gdiplus_token, &input, NULL);
    g_gdiplus_started = TRUE;
}

static GpFontFamily *load_family(const wchar_t *a, const wchar_t *b, const wchar_t *c)
{
    GpFontFamily *fam = NULL;
    if (a && GdipCreateFontFamilyFromName(a, NULL, &fam) == Ok && fam) return fam;
    fam = NULL;
    if (b && GdipCreateFontFamilyFromName(b, NULL, &fam) == Ok && fam) return fam;
    fam = NULL;
    if (c && GdipCreateFontFamilyFromName(c, NULL, &fam) == Ok && fam) return fam;
    if (GdipGetGenericFontFamilySansSerif(&fam) == Ok) return fam;
    return NULL;
}

static GpFont *make_font(GpFontFamily *fam, REAL size, int style)
{
    GpFont *f = NULL;
    if (!fam) return NULL;
    GdipCreateFont(fam, size, style, UnitPixel, &f);
    return f;
}

static GpStringFormat *make_format(int align, int line_align)
{
    GpStringFormat *f = NULL;
    if (GdipCreateStringFormat(0, LANG_NEUTRAL, &f) != Ok) return NULL;
    GdipSetStringFormatFlags(f, StringFormatFlagsNoWrap | StringFormatFlagsMeasureTrailingSpaces);
    GdipSetStringFormatAlign(f, align);
    GdipSetStringFormatLineAlign(f, line_align);
    GdipSetStringFormatTrimming(f, StringTrimmingEllipsisCharacter);
    GdipSetStringFormatHotkeyPrefix(f, 0);
    return f;
}

static GpPath *path_round_rect(REAL x, REAL y, REAL w, REAL h, REAL r)
{
    if (r < 0.0f) r = 0.0f;
    if (r > w / 2.0f) r = w / 2.0f;
    if (r > h / 2.0f) r = h / 2.0f;
    if (w <= 0.0f) w = 0.01f;
    if (h <= 0.0f) h = 0.01f;
    GpPath *p = NULL;
    GdipCreatePath(FillModeWinding, &p);
    REAL d = 2.0f * r;
    GdipAddPathArc(p, x, y, d, d, 180.0f, 90.0f);
    GdipAddPathArc(p, x + w - d, y, d, d, 270.0f, 90.0f);
    GdipAddPathArc(p, x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    GdipAddPathArc(p, x, y + h - d, d, d, 90.0f, 90.0f);
    GdipClosePathFigure(p);
    return p;
}

static void fill_round(GpGraphics *g, REAL x, REAL y, REAL w, REAL h, REAL r, DWORD color)
{
    if (w <= 0.0f || h <= 0.0f) return;
    GpPath *p = path_round_rect(x, y, w, h, r);
    GpSolidFill *b = NULL;
    GdipCreateSolidFill(color, &b);
    GdipFillPath(g, (GpBrush *)b, p);
    GdipDeleteBrush((GpBrush *)b);
    GdipDeletePath(p);
}

static void fill_round_grad(GpGraphics *g, REAL x, REAL y, REAL w, REAL h, REAL r, DWORD top, DWORD bottom)
{
    if (w <= 0.0f || h <= 0.0f) return;
    GpPath *p = path_round_rect(x, y, w, h, r);
    GpLineGradient *b = NULL;
    RectF rc = {x, y, w, h};
    GdipCreateLineBrushFromRect(&rc, top, bottom, LinearGradientModeVertical, WrapModeTileFlipXY, &b);
    GdipFillPath(g, (GpBrush *)b, p);
    GdipDeleteBrush((GpBrush *)b);
    GdipDeletePath(p);
}

static void fill_round_grad_h(GpGraphics *g, REAL x, REAL y, REAL w, REAL h, REAL r, DWORD left, DWORD right)
{
    if (w <= 0.0f || h <= 0.0f) return;
    GpPath *p = path_round_rect(x, y, w, h, r);
    GpLineGradient *b = NULL;
    RectF rc = {x, y, w, h};
    GdipCreateLineBrushFromRect(&rc, left, right, LinearGradientModeHorizontal, WrapModeTileFlipXY, &b);
    GdipFillPath(g, (GpBrush *)b, p);
    GdipDeleteBrush((GpBrush *)b);
    GdipDeletePath(p);
}

static void stroke_round(GpGraphics *g, REAL x, REAL y, REAL w, REAL h, REAL r, DWORD color, REAL width)
{
    GpPath *p = path_round_rect(x, y, w, h, r);
    GpPen *pen = NULL;
    GdipCreatePen1(color, width, UnitPixel, &pen);
    GdipDrawPath(g, pen, p);
    GdipDeletePen(pen);
    GdipDeletePath(p);
}

static void fill_rect_grad(GpGraphics *g, REAL x, REAL y, REAL w, REAL h, DWORD top, DWORD bottom)
{
    GpLineGradient *b = NULL;
    RectF rc = {x, y, w, h};
    GdipCreateLineBrushFromRect(&rc, top, bottom, LinearGradientModeVertical, WrapModeTileFlipXY, &b);
    GdipFillRectangle(g, (GpBrush *)b, x, y, w, h);
    GdipDeleteBrush((GpBrush *)b);
}

static void fill_circle(GpGraphics *g, REAL cx, REAL cy, REAL r, DWORD color)
{
    if (r <= 0.0f) return;
    GpSolidFill *b = NULL;
    GdipCreateSolidFill(color, &b);
    GdipFillEllipse(g, (GpBrush *)b, cx - r, cy - r, 2.0f * r, 2.0f * r);
    GdipDeleteBrush((GpBrush *)b);
}

static void stroke_circle(GpGraphics *g, REAL cx, REAL cy, REAL r, REAL width, DWORD color)
{
    GpPen *pen = NULL;
    GdipCreatePen1(color, width, UnitPixel, &pen);
    GdipDrawEllipse(g, pen, cx - r, cy - r, 2.0f * r, 2.0f * r);
    GdipDeletePen(pen);
}

static void draw_line_round(GpGraphics *g, REAL x1, REAL y1, REAL x2, REAL y2, DWORD color, REAL width)
{
    GpPen *pen = NULL;
    GdipCreatePen1(color, width, UnitPixel, &pen);
    GdipSetPenLineCap197819(pen, LineCapRound, LineCapRound, DashCapFlat);
    GdipDrawLine(g, pen, x1, y1, x2, y2);
    GdipDeletePen(pen);
}

static void draw_arc_solid(GpGraphics *g, REAL cx, REAL cy, REAL r, REAL width, REAL start, REAL sweep, DWORD color)
{
    if (sweep <= 0.0f) return;
    GpPen *pen = NULL;
    GdipCreatePen1(color, width, UnitPixel, &pen);
    GdipSetPenLineCap197819(pen, LineCapRound, LineCapRound, DashCapFlat);
    GdipDrawArc(g, pen, cx - r, cy - r, 2.0f * r, 2.0f * r, start, sweep);
    GdipDeletePen(pen);
}

static void draw_arc_grad(GpGraphics *g, REAL cx, REAL cy, REAL r, REAL width, REAL start, REAL sweep, DWORD c1, DWORD c2)
{
    if (sweep <= 0.0f) return;
    RectF rc = {cx - r, cy - r, 2.0f * r, 2.0f * r};
    GpLineGradient *b = NULL;
    GdipCreateLineBrushFromRect(&rc, c1, c2, LinearGradientModeHorizontal, WrapModeTileFlipXY, &b);
    GpPen *pen = NULL;
    GdipCreatePen2((GpBrush *)b, width, UnitPixel, &pen);
    GdipSetPenLineCap197819(pen, LineCapRound, LineCapRound, DashCapFlat);
    GdipDrawArc(g, pen, cx - r, cy - r, 2.0f * r, 2.0f * r, start, sweep);
    GdipDeletePen(pen);
    GdipDeleteBrush((GpBrush *)b);
}

static void fill_radial_glow(GpGraphics *g, REAL cx, REAL cy, REAL rx, REAL ry, DWORD center, DWORD edge)
{
    GpPath *p = NULL;
    GdipCreatePath(FillModeWinding, &p);
    GdipAddPathEllipse(p, cx - rx, cy - ry, 2.0f * rx, 2.0f * ry);
    GpPathGradient *b = NULL;
    if (GdipCreatePathGradientFromPath(p, &b) == Ok) {
        GdipSetPathGradientCenterColor(b, center);
        PointF cpt = {cx, cy};
        GdipSetPathGradientCenterPoint(b, &cpt);
        ARGB surround[1] = {edge};
        INT count = 1;
        GdipSetPathGradientSurroundColorsWithCount(b, surround, &count);
        GdipFillPath(g, (GpBrush *)b, p);
        GdipDeleteBrush((GpBrush *)b);
    }
    GdipDeletePath(p);
}

/* text ------------------------------------------------------------------- */
static void text_draw(FmRenderer *r, GpGraphics *g, const wchar_t *s, REAL x, REAL y, REAL w, REAL h,
                      GpFont *font, DWORD color, int halign, BOOL vcenter)
{
    if (!font || !s || !s[0]) return;
    GpSolidFill *br = NULL;
    GdipCreateSolidFill(color, &br);
    RectF rc = {x, y, w, h};
    GdipDrawString(g, s, -1, font, &rc, r->fmt[halign][vcenter ? 1 : 0], (GpBrush *)br);
    GdipDeleteBrush((GpBrush *)br);
}

static REAL text_width(FmRenderer *r, GpGraphics *g, const wchar_t *s, GpFont *font)
{
    if (!font || !s || !s[0]) return 0.0f;
    RectF layout = {0.0f, 0.0f, 1600.0f, 300.0f};
    RectF bounds = {0, 0, 0, 0};
    INT chars = 0, lines = 0;
    GdipMeasureString(g, s, -1, font, &layout, r->fmt[0][0], &bounds, &chars, &lines);
    return bounds.Width;
}

static void draw_button_icon(FmRenderer *r, GpGraphics *g, FmRect b, int kind, BOOL hovered, BOOL compact)
{
    (void)r;
    if (hovered) {
        fill_round(g, b.x, b.y, b.w, b.h, 8.0f, C_ARGB(26, 255, 255, 255));
        stroke_round(g, b.x + 0.5f, b.y + 0.5f, b.w - 1.0f, b.h - 1.0f, 7.5f, C_ARGB(22, 255, 255, 255), 1.0f);
    }
    REAL cx = b.x + b.w * 0.5f, cy = b.y + b.h * 0.5f;
    DWORD col = hovered ? COL_TEXT : COL_MUTED;
    if (kind == 1) {
        draw_line_round(g, cx - 4.8f, cy, cx + 4.8f, cy, col, 1.6f);
        if (compact) draw_line_round(g, cx, cy - 4.8f, cx, cy + 4.8f, col, 1.6f);
    } else {
        draw_line_round(g, cx - 4.2f, cy - 4.2f, cx + 4.2f, cy + 4.2f, col, 1.6f);
        draw_line_round(g, cx + 4.2f, cy - 4.2f, cx - 4.2f, cy + 4.2f, col, 1.6f);
    }
}

/* ------------------------------------------------------------------------- */
/* charts                                                                     */
/* ------------------------------------------------------------------------- */
typedef struct { REAL x, y; } FmPt;

static GpPath *build_smooth_line(const FmPt *pts, int n, REAL ymin, REAL ymax)
{
    GpPath *p = NULL;
    GdipCreatePath(FillModeWinding, &p);
    if (n <= 0) return p;
    if (n == 1) {
        GdipAddPathLine(p, pts[0].x - 0.05f, pts[0].y, pts[0].x + 0.05f, pts[0].y);
        return p;
    }
    for (int i = 0; i < n - 1; i++) {
        FmPt prev = (i > 0) ? pts[i - 1] : pts[i];
        FmPt a = pts[i];
        FmPt b = pts[i + 1];
        FmPt next = (i + 2 < n) ? pts[i + 2] : pts[i + 1];
        REAL c1x = a.x + (b.x - prev.x) / 6.0f;
        REAL c1y = a.y + (b.y - prev.y) / 6.0f;
        REAL c2x = b.x - (next.x - a.x) / 6.0f;
        REAL c2y = b.y - (next.y - a.y) / 6.0f;
        if (c1y < ymin) c1y = ymin;
        if (c1y > ymax) c1y = ymax;
        if (c2y < ymin) c2y = ymin;
        if (c2y > ymax) c2y = ymax;
        if (c1x < a.x) c1x = a.x;
        if (c1x > b.x) c1x = b.x;
        if (c2x < a.x) c2x = a.x;
        if (c2x > b.x) c2x = b.x;
        GdipAddPathBezier(p, a.x, a.y, c1x, c1y, c2x, c2y, b.x, b.y);
    }
    return p;
}

static GpPath *build_smooth_area(const FmPt *pts, int n, REAL base_y, REAL ymin, REAL ymax)
{
    GpPath *p = NULL;
    GdipCreatePath(FillModeWinding, &p);
    if (n <= 0) return p;
    GdipAddPathLine(p, pts[0].x, base_y, pts[0].x, pts[0].y);
    if (n == 1) {
        GdipAddPathLine(p, pts[0].x, pts[0].y, pts[0].x, pts[0].y);
    }
    for (int i = 0; i < n - 1; i++) {
        FmPt prev = (i > 0) ? pts[i - 1] : pts[i];
        FmPt a = pts[i];
        FmPt b = pts[i + 1];
        FmPt next = (i + 2 < n) ? pts[i + 2] : pts[i + 1];
        REAL c1x = a.x + (b.x - prev.x) / 6.0f;
        REAL c1y = a.y + (b.y - prev.y) / 6.0f;
        REAL c2x = b.x - (next.x - a.x) / 6.0f;
        REAL c2y = b.y - (next.y - a.y) / 6.0f;
        if (c1y < ymin) c1y = ymin;
        if (c1y > ymax) c1y = ymax;
        if (c2y < ymin) c2y = ymin;
        if (c2y > ymax) c2y = ymax;
        if (c1x < a.x) c1x = a.x;
        if (c1x > b.x) c1x = b.x;
        if (c2x < a.x) c2x = a.x;
        if (c2x > b.x) c2x = b.x;
        GdipAddPathBezier(p, a.x, a.y, c1x, c1y, c2x, c2y, b.x, b.y);
    }
    GdipAddPathLine(p, pts[n - 1].x, pts[n - 1].y, pts[n - 1].x, base_y);
    GdipClosePathFigure(p);
    return p;
}

/* Build point list (returns count used, 1..FM_HIST_LEN) */
static int chart_points(FmRect rc, const float *vals, int n, double vmax, FmPt *pts)
{
    REAL x0 = rc.x + 1.5f;
    REAL x1 = rc.x + rc.w - 2.5f;
    REAL bottom = rc.y + rc.h - 1.5f;
    REAL top = rc.y + 4.0f;
    REAL usable = bottom - top;
    if (vmax < 1e-9) vmax = 1.0;
    if (n <= 0) return 0;
    if (n == 1) {
        double v = clampd(vals[0] / vmax, 0.0, 1.0);
        REAL y = bottom - (REAL)v * usable;
        pts[0].x = x0; pts[0].y = y;
        pts[1].x = x1; pts[1].y = y;
        return 2;
    }
    if (n > FM_HIST_LEN) n = FM_HIST_LEN;
    for (int i = 0; i < n; i++) {
        double v = clampd(vals[i] / vmax, 0.0, 1.0);
        pts[i].x = x0 + (x1 - x0) * (REAL)i / (REAL)(n - 1);
        pts[i].y = bottom - (REAL)v * usable;
    }
    return n;
}

static void chart_fill(FmRenderer *r, GpGraphics *g, FmRect rc, const FmPt *pts, int n, DWORD c_top, DWORD c_bottom)
{
    REAL base_y = rc.y + rc.h - 1.5f;
    REAL ymin = rc.y + 2.0f, ymax = base_y;
    GpPath *p = build_smooth_area(pts, n, base_y, ymin, ymax);
    RectF gr = {rc.x, rc.y, rc.w, rc.h};
    GpLineGradient *b = NULL;
    GdipCreateLineBrushFromRect(&gr, c_top, c_bottom, LinearGradientModeVertical, WrapModeTileFlipXY, &b);
    GdipFillPath(g, (GpBrush *)b, p);
    GdipDeleteBrush((GpBrush *)b);
    GdipDeletePath(p);
    (void)r;
}

static void chart_line(FmRenderer *r, GpGraphics *g, FmRect rc, const FmPt *pts, int n, DWORD c1, DWORD c2, REAL width, BOOL glow)
{
    REAL ymin = rc.y + 2.0f, ymax = rc.y + rc.h - 1.5f;
    GpPath *p = build_smooth_line(pts, n, ymin, ymax);
    if (glow) {
        GpPen *gp = NULL;
        GdipCreatePen1(with_alpha(c1, 30), width + 3.4f, UnitPixel, &gp);
        GdipSetPenLineCap197819(gp, LineCapRound, LineCapRound, DashCapFlat);
        GdipSetPenLineJoin(gp, LineJoinRound);
        GdipDrawPath(g, gp, p);
        GdipDeletePen(gp);
    }
    RectF gr = {rc.x, rc.y, rc.w, rc.h};
    GpLineGradient *b = NULL;
    GdipCreateLineBrushFromRect(&gr, c1, c2, LinearGradientModeHorizontal, WrapModeTileFlipXY, &b);
    GpPen *pen = NULL;
    GdipCreatePen2((GpBrush *)b, width, UnitPixel, &pen);
    GdipSetPenLineCap197819(pen, LineCapRound, LineCapRound, DashCapFlat);
    GdipSetPenLineJoin(pen, LineJoinRound);
    GdipDrawPath(g, pen, p);
    GdipDeletePen(pen);
    GdipDeleteBrush((GpBrush *)b);
    GdipDeletePath(p);
    (void)r;

    if (n > 0) {
        FmPt last = pts[n - 1];
        fill_circle(g, last.x, last.y, 6.4f, with_alpha(c1, 28));
        fill_circle(g, last.x, last.y, 2.6f, c1);
        fill_circle(g, last.x, last.y, 1.15f, COL_WHITE);
    }
}

static double hist_max(const float *arr, int n)
{
    double m = 0.0;
    for (int i = 0; i < n; i++) if ((double)arr[i] > m) m = arr[i];
    return m;
}

/* ------------------------------------------------------------------------- */
/* shared components                                                          */
/* ------------------------------------------------------------------------- */
static void draw_panel_background(GpGraphics *g, REAL W, REAL H)
{
    for (int i = 7; i >= 1; i--) {
        REAL e = (REAL)i * 1.0f;
        fill_round(g, -e, -e + 1.8f, W + 2.0f * e, H + 2.0f * e, 20.0f + e, C_ARGB(5, 0, 0, 0));
    }

    GpPath *panel = path_round_rect(0.0f, 0.0f, W, H, 20.0f);
    GdipSetClipPath(g, panel, CombineModeReplace);
    fill_rect_grad(g, 0.0f, 0.0f, W, H, C_RGB(13, 22, 39), C_RGB(7, 12, 23));
    fill_radial_glow(g, 12.0f, -12.0f, 300.0f, 195.0f, C_ARGB(38, 66, 205, 222), C_ARGB(0, 66, 205, 222));
    fill_radial_glow(g, W - 4.0f, 104.0f, 235.0f, 250.0f, C_ARGB(34, 128, 110, 255), C_ARGB(0, 128, 110, 255));
    fill_radial_glow(g, 4.0f, H + 14.0f, 280.0f, 180.0f, C_ARGB(16, 80, 170, 255), C_ARGB(0, 80, 170, 255));
    GdipResetClip(g);
    GdipDeletePath(panel);

    stroke_round(g, 0.5f, 0.5f, W - 1.0f, H - 1.0f, 19.5f, C_ARGB(210, 38, 56, 86), 1.0f);
}

static void draw_logo(GpGraphics *g, REAL x, REAL y, REAL s)
{
    fill_round_grad(g, x, y, s, s, s * 0.30f, C_RGB(23, 42, 62), C_RGB(15, 27, 48));
    stroke_round(g, x + 0.5f, y + 0.5f, s - 1.0f, s - 1.0f, s * 0.30f - 0.5f, C_ARGB(120, 110, 224, 236), 1.0f);

    static const float nx[] = {0.20f, 0.34f, 0.43f, 0.55f, 0.64f, 0.72f, 0.82f};
    static const float ny[] = {0.55f, 0.55f, 0.29f, 0.73f, 0.43f, 0.55f, 0.55f};
    FmPt pts[7];
    for (int i = 0; i < 7; i++) {
        pts[i].x = x + nx[i] * s;
        pts[i].y = y + ny[i] * s;
    }
    /* pulse glow */
    GpPen *gp = NULL;
    GdipCreatePen1(C_ARGB(34, 110, 220, 240), s * 0.20f, UnitPixel, &gp);
    GdipSetPenLineCap197819(gp, LineCapRound, LineCapRound, DashCapFlat);
    GdipSetPenLineJoin(gp, LineJoinRound);
    GdipDrawLines(g, gp, (const PointF *)pts, 7);
    GdipDeletePen(gp);

    RectF gr = {x, y, s, s};
    GpLineGradient *b = NULL;
    GdipCreateLineBrushFromRect(&gr, COL_CPU, COL_GPU, LinearGradientModeForwardDiagonal, WrapModeTileFlipXY, &b);
    GpPen *pen = NULL;
    GdipCreatePen2((GpBrush *)b, s * 0.074f, UnitPixel, &pen);
    GdipSetPenLineCap197819(pen, LineCapRound, LineCapRound, DashCapFlat);
    GdipSetPenLineJoin(pen, LineJoinRound);
    GdipDrawLines(g, pen, (const PointF *)pts, 7);
    GdipDeletePen(pen);
    GdipDeleteBrush((GpBrush *)b);
}

static void draw_card_base(GpGraphics *g, REAL x, REAL y, REAL w, REAL h)
{
    fill_round_grad(g, x, y, w, h, 18.0f, COL_CARD_TOP, COL_CARD_BOT);
    stroke_round(g, x + 0.5f, y + 0.5f, w - 1.0f, h - 1.0f, 17.5f, COL_CARD_LINE, 1.0f);
    /* faint top highlight */
    fill_round(g, x + 18.0f, y + 0.6f, w - 36.0f, 1.0f, 0.5f, C_ARGB(18, 255, 255, 255));
}

static void draw_card_title(FmRenderer *r, GpGraphics *g, REAL x, REAL cy, const wchar_t *title,
                            const wchar_t *micro, DWORD accent)
{
    fill_round(g, x, cy - 5.5f, 3.0f, 11.0f, 1.5f, accent);
    text_draw(r, g, title, x + 8.5f, cy - 10.0f, 90.0f, 20.0f, r->f_sec, COL_TEXT, 0, TRUE);
    REAL tw = text_width(r, g, title, r->f_sec);
    text_draw(r, g, micro, x + 8.5f + tw + 6.0f, cy - 8.0f, 90.0f, 16.0f, r->f_micro, COL_FAINT, 0, TRUE);
}

static void draw_ring_track(GpGraphics *g, REAL cx, REAL cy, REAL r, REAL th)
{
    stroke_circle(g, cx, cy, r, th, COL_TRACK);
}

static void draw_ring_arc(GpGraphics *g, REAL cx, REAL cy, REAL r, REAL th, double pct, DWORD c1, DWORD c2)
{
    pct = clampd(pct, 0.0, 100.0);
    if (pct < 0.15) return;
    REAL sweep = (REAL)(pct * 3.6);
    if (sweep > 359.9f) sweep = 359.9f;
    draw_arc_solid(g, cx, cy, r, th + 4.6f, -90.0f, sweep, with_alpha(c1, 22));
    draw_arc_grad(g, cx, cy, r, th, -90.0f, sweep, c1, c2);
}

static void draw_ring_value(FmRenderer *r, GpGraphics *g, REAL cx, REAL cy, double pct, GpFont *font)
{
    pct = clampd(pct, 0.0, 100.0);
    wchar_t num[16];
    swprintf(num, 16, L"%.0f%%", pct);
    text_draw(r, g, num, cx - 56.0f, cy - 32.0f, 112.0f, 64.0f, font, COL_TEXT, 1, TRUE);
}

static void draw_progress(FmRenderer *r, GpGraphics *g, REAL x, REAL y, REAL w, REAL h, double pct,
                          DWORD c1, DWORD c2, BOOL track)
{
    (void)r;
    if (track) fill_round(g, x, y, w, h, h * 0.5f, COL_TRACK);
    pct = clampd(pct, 0.0, 100.0);
    if (pct <= 0.0) return;
    REAL fw = (REAL)(pct / 100.0) * w;
    REAL minw = h;
    if (fw < minw) fw = minw;
    if (fw > w) fw = w;
    fill_round_grad_h(g, x, y, fw, h, h * 0.5f, c1, c2);
}

static void draw_cpu_card_base(FmRenderer *r, GpGraphics *g)
{
    draw_card_base(g, 14.0f, 64.0f, 392.0f, 174.0f);
    draw_card_title(r, g, 30.0f, 82.5f, L"处理器", L"CPU", COL_CPU);

    draw_ring_track(g, 82.0f, 153.0f, 45.0f, 7.5f);
    stroke_circle(g, 82.0f, 153.0f, 54.0f, 0.9f, C_ARGB(22, 255, 255, 255));
    /* tick marks around the gauge */
    for (int i = 0; i < 60; i++) {
        double ang = (-90.0 + i * 6.0) * PI_F / 180.0;
        REAL r1 = 54.0f, r2 = (i % 5 == 0) ? 57.5f : 56.0f;
        REAL sx = 82.0f + (REAL)cos(ang) * r1, sy = 153.0f + (REAL)sin(ang) * r1;
        REAL ex = 82.0f + (REAL)cos(ang) * r2, ey = 153.0f + (REAL)sin(ang) * r2;
        GpPen *pen = NULL;
        GdipCreatePen1(i % 5 == 0 ? C_ARGB(58, 255, 255, 255) : C_ARGB(26, 255, 255, 255), 1.0f, UnitPixel, &pen);
        GdipDrawLine(g, pen, sx, sy, ex, ey);
        GdipDeletePen(pen);
    }
    text_draw(r, g, L"CPU LOAD", 32.0f, 214.0f, 100.0f, 14.0f, r->f_micro, COL_FAINT, 1, TRUE);

    /* chart grid */
    for (int i = 0; i < 3; i++) {
        REAL y = 130.0f + (REAL)i * 27.5f;
        if (i == 2) y = 186.0f;
        fill_round(g, 148.0f, y, 242.0f, 1.0f, 0.5f, COL_GRID);
    }

    /* core labels */
    text_draw(r, g, L"线程", 148.0f, 197.0f, 30.0f, 22.0f, r->f_ring_label, COL_MUTED, 0, TRUE);

    /* GPU + memory cards */
    draw_card_base(g, 14.0f, 248.0f, 190.0f, 138.0f);
    draw_card_title(r, g, 28.0f, 266.0f, L"显卡", L"GPU", COL_GPU);
    draw_ring_track(g, 52.0f, 326.0f, 26.0f, 5.5f);
    stroke_circle(g, 52.0f, 326.0f, 33.0f, 0.8f, C_ARGB(18, 255, 255, 255));

    draw_card_base(g, 216.0f, 248.0f, 190.0f, 138.0f);
    draw_card_title(r, g, 230.0f, 266.0f, L"内存", L"RAM", COL_MEM);
    draw_ring_track(g, 254.0f, 326.0f, 26.0f, 5.5f);
    stroke_circle(g, 254.0f, 326.0f, 33.0f, 0.8f, C_ARGB(18, 255, 255, 255));

    /* network card */
    draw_card_base(g, 14.0f, 396.0f, 392.0f, 142.0f);
    draw_card_title(r, g, 30.0f, 413.0f, L"网络", L"NETWORK", COL_NET);
    /* download / upload badges */
    {
        REAL xs[2] = {37.0f, 223.0f};
        BOOL down[2] = {TRUE, FALSE};
        DWORD cols[2] = {COL_DOWN, COL_UP};
        const wchar_t *lbl[2] = {L"下载", L"上传"};
        for (int k = 0; k < 2; k++) {
            REAL cx = xs[k], cy = 435.0f;
            DWORD col = cols[k];
            fill_circle(g, cx, cy, 7.5f, with_alpha(col, 26));
            stroke_circle(g, cx, cy, 7.5f, 1.0f, with_alpha(col, 86));
            if (down[k]) {
                draw_line_round(g, cx, cy - 4.0f, cx, cy + 3.8f, col, 1.5f);
                draw_line_round(g, cx - 3.0f, cy + 0.8f, cx, cy + 3.8f, col, 1.5f);
                draw_line_round(g, cx + 3.0f, cy + 0.8f, cx, cy + 3.8f, col, 1.5f);
            } else {
                draw_line_round(g, cx, cy + 4.0f, cx, cy - 3.8f, col, 1.5f);
                draw_line_round(g, cx - 3.0f, cy - 0.8f, cx, cy - 3.8f, col, 1.5f);
                draw_line_round(g, cx + 3.0f, cy - 0.8f, cx, cy - 3.8f, col, 1.5f);
            }
            text_draw(r, g, lbl[k], cx + 12.0f, cy - 8.0f, 60.0f, 16.0f, r->f_small, COL_TEXT2, 0, TRUE);
        }
    }
    fill_round(g, 30.0f, 485.0f, 360.0f, 1.0f, 0.5f, COL_GRID);
    fill_round(g, 30.0f, 504.5f, 360.0f, 1.0f, 0.5f, COL_GRID);
    fill_round(g, 30.0f, 524.0f, 360.0f, 1.0f, 0.5f, COL_GRID);

    /* storage card */
    REAL sh = 48.0f + 42.0f * (REAL)r->L.vol_rows;
    draw_card_base(g, 14.0f, 548.0f, 392.0f, sh);
    draw_card_title(r, g, 30.0f, 565.0f, L"存储", L"STORAGE", COL_STO);
    for (int i = 0; i < r->L.vol_rows; i++) {
        REAL ry = 584.0f + (REAL)i * 42.0f;
        DWORD col = row_accent(i);
        fill_round(g, 30.0f, ry + 3.0f, 24.0f, 24.0f, 7.0f, with_alpha(col, 24));
        stroke_round(g, 30.5f, ry + 3.5f, 23.0f, 23.0f, 6.5f, with_alpha(col, 80), 1.0f);
        fill_round(g, 64.0f, ry + 26.0f, 326.0f, 6.0f, 3.0f, COL_TRACK);
    }
}

static void draw_compact_base(FmRenderer *r, GpGraphics *g)
{
    const FmLayout *L = &r->L;
    draw_logo(g, 16.0f, 21.0f, 30.0f);

    /* separators */
    fill_round(g, 115.0f, 22.0f, 1.0f, 28.0f, 0.5f, C_ARGB(34, 255, 255, 255));
    fill_round(g, 185.0f, 22.0f, 1.0f, 28.0f, 0.5f, C_ARGB(34, 255, 255, 255));
    fill_round(g, 253.0f, 22.0f, 1.0f, 28.0f, 0.5f, C_ARGB(34, 255, 255, 255));

    text_draw(r, g, L"CPU", 60.0f, 15.0f, 50.0f, 12.0f, r->f_compact_label_num, COL_MUTED, 0, TRUE);
    text_draw(r, g, L"GPU", 128.0f, 15.0f, 50.0f, 12.0f, r->f_compact_label_num, COL_MUTED, 0, TRUE);
    text_draw(r, g, L"内存", 198.0f, 15.0f, 50.0f, 12.0f, r->f_compact_label_ui, COL_MUTED, 0, TRUE);
    text_draw(r, g, L"网络", 266.0f, 15.0f, 50.0f, 12.0f, r->f_compact_label_ui, COL_MUTED, 0, TRUE);

    draw_button_icon(r, g, L->btn_mode, 1, FALSE, TRUE);
    draw_button_icon(r, g, L->btn_close, 2, FALSE, TRUE);
}

/* ------------------------------------------------------------------------- */
/* dynamic: full                                                              */
/* ------------------------------------------------------------------------- */
static void draw_cpu_dynamic(FmRenderer *r, GpGraphics *g, const FmSnapshot *s)
{
    DWORD ccpu = heat_color(s->cpu_total, COL_CPU);
    draw_ring_arc(g, 82.0f, 153.0f, 45.0f, 7.5f, s->cpu_total, ccpu, heat_color(s->cpu_total, COL_CPU2));
    draw_ring_value(r, g, 82.0f, 153.0f, s->cpu_total, r->f_hero);

    /* CPU model name (top right of the card) */
    text_draw(r, g, s->cpu_name, 190.0f, 74.5f, 200.0f, 16.0f, r->f_micro, COL_MUTED, 2, TRUE);

    /* frequency */
    wchar_t fnum[16];
    const wchar_t *funit;
    if (s->cpu_mhz >= 1000.0) {
        swprintf(fnum, 16, L"%.2f", s->cpu_mhz / 1000.0);
        funit = L"GHz";
    } else {
        swprintf(fnum, 16, L"%.0f", s->cpu_mhz);
        funit = L"MHz";
    }
    REAL fw = text_width(r, g, fnum, r->f_info);
    text_draw(r, g, fnum, 148.0f, 101.0f, fw + 16.0f, 24.0f, r->f_info, COL_TEXT, 0, TRUE);
    text_draw(r, g, funit, 148.0f + fw + 1.5f, 102.5f, 40.0f, 24.0f, r->f_info_unit, COL_MUTED, 0, TRUE);

    wchar_t cores[64];
    swprintf(cores, 64, L"%d 核 · %d 线程", s->cpu_core_count, s->cpu_thread_count);
    text_draw(r, g, cores, 250.0f, 102.0f, 140.0f, 22.0f, r->f_small, COL_MUTED, 2, TRUE);

    /* CPU history chart */
    FmRect crc = {148.0f, 128.0f, 242.0f, 58.0f};
    int n = s->hist_count;
    if (n > FM_HIST_LEN) n = FM_HIST_LEN;
    const float *vals = s->hist_cpu + (FM_HIST_LEN - n);
    double mx = hist_max(vals, n);
    double vmax = mx * 1.25;
    if (vmax < 25.0) vmax = 25.0;
    if (vmax > 100.0) vmax = 100.0;
    FmPt pts[FM_HIST_LEN];
    int pn = chart_points(crc, vals, n, vmax, pts);
    if (pn > 0) {
        chart_fill(r, g, crc, pts, pn, C_ARGB(64, 95, 227, 230), C_ARGB(0, 95, 227, 230));
        chart_line(r, g, crc, pts, pn, ccpu, ccpu == COL_CPU ? COL_CPU2 : ccpu, 1.8f, TRUE);
    }

    /* per-thread bars */
    int tn = s->cpu_sampled_cores;
    if (tn > FM_MAX_CORES) tn = FM_MAX_CORES;
    if (tn > 0) {
        REAL x0 = 184.0f, avail = 206.0f, bottom = 219.0f, top = 197.0f;
        REAL gap = tn <= 24 ? 2.2f : 1.3f;
        REAL bw = (avail - gap * (REAL)(tn - 1)) / (REAL)tn;
        if (bw > 10.0f) {
            avail = 10.0f * (REAL)tn + gap * (REAL)(tn - 1);
            bw = 10.0f;
        }
        if (bw < 1.1f) bw = 1.1f;
        REAL radius = bw * 0.5f > 2.2f ? 2.2f : bw * 0.5f;
        for (int i = 0; i < tn; i++) {
            REAL x = x0 + (REAL)i * (bw + gap);
            fill_round(g, x, top, bw, bottom - top, radius, COL_TRACK);
            double p = clampd(s->cpu_cores[i], 0.0, 100.0);
            REAL fh = (REAL)(p / 100.0) * (bottom - top);
            if (fh < 2.4f) fh = 2.4f;
            fill_round(g, x, bottom - fh, bw, fh, radius, heat_color(p, COL_CPU));
        }
    }
}

static void draw_gpu_dynamic(FmRenderer *r, GpGraphics *g, const FmSnapshot *s)
{
    DWORD cgpu = heat_color(s->gpu.util, COL_GPU);
    draw_ring_arc(g, 52.0f, 326.0f, 26.0f, 5.5f, s->gpu.util, cgpu, heat_color(s->gpu.util, COL_GPU2));
    draw_ring_value(r, g, 52.0f, 326.0f, s->gpu.util, r->f_ring);

    const wchar_t *name = (s->gpu.present && s->gpu.name[0]) ? s->gpu.name : L"未检测到显卡";
    GpFont *nf = is_ascii(name) ? r->f_name_num : r->f_name_ui;
    text_draw(r, g, name, 92.0f, 282.0f, 98.0f, 18.0f, nf, s->gpu.present ? COL_TEXT : COL_MUTED, 0, TRUE);

    wchar_t line[64];
    if (s->gpu.has_mem && s->gpu.mem_total > 0) {
        swprintf(line, 64, L"显存 %.1f/%.1f GB", s->gpu.mem_used / 1073741824.0, s->gpu.mem_total / 1073741824.0);
        text_draw(r, g, line, 92.0f, 306.0f, 98.0f, 16.0f, r->f_small, COL_TEXT2, 0, TRUE);
        double mp = clampd(100.0 * (double)s->gpu.mem_used / (double)s->gpu.mem_total, 0.0, 100.0);
        DWORD cmem_bar = heat_color(mp, COL_GPU);
        draw_progress(r, g, 92.0f, 329.0f, 98.0f, 5.5f, mp, cmem_bar, heat_color(mp, COL_GPU2), TRUE);
        swprintf(line, 64, L"显存占用 %.0f%%", mp);
        text_draw(r, g, line, 92.0f, 344.0f, 98.0f, 16.0f, r->f_small, lighten(cmem_bar, 34), 0, TRUE);
    } else {
        text_draw(r, g, L"显存 —", 92.0f, 306.0f, 98.0f, 16.0f, r->f_small, COL_MUTED, 0, TRUE);
        fill_round(g, 92.0f, 329.0f, 98.0f, 5.5f, 2.75f, COL_TRACK);
        text_draw(r, g, L"显存占用 —", 92.0f, 344.0f, 98.0f, 16.0f, r->f_small, COL_FAINT, 0, TRUE);
    }
}

static void draw_mem_dynamic(FmRenderer *r, GpGraphics *g, const FmSnapshot *s)
{
    DWORD cmem = heat_color(s->mem_percent, COL_MEM);
    draw_ring_arc(g, 254.0f, 326.0f, 26.0f, 5.5f, s->mem_percent, cmem, heat_color(s->mem_percent, COL_MEM2));
    draw_ring_value(r, g, 254.0f, 326.0f, s->mem_percent, r->f_ring);

    wchar_t used[24], total_part[32], avail[48];
    swprintf(used, 24, L"%.1f", s->mem_used / 1073741824.0);
    swprintf(total_part, 32, L"/ %.1f GB", s->mem_total / 1073741824.0);
    REAL uw = text_width(r, g, used, r->f_mem_used);
    text_draw(r, g, used, 294.0f, 281.0f, uw + 20.0f, 22.0f, r->f_mem_used, COL_TEXT, 0, TRUE);
    text_draw(r, g, total_part, 294.0f + uw + 1.0f, 283.0f, 80.0f, 22.0f, r->f_mem_total, COL_MUTED, 0, TRUE);

    swprintf(avail, 48, L"可用 %.1f GB", s->mem_avail / 1073741824.0);
    text_draw(r, g, avail, 294.0f, 306.0f, 98.0f, 16.0f, r->f_small, COL_TEXT2, 0, TRUE);

    draw_progress(r, g, 294.0f, 329.0f, 98.0f, 5.5f, s->mem_percent, cmem, heat_color(s->mem_percent, COL_MEM2), TRUE);
    wchar_t line[48];
    swprintf(line, 48, L"已用 %.0f%%", s->mem_percent);
    text_draw(r, g, line, 294.0f, 344.0f, 98.0f, 16.0f, r->f_small, lighten(cmem, 34), 0, TRUE);
}

static void draw_net_dynamic(FmRenderer *r, GpGraphics *g, const FmSnapshot *s)
{
    const wchar_t *nm = s->net_name[0] ? s->net_name : L"未连接";
    text_draw(r, g, nm, 260.0f, 405.5f, 130.0f, 16.0f, r->f_small, COL_MUTED, 2, TRUE);

    wchar_t buf[48];
    if (s->net_ok) fmt_speed(s->net_down, buf, 48);
    else wcsncpy(buf, L"0 B/s", 48);
    text_draw(r, g, buf, 30.0f, 446.0f, 180.0f, 28.0f, r->f_net, COL_DOWN_TXT, 0, TRUE);

    if (s->net_ok) fmt_speed(s->net_up, buf, 48);
    else wcsncpy(buf, L"0 B/s", 48);
    text_draw(r, g, buf, 216.0f, 446.0f, 180.0f, 28.0f, r->f_net, COL_UP_TXT, 0, TRUE);

    FmRect crc = {30.0f, 484.0f, 360.0f, 40.0f};
    int n = s->hist_count;
    if (n > FM_HIST_LEN) n = FM_HIST_LEN;
    const float *dv = s->hist_down + (FM_HIST_LEN - n);
    const float *uv = s->hist_up + (FM_HIST_LEN - n);
    double mx = hist_max(dv, n);
    double m2 = hist_max(uv, n);
    if (m2 > mx) mx = m2;
    double vmax = mx * 1.25;
    if (vmax < 16.0 * 1024.0) vmax = 16.0 * 1024.0;

    FmPt dpts[FM_HIST_LEN], upts[FM_HIST_LEN];
    int dn = chart_points(crc, dv, n, vmax, dpts);
    int un = chart_points(crc, uv, n, vmax, upts);
    if (dn > 0) chart_fill(r, g, crc, dpts, dn, C_ARGB(54, 99, 217, 245), C_ARGB(0, 99, 217, 245));
    if (un > 0) chart_fill(r, g, crc, upts, un, C_ARGB(38, 255, 127, 174), C_ARGB(0, 255, 127, 174));
    if (dn > 0) chart_line(r, g, crc, dpts, dn, COL_DOWN, COL_NET, 1.7f, TRUE);
    if (un > 0) chart_line(r, g, crc, upts, un, COL_UP, C_RGB(255, 156, 148), 1.6f, TRUE);
}

static void draw_storage_dynamic(FmRenderer *r, GpGraphics *g, const FmSnapshot *s)
{
    if (s->disk_ok) {
        wchar_t a[48], b[48], line[128];
        fmt_speed(s->disk_read, a, 48);
        fmt_speed(s->disk_write, b, 48);
        swprintf(line, 128, L"读 %ls · 写 %ls", a, b);
        text_draw(r, g, line, 210.0f, 557.0f, 180.0f, 16.0f, r->f_small, COL_MUTED, 2, TRUE);
    }

    int rows = r->L.vol_rows;
    int count = s->volume_count;
    if (count > rows) count = rows;
    if (count == 0) {
        text_draw(r, g, L"未检测到固定磁盘", 64.0f, 587.0f, 200.0f, 16.0f, r->f_small, COL_FAINT, 0, TRUE);
    }
    for (int i = 0; i < count; i++) {
        const FmVolume *v = &s->volumes[i];
        REAL ry = 584.0f + (REAL)i * 42.0f;
        DWORD base = row_accent(i);
        double pct = v->total ? 100.0 * (double)v->used / (double)v->total : 0.0;
        pct = clampd(pct, 0.0, 100.0);
        DWORD barcol = pct >= 92.0 ? COL_DANGER : (pct >= 85.0 ? COL_WARN : base);

        wchar_t drive[4];
        swprintf(drive, 4, L"%c:", v->letter);
        text_draw(r, g, drive, 30.0f, ry + 3.0f, 24.0f, 24.0f, r->f_drive, lighten(base, 36), 1, TRUE);

        text_draw(r, g, v->label, 64.0f, ry + 2.0f, 128.0f, 17.0f, r->f_vol_label, COL_TEXT, 0, TRUE);

        wchar_t pctTxt[16];
        swprintf(pctTxt, 16, L"%.0f%%", pct);
        REAL pw = text_width(r, g, pctTxt, r->f_vol_num);
        text_draw(r, g, pctTxt, 390.0f - pw - 14.0f, ry + 2.0f, pw + 16.0f, 17.0f, r->f_vol_num, lighten(barcol, 30), 2, TRUE);

        wchar_t pair[64];
        fmt_volume_pair(v->used, v->total, pair, 64);
        REAL pw_actual = text_width(r, g, pctTxt, r->f_vol_num);
        REAL pair_right = 390.0f - pw_actual - 8.0f;
        text_draw(r, g, pair, 200.0f, ry + 2.0f, pair_right - 200.0f, 17.0f, r->f_vol_usage, COL_TEXT2, 2, TRUE);

        draw_progress(r, g, 64.0f, ry + 26.0f, 326.0f, 6.0f, pct, barcol, lighten(barcol, 45), FALSE);
    }
}

static void draw_footer_dynamic(FmRenderer *r, GpGraphics *g, const FmSnapshot *s)
{
    REAL H = r->L.h;
    REAL cy = H - 18.0f;
    fill_circle(g, 20.0f, cy, 2.4f, C_ARGB(210, 110, 231, 183));
    fill_circle(g, 20.0f, cy, 1.0f, C_RGB(230, 255, 246));

    wchar_t up[96];
    fmt_uptime(s->uptime_ms, up, 96);
    text_draw(r, g, up, 27.0f, cy - 9.0f, 190.0f, 18.0f, r->f_tiny, COL_MUTED, 0, TRUE);

    wchar_t self[128];
    swprintf(self, 128, L"Feather 仅占 %.1f MB 内存 · %.2f%% CPU", s->self_ws_mb, s->self_cpu_pct);
    text_draw(r, g, self, r->L.w - 16.0f - 250.0f, cy - 9.0f, 250.0f, 18.0f, r->f_tiny, COL_MUTED, 2, TRUE);
}

/* ------------------------------------------------------------------------- */
/* dynamic: compact                                                           */
/* ------------------------------------------------------------------------- */
static void draw_small_arrow(GpGraphics *g, REAL x, REAL cy, BOOL down, DWORD color)
{
    if (down) {
        draw_line_round(g, x + 2.6f, cy - 4.0f, x + 2.6f, cy + 3.6f, color, 1.5f);
        draw_line_round(g, x, cy + 1.0f, x + 2.6f, cy + 3.7f, color, 1.5f);
        draw_line_round(g, x + 5.2f, cy + 1.0f, x + 2.6f, cy + 3.7f, color, 1.5f);
    } else {
        draw_line_round(g, x + 2.6f, cy + 4.0f, x + 2.6f, cy - 3.6f, color, 1.5f);
        draw_line_round(g, x, cy - 1.0f, x + 2.6f, cy - 3.7f, color, 1.5f);
        draw_line_round(g, x + 5.2f, cy - 1.0f, x + 2.6f, cy - 3.7f, color, 1.5f);
    }
}

static void draw_compact_dynamic(FmRenderer *r, GpGraphics *g, const FmSnapshot *s)
{
    wchar_t buf[48];
    REAL cy = 41.0f;

    swprintf(buf, 48, L"%.0f%%", s->cpu_total);
    text_draw(r, g, buf, 60.0f, cy - 14.0f, 56.0f, 28.0f, r->f_compact_num, heat_color(s->cpu_total, COL_CPU), 0, TRUE);

    swprintf(buf, 48, L"%.0f%%", s->gpu.util);
    text_draw(r, g, buf, 128.0f, cy - 14.0f, 56.0f, 28.0f, r->f_compact_num, heat_color(s->gpu.util, COL_GPU), 0, TRUE);

    swprintf(buf, 48, L"%.0f%%", s->mem_percent);
    text_draw(r, g, buf, 198.0f, cy - 14.0f, 56.0f, 28.0f, r->f_compact_num, heat_color(s->mem_percent, COL_MEM), 0, TRUE);

    /* network */
    wchar_t dn[32], up[32];
    fmt_speed_compact(s->net_ok ? s->net_down : 0.0, dn, 32);
    fmt_speed_compact(s->net_ok ? s->net_up : 0.0, up, 32);
    REAL x = 266.0f;
    draw_small_arrow(g, x, cy, TRUE, COL_DOWN);
    x += 8.5f;
    text_draw(r, g, dn, x, cy - 10.0f, 50.0f, 20.0f, r->f_compact_net, COL_DOWN_TXT, 0, TRUE);
    x += text_width(r, g, dn, r->f_compact_net) + 5.0f;
    draw_small_arrow(g, x, cy, FALSE, COL_UP);
    x += 8.5f;
    text_draw(r, g, up, x, cy - 10.0f, 50.0f, 20.0f, r->f_compact_net, COL_UP_TXT, 0, TRUE);
}

/* ------------------------------------------------------------------------- */
/* renderer lifecycle                                                         */
/* ------------------------------------------------------------------------- */
static void set_transform(GpGraphics *g, REAL scale)
{
    GdipResetWorldTransform(g);
    GdipScaleWorldTransform(g, scale, scale, MatrixOrderPrepend);
    GdipTranslateWorldTransform(g, FM_MARGIN, FM_MARGIN, MatrixOrderPrepend);
}

static void configure_graphics(GpGraphics *g, REAL scale)
{
    GdipSetSmoothingMode(g, SmoothingModeAntiAlias);
    GdipSetPixelOffsetMode(g, PixelOffsetModeHighQuality);
    GdipSetTextRenderingHint(g, TextRenderingHintAntiAliasGridFit);
    GdipSetCompositingQuality(g, CompositingQualityHighSpeed);
    set_transform(g, scale);
}

static void create_fonts(FmRenderer *r)
{
    r->fam_ui = load_family(L"Microsoft YaHei UI", L"Microsoft YaHei", L"Segoe UI");
    r->fam_num = load_family(L"Bahnschrift", L"Segoe UI Semibold", L"Segoe UI");

    r->f_title = make_font(r->fam_ui, 16.0f, FontStyleBold);
    r->f_sub = make_font(r->fam_ui, 9.0f, FontStyleRegular);
    r->f_sec = make_font(r->fam_ui, 11.3f, FontStyleBold);
    r->f_micro = make_font(r->fam_num, 8.6f, FontStyleRegular);
    r->f_small = make_font(r->fam_ui, 9.5f, FontStyleRegular);
    r->f_tiny = make_font(r->fam_ui, 8.9f, FontStyleRegular);

    r->f_hero = make_font(r->fam_num, 28.0f, FontStyleBold);
    r->f_ring = make_font(r->fam_num, 14.0f, FontStyleBold);
    r->f_net = make_font(r->fam_num, 18.0f, FontStyleBold);
    r->f_info = make_font(r->fam_num, 12.6f, FontStyleBold);
    r->f_info_unit = make_font(r->fam_num, 8.8f, FontStyleRegular);
    r->f_name_num = make_font(r->fam_num, 11.4f, FontStyleBold);
    r->f_name_ui = make_font(r->fam_ui, 10.4f, FontStyleBold);
    r->f_mem_used = make_font(r->fam_num, 14.6f, FontStyleBold);
    r->f_mem_total = make_font(r->fam_num, 9.0f, FontStyleRegular);
    r->f_ring_label = make_font(r->fam_ui, 9.0f, FontStyleRegular);

    r->f_compact_label_ui = make_font(r->fam_ui, 9.0f, FontStyleRegular);
    r->f_compact_label_num = make_font(r->fam_num, 8.6f, FontStyleRegular);
    r->f_compact_num = make_font(r->fam_num, 16.0f, FontStyleBold);
    r->f_compact_net = make_font(r->fam_num, 11.0f, FontStyleBold);

    r->f_drive = make_font(r->fam_num, 10.0f, FontStyleBold);
    r->f_vol_label = make_font(r->fam_ui, 10.4f, FontStyleBold);
    r->f_vol_num = make_font(r->fam_num, 10.0f, FontStyleBold);
    r->f_vol_usage = make_font(r->fam_num, 9.6f, FontStyleRegular);

    for (int a = 0; a < 3; a++) {
        for (int v = 0; v < 2; v++) {
            r->fmt[a][v] = make_format(a, v == 0 ? StringAlignmentNear : StringAlignmentCenter);
        }
    }
}

FmRenderer *fm_renderer_create(float scale, BOOL compact, int vol_rows)
{
    ensure_gdiplus();
    FmRenderer *r = (FmRenderer *)calloc(1, sizeof(FmRenderer));
    if (!r) return NULL;
    r->scale = scale < 1.0f ? 1.0f : scale;
    fm_layout_compute(&r->L, compact, vol_rows);
    r->px_w = (int)lroundf((r->L.w + 2.0f * FM_MARGIN) * r->scale);
    r->px_h = (int)lroundf((r->L.h + 2.0f * FM_MARGIN) * r->scale);
    if (r->px_w < 16) r->px_w = 16;
    if (r->px_h < 16) r->px_h = 16;
    r->stride = r->px_w * 4;

    r->dc = CreateCompatibleDC(NULL);
    BITMAPINFO bi;
    ZeroMemory(&bi, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = r->px_w;
    bi.bmiHeader.biHeight = -r->px_h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    r->dib = CreateDIBSection(r->dc, &bi, DIB_RGB_COLORS, &r->bits, NULL, 0);
    SelectObject(r->dc, r->dib);

    GdipCreateBitmapFromScan0(r->px_w, r->px_h, r->stride, PixelFormat32bppPARGB, (BYTE *)r->bits, &r->frame_bmp);
    r->base_pixels = (BYTE *)malloc((size_t)r->stride * (size_t)r->px_h);
    create_fonts(r);
    r->base_ready = FALSE;
    return r;
}

void fm_renderer_destroy(FmRenderer *r)
{
    if (!r) return;
    for (int a = 0; a < 3; a++)
        for (int v = 0; v < 2; v++)
            if (r->fmt[a][v]) GdipDeleteStringFormat(r->fmt[a][v]);
    GpFont **fonts[] = {
        &r->f_title, &r->f_sub, &r->f_sec, &r->f_micro, &r->f_small, &r->f_tiny,
        &r->f_hero, &r->f_ring,
        &r->f_net, &r->f_info, &r->f_info_unit, &r->f_name_num, &r->f_name_ui,
        &r->f_mem_used, &r->f_mem_total, &r->f_ring_label,
        &r->f_compact_label_ui, &r->f_compact_label_num, &r->f_compact_num, &r->f_compact_net,
        &r->f_drive, &r->f_vol_label, &r->f_vol_num, &r->f_vol_usage
    };
    for (size_t i = 0; i < sizeof(fonts) / sizeof(fonts[0]); i++)
        if (*fonts[i]) GdipDeleteFont(*fonts[i]);
    if (r->fam_ui) GdipDeleteFontFamily(r->fam_ui);
    if (r->fam_num) GdipDeleteFontFamily(r->fam_num);
    if (r->frame_bmp) GdipDisposeImage((GpImage *)r->frame_bmp);
    free(r->base_pixels);
    if (r->dib) DeleteObject(r->dib);
    if (r->dc) DeleteDC(r->dc);
    free(r);
}

static void render_base(FmRenderer *r)
{
    ZeroMemory(r->base_pixels, (size_t)r->stride * (size_t)r->px_h);
    GpBitmap *bmp = NULL;
    GdipCreateBitmapFromScan0(r->px_w, r->px_h, r->stride, PixelFormat32bppPARGB, r->base_pixels, &bmp);
    GpGraphics *g = NULL;
    GdipGetImageGraphicsContext(bmp, &g);
    configure_graphics(g, r->scale);
    GdipGraphicsClear(g, 0x00000000);

    if (r->L.compact) {
        draw_panel_background(g, r->L.w, r->L.h);
        draw_compact_base(r, g);
    } else {
        draw_panel_background(g, r->L.w, r->L.h);
        draw_logo(g, 16.0f, 16.0f, 30.0f);
        text_draw(r, g, L"Feather", 56.0f, 13.0f, 180.0f, 23.0f, r->f_title, COL_TEXT, 0, TRUE);
        text_draw(r, g, L"极轻系统监控", 57.0f, 37.0f, 180.0f, 15.0f, r->f_sub, COL_MUTED, 0, TRUE);
        draw_button_icon(r, g, r->L.btn_mode, 1, FALSE, FALSE);
        draw_button_icon(r, g, r->L.btn_close, 2, FALSE, FALSE);
        draw_cpu_card_base(r, g);
    }
    GdipDeleteGraphics(g);
    GdipDisposeImage((GpImage *)bmp);
    r->base_ready = TRUE;
}

void fm_renderer_update(FmRenderer *r, const FmSnapshot *snap, int hover)
{
    if (!r || !snap) return;
    if (!r->base_ready) render_base(r);
    memcpy(r->bits, r->base_pixels, (size_t)r->stride * (size_t)r->px_h);

    GpGraphics *g = NULL;
    GdipGetImageGraphicsContext(r->frame_bmp, &g);
    configure_graphics(g, r->scale);

    if (r->L.compact) {
        draw_compact_dynamic(r, g, snap);
        if (hover == 2) draw_button_icon(r, g, r->L.btn_close, 2, TRUE, TRUE);
        else if (hover == 1) draw_button_icon(r, g, r->L.btn_mode, 1, TRUE, TRUE);
    } else {
        draw_cpu_dynamic(r, g, snap);
        draw_gpu_dynamic(r, g, snap);
        draw_mem_dynamic(r, g, snap);
        draw_net_dynamic(r, g, snap);
        draw_storage_dynamic(r, g, snap);
        draw_footer_dynamic(r, g, snap);
        if (hover == 2) draw_button_icon(r, g, r->L.btn_close, 2, TRUE, FALSE);
        else if (hover == 1) draw_button_icon(r, g, r->L.btn_mode, 1, TRUE, FALSE);
    }
    GdipDeleteGraphics(g);
}

const FmLayout *fm_renderer_layout(const FmRenderer *r) { return &r->L; }
int fm_renderer_px_w(const FmRenderer *r) { return r->px_w; }
int fm_renderer_px_h(const FmRenderer *r) { return r->px_h; }
HDC fm_renderer_dc(const FmRenderer *r) { return r->dc; }

static BOOL get_encoder_clsid(const wchar_t *mime, CLSID *clsid)
{
    UINT num = 0, size = 0;
    GdipGetImageEncodersSize(&num, &size);
    if (size == 0) return FALSE;
    ImageCodecInfo *info = (ImageCodecInfo *)malloc(size);
    if (!info) return FALSE;
    BOOL found = FALSE;
    if (GdipGetImageEncoders(num, size, info) == Ok) {
        for (UINT i = 0; i < num; i++) {
            if (!wcscmp(info[i].MimeType, mime)) {
                *clsid = info[i].Clsid;
                found = TRUE;
                break;
            }
        }
    }
    free(info);
    return found;
}

BOOL fm_renderer_save_png(FmRenderer *r, const wchar_t *path)
{
    if (!r || !path) return FALSE;
    CLSID clsid;
    if (!get_encoder_clsid(L"image/png", &clsid)) return FALSE;
    return GdipSaveImageToFile((GpImage *)r->frame_bmp, path, &clsid, NULL) == Ok;
}

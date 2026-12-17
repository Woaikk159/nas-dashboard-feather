#pragma once

#include <windows.h>
#include "layout.h"
#include "monitor.h"

typedef struct FmRenderer FmRenderer;

FmRenderer *fm_renderer_create(float scale, BOOL compact, int vol_rows);
void fm_renderer_destroy(FmRenderer *r);
void fm_renderer_update(FmRenderer *r, const FmSnapshot *snap, int hover);
const FmLayout *fm_renderer_layout(const FmRenderer *r);
int fm_renderer_px_w(const FmRenderer *r);
int fm_renderer_px_h(const FmRenderer *r);
HDC fm_renderer_dc(const FmRenderer *r);
BOOL fm_renderer_save_png(FmRenderer *r, const wchar_t *path);

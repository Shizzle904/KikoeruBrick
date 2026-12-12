#include "ui_opt_popup.h"
#include "ui_gfx.h"
#include "platform.h"

#include <stdio.h>
#include <string.h>

#define WIN_W 1024
#define WIN_H 768
#define OPT_POPUP_VIS 8

static const SDL_Color POP_BAR      = { 22, 26, 38, 255 };
static const SDL_Color POP_CARD     = { 28, 33, 49, 255 };
static const SDL_Color POP_CARD_SEL = { 40, 52, 76, 255 };
static const SDL_Color POP_WHITE    = { 242, 245, 252, 255 };
static const SDL_Color POP_GRAY     = { 170, 176, 192, 255 };
static const SDL_Color POP_DIM      = { 108, 114, 132, 255 };
static const SDL_Color POP_ACCENT   = { 100, 210, 150, 255 };

static struct {
    int  open;
    int  tag;
    char title[96];
    char labels[OPT_POPUP_MAX][96];
    int  count;
    int  cur;
    int  sel;
    int  top;
} g_pop;

static void pop_sync_scroll(void) {
    if (g_pop.count <= OPT_POPUP_VIS) {
        g_pop.top = 0;
        return;
    }
    if (g_pop.sel < g_pop.top) g_pop.top = g_pop.sel;
    if (g_pop.sel >= g_pop.top + OPT_POPUP_VIS) g_pop.top = g_pop.sel - OPT_POPUP_VIS + 1;
    int max_top = g_pop.count - OPT_POPUP_VIS;
    if (g_pop.top < 0) g_pop.top = 0;
    if (g_pop.top > max_top) g_pop.top = max_top;
}

void opt_popup_open(int tag, const char *title, const char *const *labels, int count, int cur_idx) {
    if (!labels || count <= 0) return;
    if (count > OPT_POPUP_MAX) count = OPT_POPUP_MAX;
    g_pop.open = 1;
    g_pop.tag = tag;
    snprintf(g_pop.title, sizeof(g_pop.title), "%s", title ? title : "");
    g_pop.count = count;
    for (int i = 0; i < count; i++) {
        snprintf(g_pop.labels[i], sizeof(g_pop.labels[i]), "%s", labels[i] ? labels[i] : "");
    }
    if (cur_idx < 0 || cur_idx >= count) cur_idx = 0;
    g_pop.cur = cur_idx;
    g_pop.sel = cur_idx;
    g_pop.top = 0;
    pop_sync_scroll();
}

int  opt_popup_is_open(void) { return g_pop.open; }
int  opt_popup_tag(void)     { return g_pop.tag; }
void opt_popup_close(void)   { g_pop.open = 0; }

void opt_popup_draw(void) {
    if (!g_pop.open || g_pop.count <= 0) return;
    ui_fill(0, 0, WIN_W, WIN_H, (SDL_Color){ 0, 0, 0, 180 });

    int vis = g_pop.count < OPT_POPUP_VIS ? g_pop.count : OPT_POPUP_VIS;
    int row_h = 52;
    int row_gap = 8;
    int hdr_h = 64;
    int ftr_h = 44;
    int list_h = vis * (row_h + row_gap) - row_gap;
    int mw = 640;
    int mh = hdr_h + list_h + ftr_h + 18;
    if (mh > WIN_H - 48) mh = WIN_H - 48;
    int mx = (WIN_W - mw) / 2;
    int my = (WIN_H - mh) / 2;

    ui_fill_round(mx, my, mw, mh, 16, POP_BAR);
    ui_round_outline(mx, my, mw, mh, 16, 2, POP_ACCENT);

    int fh_m = ui_font_height(F_M);
    int fh_s = ui_font_height(F_S);
    int fh_xs = ui_font_height(F_XS);

    ui_draw_text(F_M, g_pop.title, mx + 26, my + (hdr_h - fh_m) / 2, mw - 120, ALIGN_LEFT, POP_WHITE);
    char cnt_s[24];
    snprintf(cnt_s, sizeof(cnt_s), "%d / %d", g_pop.sel + 1, g_pop.count);
    ui_draw_text(F_XS, cnt_s, mx + mw - 26, my + (hdr_h - fh_xs) / 2, 90, ALIGN_RIGHT, POP_GRAY);
    ui_fill(mx + 22, my + hdr_h - 4, mw - 44, 1, (SDL_Color){ 46, 54, 76, 255 });

    int y0 = my + hdr_h + 8;
    int row_x = mx + 24;
    int row_w = mw - 48 - (g_pop.count > OPT_POPUP_VIS ? 16 : 0);

    for (int vi = 0; vi < vis; vi++) {
        int idx = g_pop.top + vi;
        if (idx >= g_pop.count) break;
        int ry = y0 + vi * (row_h + row_gap);
        int sel = (idx == g_pop.sel);
        int is_cur = (idx == g_pop.cur);

        if (sel) {
            ui_fill_round(row_x - 2, ry - 2, row_w + 4, row_h + 4, 12,
                          (SDL_Color){ POP_ACCENT.r, POP_ACCENT.g, POP_ACCENT.b, 32 });
        }
        ui_fill_round(row_x, ry, row_w, row_h, 10, sel ? POP_CARD_SEL : POP_CARD);
        if (sel) {
            ui_round_outline(row_x, ry, row_w, row_h, 10, 2, POP_ACCENT);
            ui_fill_round(row_x + 3, ry + 10, 4, row_h - 20, 2, POP_ACCENT);
        } else if (is_cur) {
            ui_round_outline(row_x, ry, row_w, row_h, 10, 1,
                             (SDL_Color){ POP_ACCENT.r, POP_ACCENT.g, POP_ACCENT.b, 140 });
        }

        int ty = ry + (row_h - fh_s) / 2;
        ui_draw_text(F_S, g_pop.labels[idx], row_x + 20, ty, row_w - 110, ALIGN_LEFT,
                     sel ? POP_WHITE : (is_cur ? POP_ACCENT : POP_GRAY));
        if (is_cur) {
            ui_draw_text(F_XS, "\xE2\x9C\x93 当前", row_x + row_w - 18,
                         ry + (row_h - fh_xs) / 2, 84, ALIGN_RIGHT, POP_ACCENT);
        }
    }

    if (g_pop.count > OPT_POPUP_VIS) {
        int sx = mx + mw - 22;
        int sb_h = list_h;
        ui_fill_round(sx, y0, 8, sb_h, 4, (SDL_Color){ 34, 40, 58, 255 });
        int th = sb_h * OPT_POPUP_VIS / g_pop.count;
        if (th < 28) th = 28;
        int max_top = g_pop.count - OPT_POPUP_VIS;
        int ty = y0 + (max_top > 0 ? ((sb_h - th) * g_pop.top / max_top) : 0);
        ui_fill_round(sx, ty, 8, th, 4, POP_ACCENT);
    }

    ui_draw_text(F_XS, "上下 选择   A 确认   B 取消", WIN_W / 2,
                 my + mh - ftr_h + (ftr_h - fh_xs) / 2, mw - 40, ALIGN_CENTER, POP_DIM);
}

int opt_popup_input(int bt, int *out_idx) {
    if (!g_pop.open) return 0;
    if (bt == BT_UP) {
        g_pop.sel = (g_pop.sel + g_pop.count - 1) % g_pop.count;
        pop_sync_scroll();
        return 0;
    }
    if (bt == BT_DOWN) {
        g_pop.sel = (g_pop.sel + 1) % g_pop.count;
        pop_sync_scroll();
        return 0;
    }
    if (bt == BT_L1) {
        g_pop.sel -= OPT_POPUP_VIS;
        if (g_pop.sel < 0) g_pop.sel = 0;
        pop_sync_scroll();
        return 0;
    }
    if (bt == BT_R1) {
        g_pop.sel += OPT_POPUP_VIS;
        if (g_pop.sel >= g_pop.count) g_pop.sel = g_pop.count - 1;
        pop_sync_scroll();
        return 0;
    }
    if (bt == BT_A) {
        int picked = g_pop.sel;
        g_pop.open = 0;
        if (out_idx) *out_idx = picked;
        return 1;
    }
    if (bt == BT_B || bt == BT_MENU) {
        g_pop.open = 0;
        return -1;
    }
    return 0;
}

/* Full-screen dark boot menu based on the YukinoXNU UEFI draft.
 * The menu owns the framebuffer: keys only redraw selection, no text log is
 * emitted.  memu/console.c clears and resets the text console only after the
 * user confirms an available target. */
#include <lk/cpu.h>
#include <lk/memu.h>
#include <lk/miuix_assets.h>
#include <lk/pearl_options.h>
#include <lk/simplefb_draw.h>

#define C_PAGE 0x000000U
#define C_CARD 0x242424U
#define C_SELECTED 0x4788FFU
#define C_TEXT 0xE6E6E6U
#define C_MUTED 0x737373U
#define C_DIVIDER 0x393939U
#define C_KEY 0x434343U
#define C_KEY_INNER 0x3A3A3AU
#define C_NOTICE 0xFF453AU
#define C_NOTICE_BG 0x2E0603U
#define C_READY 0x3DDC84U
#define C_NOT_READY 0xFF453AU
#define C_ANDROID_BG 0x143D2AU
#define C_ANDROID 0x3DDC84U
#define C_IOS_BG 0x2A2A2AU
#define C_IOS 0xF2F2F2U

static void draw_mask(struct lk_fb_console *fb, int x, int y,
                      const unsigned char *alpha, unsigned w, unsigned h,
                      lk_u32 fg, lk_u32 bg)
{
    lk_fb_draw_mask(fb, x, y, (int)w, (int)h, alpha, w, h, fg, bg);
}

static void draw_item(struct lk_fb_console *fb, int x, int y, int w, int h,
                      int selected, int android, const char *name,
                      const char *pending, int kernel_present)
{
    int radius = h / 2;
    lk_u32 outline = selected ? C_SELECTED : C_CARD;
    lk_fb_fill_round_rect(fb, x, y, w, h, radius, outline, C_PAGE);
    lk_fb_fill_round_rect(fb, x + 3, y + 3, w - 6, h - 6, radius - 3,
                          C_CARD, outline);
    int icon_size = h * 55 / 100;
    int ix = x + 27, iy = y + (h - icon_size) / 2;
    lk_u32 icon_bg = android ? C_ANDROID_BG : C_IOS_BG;
    lk_u32 icon_fg = android ? C_ANDROID : C_IOS;
    lk_fb_fill_round_rect(fb, ix, iy, icon_size, icon_size, icon_size / 4,
                          icon_bg, C_CARD);
    const unsigned char *icon = android ? lk_miuix_android_icon :
        lk_miuix_ios_icon;
    unsigned iw = android ? LK_MIUIX_ANDROID_ICON_W : LK_MIUIX_IOS_ICON_W;
    unsigned ih = android ? LK_MIUIX_ANDROID_ICON_H : LK_MIUIX_IOS_ICON_H;
    int draw_icon = icon_size * 64 / 100;
    lk_fb_draw_mask(fb, ix + (icon_size - draw_icon) / 2,
                    iy + (icon_size - draw_icon) / 2, draw_icon, draw_icon,
                    icon, iw, ih, icon_fg, icon_bg);

    /* Use LK's own 15x30 font for the label, not the rasterized Android/iOS
     * masks. The label is centred in the space to the right of the icon and
     * left of the ready/not-ready indicator. */
    const char *text = name ? name : (android ? "Android" : "iOS");
    int lh = lk_fb_text_height(2);
    int lw = lk_fb_text_width(text, 2);
    int note_h = pending ? lk_fb_text_height(1) : 0;
    int left = ix + icon_size + 24;
    int right = x + w - 60;
    int tx = left + (right - left - lw) / 2;
    if (tx < left) tx = left;
    int block = lh + (pending ? note_h + 6 : 0);
    int ly = y + (h - block) / 2;
    lk_fb_draw_text(fb, tx, ly, text, C_TEXT, C_CARD, 2);
    if (pending)
        lk_fb_draw_text(fb, tx, ly + lh + 6, pending, C_MUTED, C_CARD, 1);

    /* Right-side kernel indicator: green when the boot payload exists, red
     * when it is absent.  Handoff readiness is still described by the reason
     * text under the label. */
    int dot = 18;
    int cx = x + w - 30, cy = y + h / 2;
    lk_fb_fill_round_rect(fb, cx - dot / 2, cy - dot / 2, dot, dot,
                          dot / 2, kernel_present ? C_READY : C_NOT_READY,
                          C_CARD);
}

/* The graphical boot menu keeps this bar resident: main.c does not install
 * the idle hook while the framebuffer renderer owns the panel.  The timeout
 * path remains for text-console fallbacks that do install lk_memu_idle_miuix;
 * it only repaints the small hint rectangle, never the whole page. */
#define HINT_TIMEOUT_SECONDS 4U
#define HINT_PILL_H 76
#define HINT_PILL_W 145
#define HINT_GAP 24
#define HINT_TOTAL_W (HINT_PILL_W * 2 + HINT_GAP)

static int hints_visible = 1;
static lk_u64 hints_deadline;

static lk_u64 ui_ticks(struct lk_fb_console *fb)
{
    return fb->ticks ? fb->ticks() : 0;
}

static lk_u64 hint_timeout(void)
{
    lk_u32 hz = lk_cpu_counter_frequency();
    if (hz < 1000 || hz > 1000000000U) return 0;
    return (lk_u64)hz * HINT_TIMEOUT_SECONDS;
}

static void draw_key_hints(struct lk_fb_console *fb, int W, int H)
{
    int pill_y = H - 110;
    int px = (W - HINT_TOTAL_W) / 2;
    for (int i = 0; i < 2; ++i) {
        const unsigned char *label = i ? lk_miuix_confirm : lk_miuix_select;
        unsigned lw = i ? LK_MIUIX_CONFIRM_W : LK_MIUIX_SELECT_W;
        unsigned lh = i ? LK_MIUIX_CONFIRM_H : LK_MIUIX_SELECT_H;
        const unsigned char *key = i ? lk_miuix_key_confirm :
            lk_miuix_key_select;
        unsigned kw = i ? LK_MIUIX_KEY_CONFIRM_W : LK_MIUIX_KEY_SELECT_W;
        unsigned kh = i ? LK_MIUIX_KEY_CONFIRM_H : LK_MIUIX_KEY_SELECT_H;
        lk_fb_fill_round_rect(fb, px, pill_y, HINT_PILL_W, HINT_PILL_H,
                              HINT_PILL_H / 2, C_KEY, C_PAGE);
        lk_fb_fill_round_rect(fb, px + 20, pill_y + 18, 40, 40, 10,
                              C_KEY_INNER, C_KEY);
        lk_fb_draw_mask(fb, px + 24, pill_y + 22, 32, 32, key, kw, kh,
                        C_TEXT, C_KEY_INNER);
        draw_mask(fb, px + 70, pill_y + (HINT_PILL_H - (int)lh) / 2, label,
                  lw, lh, C_TEXT, C_KEY);
        px += HINT_PILL_W + HINT_GAP;
    }
}

static void erase_key_hints(struct lk_fb_console *fb, int W, int H)
{
    int pill_y = H - 110;
    lk_fb_fill_rect(fb, (W - HINT_TOTAL_W) / 2 - 4, pill_y - 4,
                    HINT_TOTAL_W + 8, HINT_PILL_H + 8, C_PAGE);
}

static void arm_key_hints(struct lk_fb_console *fb)
{
    lk_u64 timeout = hint_timeout();
    hints_deadline = timeout ? ui_ticks(fb) + timeout : 0;
    hints_visible = 1;
}

void lk_memu_idle_miuix(void *context)
{
    struct lk_fb_console *fb = context;
    if (!fb || !fb->pixels || !hints_visible || !hints_deadline) return;
    if (ui_ticks(fb) < hints_deadline) return;
    hints_visible = 0;
    hints_deadline = 0;
    erase_key_hints(fb, (int)fb->framebuffer.width,
                    (int)fb->framebuffer.height);
    lk_simplefb_discard_pending(fb);
    fb->column = fb->row = 0;
}

static int same_name(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a && *b && *a == *b) { ++a; ++b; }
    return !*a && !*b;
}

static const char *row_value(const char *name)
{
    if (same_name(name, "USB mode"))
        return lk_usb_mode == 1 ? "CDC" : (lk_usb_mode == 2 ? "Apple" : (lk_usb_mode == 3 ? "CDC+Apple" : "Off"));
    return 0;
}

static void draw_brand(struct lk_fb_console *fb, int W, int H)
{
    int margin = W / 14;
    if (margin < 32) margin = 32;
    int divider_y = H * 82 / 100;

    /* Avatar + brand block, horizontally centred as one group. */
    int avatar = W / 4;
    int gap = W / 32;
    int title_h = LK_MIUIX_TITLE_H;
    int title_w = LK_MIUIX_TITLE_W;
    int sub_w = LK_MIUIX_SUBTITLE_W;
    int sub_h = LK_MIUIX_SUBTITLE_H;
    int text_w = title_w > sub_w ? title_w : sub_w;
    int group_w = avatar + gap + text_w;
    int gx = (W - group_w) / 2;
    int ay = H / 14;
    int cy = ay + avatar / 2;
    lk_fb_draw_gray_circle(fb, gx + avatar / 2, cy, avatar,
                           lk_miuix_avatar, LK_MIUIX_AVATAR_SIZE,
                           0x5A5A5AU);
    int ty = ay + (avatar - (title_h + 10 + sub_h)) / 2;
    int bx = gx + avatar + gap;
    draw_mask(fb, bx, ty, lk_miuix_title, LK_MIUIX_TITLE_W,
              LK_MIUIX_TITLE_H, C_TEXT, C_PAGE);
    draw_mask(fb, bx + (title_w - sub_w) / 2, ty + title_h + 10,
              lk_miuix_subtitle, LK_MIUIX_SUBTITLE_W,
              LK_MIUIX_SUBTITLE_H, C_MUTED, C_PAGE);

    lk_fb_fill_rect(fb, margin, divider_y, W - 2 * margin, 2, C_DIVIDER);
    int spec_y = divider_y + 28;
    int half = (W - 2 * margin) / 2;
    draw_mask(fb, margin, spec_y, lk_miuix_cpu_label,
              LK_MIUIX_CPU_LABEL_W, LK_MIUIX_CPU_LABEL_H,
              C_MUTED, C_PAGE);
    lk_fb_draw_text(fb, margin, spec_y + 32, "MT6895",
                    C_TEXT, C_PAGE, 1);
    draw_mask(fb, margin + half + 20, spec_y, lk_miuix_model_label,
              LK_MIUIX_MODEL_LABEL_W, LK_MIUIX_MODEL_LABEL_H,
              C_MUTED, C_PAGE);
    lk_fb_draw_text(fb, margin + half + 20, spec_y + 32,
                    "Redmi Note 12T Pro", C_TEXT, C_PAGE, 1);
}

/* Earliest visible frame: the branded shell, before the menu is ready.  It
 * makes the panel transition from the bootloader logo straight into the UI
 * instead of flashing the LK text transcript.  The real menu repaints the
 * page later; this function deliberately does not touch its static cache. */
void lk_memu_splash_miuix(void *context)
{
    struct lk_fb_console *fb = context;
    if (!fb || !fb->pixels) return;
    int W = (int)fb->framebuffer.width;
    int H = (int)fb->framebuffer.height;
    lk_fb_fill_rect(fb, 0, 0, W, H, C_PAGE);
    draw_brand(fb, W, H);
    draw_key_hints(fb, W, H);
    lk_simplefb_flush(fb);
    fb->column = fb->row = 0;
}

/* The XNU handoff uses the same geometry as pearl_boot_progress() in the
 * kernel: 22% Apple logo near 36% height, 40% x 8 px progress track at 55%
 * height.  XNU fills only the track; the logo stays untouched. */
void lk_memu_ios_splash(void *context)
{
    struct lk_fb_console *fb = context;
    if (!fb || !fb->pixels) return;
    int W = (int)fb->framebuffer.width;
    int H = (int)fb->framebuffer.height;
    lk_fb_fill_rect(fb, 0, 0, W, H, C_PAGE);
    int logo = W * 18 / 100;
    draw_mask(fb, (W - logo) / 2, H * 40 / 100, lk_miuix_apple_logo,
              LK_MIUIX_APPLE_LOGO_W, LK_MIUIX_APPLE_LOGO_H, C_TEXT, C_PAGE);
    int bar_w = W * 40 / 100;
    int bar_h = 8;
    lk_fb_fill_round_rect(fb, (W - bar_w) / 2, H * 55 / 100, bar_w, bar_h,
                          bar_h / 2, C_DIVIDER, C_PAGE);
    lk_simplefb_flush(fb);
    fb->column = fb->row = 0;
}

static void draw_advanced_rows(struct lk_fb_console *fb,
                               const struct lk_memu *menu, int W, int H)
{
    int row_w = W * 80 / 100;
    int row_h = 112, gap = 16;
    int x = (W - row_w) / 2;
    int y = H * 16 / 100;
    int label_h = lk_fb_text_height(2);
    for (unsigned i = 0; i < menu->count; ++i) {
        int selected = (int)i == (int)menu->selected;
        lk_u32 outline = selected ? C_SELECTED : C_CARD;
        lk_fb_fill_round_rect(fb, x, y, row_w, row_h, 20, outline, C_PAGE);
        lk_fb_fill_round_rect(fb, x + 3, y + 3, row_w - 6, row_h - 6, 17,
                              C_CARD, outline);
        int ty = y + (row_h - label_h) / 2;
        lk_fb_draw_text(fb, x + 32, ty, menu->entries[i].name,
                        C_TEXT, C_CARD, 2);
        const char *value = row_value(menu->entries[i].name);
        if (value) {
            int vw = lk_fb_text_width(value, 2);
            lk_fb_draw_text(fb, x + row_w - 32 - vw, ty, value,
                            C_MUTED, C_CARD, 2);
        }
        y += row_h + gap;
    }
}

static void draw_gear(struct lk_fb_console *fb, int W, int margin, int selected)
{
    int box = 80;
    int x = W - margin - box;
    int y = 40;
    lk_u32 outline = selected ? C_SELECTED : C_CARD;
    lk_fb_fill_round_rect(fb, x, y, box, box, 18, outline, C_PAGE);
    lk_fb_fill_round_rect(fb, x + 3, y + 3, box - 6, box - 6, 15,
                          C_CARD, outline);
    draw_mask(fb, x + 8, y + 8, lk_miuix_gear_icon,
              LK_MIUIX_GEAR_ICON_W, LK_MIUIX_GEAR_ICON_H, C_TEXT, C_CARD);
}

/* Initial-choice countdown.  The sentence masks are generated at 24 px so the
 * Chinese prompt stays inside the same notice band as error messages. */
static void draw_countdown(struct lk_fb_console *fb, const struct lk_memu *menu,
                           int W, int H)
{
    const unsigned char *mask = 0;
    unsigned w = 0, h = 0;
    switch (menu->auto_boot_remaining) {
    case 10: mask = lk_miuix_countdown_10; w = LK_MIUIX_COUNTDOWN_10_W; h = LK_MIUIX_COUNTDOWN_10_H; break;
    case 9: mask = lk_miuix_countdown_9; w = LK_MIUIX_COUNTDOWN_9_W; h = LK_MIUIX_COUNTDOWN_9_H; break;
    case 8: mask = lk_miuix_countdown_8; w = LK_MIUIX_COUNTDOWN_8_W; h = LK_MIUIX_COUNTDOWN_8_H; break;
    case 7: mask = lk_miuix_countdown_7; w = LK_MIUIX_COUNTDOWN_7_W; h = LK_MIUIX_COUNTDOWN_7_H; break;
    case 6: mask = lk_miuix_countdown_6; w = LK_MIUIX_COUNTDOWN_6_W; h = LK_MIUIX_COUNTDOWN_6_H; break;
    case 5: mask = lk_miuix_countdown_5; w = LK_MIUIX_COUNTDOWN_5_W; h = LK_MIUIX_COUNTDOWN_5_H; break;
    case 4: mask = lk_miuix_countdown_4; w = LK_MIUIX_COUNTDOWN_4_W; h = LK_MIUIX_COUNTDOWN_4_H; break;
    case 3: mask = lk_miuix_countdown_3; w = LK_MIUIX_COUNTDOWN_3_W; h = LK_MIUIX_COUNTDOWN_3_H; break;
    case 2: mask = lk_miuix_countdown_2; w = LK_MIUIX_COUNTDOWN_2_W; h = LK_MIUIX_COUNTDOWN_2_H; break;
    case 1: mask = lk_miuix_countdown_1; w = LK_MIUIX_COUNTDOWN_1_W; h = LK_MIUIX_COUNTDOWN_1_H; break;
    default: return;
    }
    int divider_y = H * 82 / 100;
    draw_mask(fb, (W - (int)w) / 2,
              divider_y - 70 + (52 - (int)h) / 2,
              mask, w, h, C_TEXT, C_PAGE);
}

void lk_memu_render_miuix(const struct lk_memu *menu, void *context)
{
    struct lk_fb_console *fb = context;
    if (!menu || !fb || !fb->pixels) {
        if (menu) lk_memu_render(menu);
        return;
    }
    int W = (int)fb->framebuffer.width;
    int H = (int)fb->framebuffer.height;
    int margin = W / 14;
    if (margin < 32) margin = 32;
    int divider_y = H * 82 / 100;
    int page = menu->page ? 1 : 0;

    /* The static page is painted once. Selecting another entry only repaints
     * the opaque rows/cards so a direct-scanout panel never flashes black.
     * A page change or a stray console line forces a full repaint. */
    static const void *painted_pixels;
    static int painted_width, painted_height, painted_page = -1;
    int first = painted_pixels != (const void *)fb->pixels ||
                painted_width != W || painted_height != H ||
                painted_page != page ||
                fb->dirty || fb->pending_scroll || fb->preview_clear ||
                fb->clear_from;
    if (first) {
        lk_fb_fill_rect(fb, 0, 0, W, H, C_PAGE);
        painted_pixels = (const void *)fb->pixels;
        painted_width = W;
        painted_height = H;
        painted_page = page;
        if (page == 0) {
            draw_brand(fb, W, H);
        } else {
            lk_fb_draw_text(fb, margin, 80, "Advanced", C_TEXT, C_PAGE, 2);
            lk_fb_fill_rect(fb, margin, 150, W - 2 * margin, 2, C_DIVIDER);
        }
        draw_key_hints(fb, W, H);
    }

    if (page == 1) {
        draw_advanced_rows(fb, menu, W, H);
        if (!hints_visible) draw_key_hints(fb, W, H);
        arm_key_hints(fb);
        lk_simplefb_discard_pending(fb);
        fb->column = fb->row = 0;
        return;
    }

    /* Two large pills, Android first to match the draft. */
    int item_w = W * 58 / 100;
    int item_h = W * 15 / 100;
    if (item_h < 140) item_h = 140;
    int item_x = (W - item_w) / 2;
    int item_gap = W / 40;
    int iy = H * 46 / 100;
    for (int i = 0; i < (int)menu->count && i < 2; ++i) {
        int android = menu->entries[i].name[0] == 'A';
        draw_item(fb, item_x, iy, item_w, item_h,
                  i == (int)menu->selected, android,
                  menu->entries[i].name, menu->entries[i].unavailable,
                  menu->entries[i].kernel_present);
        iy += item_h + item_gap;
    }
    draw_gear(fb, W, margin, menu->selected == 2);

    if (!hints_visible) draw_key_hints(fb, W, H);
    arm_key_hints(fb);

    /* Clear the whole notice band, not just this notice's width. */
    lk_fb_fill_rect(fb, margin, divider_y - 70, W - 2 * margin, 52, C_PAGE);
    if (menu->notice) {
        int nw = lk_fb_text_width(menu->notice, 1) + 32;
        lk_fb_fill_round_rect(fb, margin, divider_y - 68, nw, 48, 24,
                              C_NOTICE_BG, C_PAGE);
        lk_fb_draw_text(fb, margin + 16, divider_y - 58, menu->notice,
                        C_NOTICE, C_NOTICE_BG, 1);
    } else {
        draw_countdown(fb, menu, W, H);
    }

    lk_simplefb_discard_pending(fb);
    fb->column = fb->row = 0;
}

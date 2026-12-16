/*
 * A whoopie cushion: a tap, or the talk button, sits on it. It squashes, puffs
 * of air escape from its neck, and it plays pfft.raw from the app's folder, a
 * sound up to 2 s long as 16-bit mono samples at 16 kHz (MUSE.md's Sound says
 * how to make one). The sound is read once at the start, then played with
 * snd_play on every press; the cushion fills up again when it's done. Build
 * from the SDK folder: python3 build.py examples/whoopie.c
 */
#include "../gadget.h"

GADGET_MANIFEST("{\"api\":\"1.4\",\"name\":\"whoopie\",\"title\":\"Whoopie\",\"icon\":\"smile\",\"color\":\"red\","
                "\"requires\":[\"speaker\"]}");

#define BG 0x121214
#define RING 0x23232B
#define CORAL 0xC05A50
#define CORAL_DARK 0x9C463E
#define CORAL_SHADE 0xA94C43
#define CORAL_LIGHT 0xE3A097
#define SAGE 0x5FA87D
#define LAV 0x8E8CA8
#define PALE 0xD8D5CC
#define PUFFS 3

static int16_t pfft[32768];     /* 64 KB: one file_read, one snd_play */
static int32_t pfft_bytes, load;
static int32_t s, body, shine, neck, shadow[2], puff[PUFFS], word, caption;
static int32_t mouth_x, mouth_y;   /* the neck's open end, where the pose leaves it */

static int32_t obj(int32_t parent, int32_t color, int32_t opa)
{
    int32_t o = ui_create(W_OBJ, parent);
    ui_set(o, P_RADIUS, RADIUS_CIRCLE);
    ui_set(o, P_BG_COLOR, color);
    ui_set(o, P_BG_OPA, opa);
    ui_set(o, P_BORDER_WIDTH, 0);
    ui_set(o, P_PAD_ALL, 0);
    ui_set(o, P_CLICKABLE, 0);   /* taps go through to the screen */
    return o;
}

static int32_t text(int32_t font, int32_t color, const char *t)
{
    int32_t l = ui_create(W_LABEL, UI_ROOT);
    ui_set(l, P_TEXT_FONT, font);
    ui_set(l, P_TEXT_COLOR, color);
    ui_set_text(l, P_TEXT, t);
    return l;
}

/* A segment of the Style's faint ring (angles clockwise from 3 o'clock). */
static void segment(int32_t from, int32_t to, int32_t color)
{
    int32_t a = ui_create(W_ARC, UI_ROOT);
    ui_set(a, P_WIDTH, s - s / 15);
    ui_set(a, P_HEIGHT, s - s / 15);
    ui_align(a, ALIGN_CENTER, 0, 0);
    ui_set(a, P_CLICKABLE, 0);
    ui_set(a, P_BG_START_ANGLE, 0);
    ui_set(a, P_BG_END_ANGLE, 360);
    ui_set(a, P_ARC_COLOR, RING);
    ui_set(a, P_ARC_OPA, color == RING ? OPA_COVER : OPA_TRANSP);
    ui_set(a, P_ARC_WIDTH, s / 60);
    ui_set(a, P_START_ANGLE, from);
    ui_set(a, P_END_ANGLE, to);
    ui_style(a, PART_INDICATOR, P_ARC_COLOR, color);
    ui_style(a, PART_INDICATOR, P_ARC_WIDTH, s / 60);
    ui_style(a, PART_KNOB, P_BG_OPA, OPA_TRANSP);
}

/* Lays the cushion out full (flat 0) or sat on (flat 1), its bottom on the
 * floor, over ms. Everything moves together. */
static void pose(int32_t flat, int32_t ms, int32_t easing)
{
    int32_t w = flat ? s * 54 / 100 : s * 44 / 100, h = flat ? s * 19 / 100 : s * 32 / 100;
    int32_t x = s / 24, bottom = s / 8, y = bottom - h / 2;   /* a little right: room for the neck */
    ui_animate(body, P_WIDTH, w, ms, easing);
    ui_animate(body, P_HEIGHT, h, ms, easing);
    ui_animate(body, P_Y, y, ms, easing);
    ui_animate(shadow[0], P_WIDTH, w * 21 / 20, ms, easing);
    ui_animate(shadow[1], P_WIDTH, w * 4 / 5, ms, easing);
    ui_animate(shine, P_Y, h / 8, ms, easing);
    ui_animate(neck, P_X, x - w / 2 - s / 20, ms, easing);
    ui_animate(neck, P_Y, y + h / 8, ms, easing);
    mouth_x = x - w / 2 - s / 20 - s / 14;
    mouth_y = y + h / 8;
}

/* Air out of the neck: each puff starts at its mouth, grows, rises and fades. */
static void puffs(void)
{
    for (int32_t i = 0; i < PUFFS; i++) {
        int32_t p = puff[i], ms = 500 + i * 150, size = s / 18 + i * s / 60;
        ui_align(p, ALIGN_CENTER, mouth_x, mouth_y);
        ui_set(p, P_WIDTH, s / 40);
        ui_set(p, P_HEIGHT, s / 40);
        ui_set(p, P_TRANSLATE_X, 0);
        ui_set(p, P_TRANSLATE_Y, 0);
        ui_set(p, P_OPA, 150);
        ui_animate(p, P_WIDTH, size, ms, EASE_OUT);
        ui_animate(p, P_HEIGHT, size, ms, EASE_OUT);
        ui_animate(p, P_TRANSLATE_X, (i - 1) * s / 30, ms, EASE_OUT);   /* up, fanning out */
        ui_animate(p, P_TRANSLATE_Y, -s / 10 - i * s / 16, ms, EASE_OUT);
        ui_animate(p, P_OPA, 0, ms, EASE_IN);
    }
    ui_set(word, P_TRANSLATE_Y, 0);
    ui_set(word, P_OPA, OPA_COVER);
    ui_animate(word, P_TRANSLATE_Y, -s / 14, 900, EASE_OUT);
    ui_animate(word, P_OPA, 0, 900, EASE_IN);
}

static void press(void)
{
    if (!pfft_bytes) {
        return;   /* still loading, or no sound: the caption says so */
    }
    int32_t r = snd_play(pfft, pfft_bytes);
    if (r > 0) {
        pose(1, 90, EASE_OUT);
        puffs();   /* from where the squash leaves the neck */
        ui_set_text(caption, P_TEXT, "Tap to sit");
    } else if (r == ERR_BUSY) {
        ui_set_text(caption, P_TEXT, "Shh, Muse is talking");
    }
}

GADGET_EXPORT(on_start) void on_start(void)
{
    int32_t w = sys_info(INFO_SCREEN_WIDTH), h = sys_info(INFO_SCREEN_HEIGHT);
    s = w < h ? w : h;
    ui_set(UI_ROOT, P_BG_COLOR, BG);

    segment(0, 0, RING);         /* the faint ring, with the Style's two accents */
    segment(295, 335, CORAL);
    segment(115, 155, SAGE);

    /* Its shadow on the floor: a faint wide pill and a darker narrow one. */
    for (int32_t i = 0; i < 2; i++) {
        shadow[i] = obj(UI_ROOT, 0x000000, i ? 150 : 80);
        ui_set(shadow[i], P_HEIGHT, i ? s / 40 : s / 22);
        ui_align(shadow[i], ALIGN_CENTER, s / 24, s / 8);
    }

    /* The neck first, so the body covers its end; its mouth a darker rim. */
    neck = obj(UI_ROOT, CORAL_DARK, OPA_COVER);
    ui_set(neck, P_WIDTH, s / 7);
    ui_set(neck, P_HEIGHT, s / 14);
    ui_set(neck, P_ALIGN, ALIGN_CENTER);
    int32_t lip = obj(neck, 0x6E2E29, OPA_COVER);
    ui_set(lip, P_WIDTH, s / 28);
    ui_set(lip, P_HEIGHT, s / 14);
    ui_align(lip, ALIGN_LEFT_MID, 0, 0);

    /* Two rubber sheets, the top one lit and the bottom one in shade, and the
     * seam where they meet. Flat colours: a gradient bands in 16-bit colour. */
    body = obj(UI_ROOT, CORAL, OPA_COVER);
    ui_set(body, P_CLIP_CORNER, 1);
    ui_align(body, ALIGN_CENTER, s / 24, 0);
    int32_t under = obj(body, CORAL_SHADE, OPA_COVER);
    ui_set(under, P_RADIUS, 0);
    ui_set(under, P_WIDTH, PCT(100));
    ui_set(under, P_HEIGHT, PCT(50));
    ui_align(under, ALIGN_BOTTOM_MID, 0, 0);
    int32_t seam = obj(body, CORAL_DARK, OPA_COVER);
    ui_set(seam, P_RADIUS, 0);
    ui_set(seam, P_WIDTH, PCT(100));
    ui_set(seam, P_HEIGHT, s / 120 + 1);
    ui_align(seam, ALIGN_CENTER, 0, 0);
    shine = obj(body, CORAL_LIGHT, 120);
    ui_set(shine, P_WIDTH, PCT(50));
    ui_set(shine, P_HEIGHT, s / 24);
    ui_set(shine, P_ALIGN, ALIGN_TOP_MID);

    for (int32_t i = 0; i < PUFFS; i++) {
        puff[i] = obj(UI_ROOT, LAV, OPA_COVER);
        ui_set(puff[i], P_OPA, 0);   /* shown by puffs() */
    }

    word = text(FONT_28, PALE, "PFFFT!");
    ui_set(word, P_TEXT_LETTER_SPACE, 2);
    ui_set(word, P_OPA, 0);
    ui_align(word, ALIGN_CENTER, -s / 8, -s / 5);   /* over the neck, where the air comes out */

    int32_t title = text(FONT_16, LAV, "WHOOPIE");
    ui_set(title, P_TEXT_LETTER_SPACE, 4);
    ui_align(title, ALIGN_TOP_MID, 0, h / 8);

    caption = text(FONT_16, LAV, "Loading...");
    ui_align(caption, ALIGN_BOTTOM_MID, 0, -h / 8);

    pose(0, 0, EASE_LINEAR);
    load = file_read("pfft.raw", 0, pfft, sizeof pfft);
    if (load < 0) {
        ui_set_text(caption, P_TEXT, "No pfft.raw");   /* refused at once (offline, no permission): no EV_DONE */
    }
}

GADGET_EXPORT(on_event) void on_event(int32_t type, int32_t a, int32_t b)
{
    if (type == EV_DONE && a == load) {
        pfft_bytes = b > 0 ? b & ~1 : 0;   /* whole samples */
        ui_set_text(caption, P_TEXT, pfft_bytes ? "Tap to sit" : "No pfft.raw");
    } else if (type == EV_TOUCH_DOWN || (type == EV_BUTTON && a == BUTTON_PRIMARY && b == BTN_DOWN)) {
        press();
    } else if (type == EV_SOUND && a == 0) {
        pose(0, 450, EASE_OVERSHOOT);   /* the speaker's free: it fills up again */
    }
}

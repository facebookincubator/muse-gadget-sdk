/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * The StopWatch's rim icons at a Settings > Display > Rotation row (argv[1], clockwise quarters) on the v1.0 home or
 * the classic face (argv[2]): where the turn puts them, inside the ring, GAP px from the home's Speaker, Call and its
 * hold ring, and from every shown label on their rows in the face's states (set up or not, no SDK token, a passkey);
 * clear of every read page; and hidden under the heard band only as each row expects. Every two labels showing are
 * GAP px apart. A push-to-talk call's hints (CONFIG_MUSE_REALTIME_VOICE, which the simulator itself doesn't build)
 * show with their icons, inside the ring and clear of every icon, label, Speaker, Call and a reply's page, where each
 * row and face expects them. Upright, the lines and read pages are as they'd be with no rim icons, except the
 * caption, which the power icon sits on.
 */
#undef NDEBUG
#define CONFIG_MUSE_BOARD_M5STACK_STOPWATCH_FAMILY 1
#define CONFIG_MUSE_REALTIME_VOICE 1
#include <assert.h>
#include <stdlib.h>
#include "sim_board.h"
#include "sim_platform.h"
#include "sim_services.h"
#include "../../components/muse/muse_ui.c"

#define GAP 4   /* px kept clear around a rim icon */

static muse_board_t s_copy;   /* the simulator's StopWatch, with touch off for the classic face */
extern bool g_sim_no_sdk_token;   /* sim_stubs.c: a gadget without its SDK token */
static const char *s_call_hint;   /* the yellow key's hint in a call; NULL outside one */
const char *muse_voice_call_label(void) { return s_call_hint ? "Live" : NULL; }
const char *muse_voice_call_hint(void) { return s_call_hint; }

static bool turn_copy(int quarter_turns)
{
    bool turned = sim_board_get()->set_rotation(quarter_turns);
    s_copy.talk_hint = sim_board_get()->talk_hint;
    s_copy.speaker_hint = sim_board_get()->speaker_hint;
    s_copy.power_hint = sim_board_get()->power_hint;
    return turned;
}

static lv_area_t coords(lv_obj_t *o)
{
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    return a;
}

/* At least `gap` px between a and b. */
static bool apart(lv_area_t a, lv_area_t b, int gap)
{
    return a.x2 + gap < b.x1 || b.x2 + gap < a.x1 || a.y2 + gap < b.y1 || b.y2 + gap < a.y1;
}

static bool shown(lv_obj_t *o)
{
    return !lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN);
}

/* (x, y) turned q quarters clockwise on the screen (y down): the watch's keys go round with it. */
static muse_button_hint_t turned(muse_button_hint_t h, int q)
{
    for (int i = 0; i < q; i++) {
        int16_t x = h.x;
        h.x = (int16_t)-h.y;
        h.y = x;
    }
    return h;
}

/* GAP px from the home's Speaker (its disc) and Call (its hold ring). */
static bool clear_of_buttons(lv_area_t a)
{
    for (int side = -1; side <= 1; side += 2) {
        int cx = s_w / 2 + side * s_hg.button_x, cy = s_h / 2 + s_hg.button_y;
        int r = (side < 0 ? s_hg.button_d : s_hg.call_ring_d) / 2 + GAP;
        int nx = LV_CLAMP(a.x1, cx, a.x2), ny = LV_CLAMP(a.y1, cy, a.y2);
        if ((nx - cx) * (nx - cx) + (ny - cy) * (ny - cy) < r * r) {
            return false;
        }
    }
    return true;
}

/* A label's text as drawn: from its capitals' top to its last line's bottom, as wide as its widest line. */
static lv_area_t text_box(lv_obj_t *l)
{
    lv_area_t c;
    lv_obj_get_content_coords(l, &c);
    const lv_font_t *f = lv_obj_get_style_text_font(l, 0);
    lv_point_t size;
    lv_text_get_size(&size, lv_label_get_text(l), f, lv_obj_get_style_text_letter_space(l, 0),
                     lv_obj_get_style_text_line_space(l, 0), lv_area_get_width(&c), LV_TEXT_FLAG_NONE);
    lv_font_glyph_dsc_t g;
    int cap = lv_font_get_glyph_dsc(f, &g, 'H', 0) ? f->line_height - f->base_line - (g.ofs_y + g.box_h) : 0;
    int w = size.x < lv_area_get_width(&c) ? size.x : lv_area_get_width(&c);
    lv_text_align_t align = lv_obj_get_style_text_align(l, 0);
    lv_area_t t = c;
    t.x1 = align == LV_TEXT_ALIGN_CENTER ? c.x1 + (lv_area_get_width(&c) - w) / 2
           : align == LV_TEXT_ALIGN_RIGHT ? c.x2 + 1 - w : c.x1;
    t.x2 = t.x1 + w - 1;
    t.y1 = c.y1 + cap;
    t.y2 = c.y1 + size.y - 1;
    return t;
}

/* The shown labels walk_labels found, for apart_labels. */
static struct { lv_area_t box; const char *text; lv_obj_t *obj; } s_seen[64];
static int s_nseen;

/* Every two shown labels' texts GAP px apart; the classic face's state and name lines 3 px, as upright on main (the
 * state's descenders over the name's capitals). */
static void apart_labels(const char *state)
{
    for (int i = 0; i < s_nseen; i++) {
        for (int j = i + 1; j < s_nseen; j++) {
            bool lines = (s_seen[i].obj == s_state_lbl && s_seen[j].obj == s_name_lbl) ||
                         (s_seen[i].obj == s_name_lbl && s_seen[j].obj == s_state_lbl);
            if (!apart(s_seen[i].box, s_seen[j].box, lines ? 3 : GAP)) {
                fprintf(stderr, "%s: \"%s\" (%d,%d)-(%d,%d) and \"%s\" (%d,%d)-(%d,%d) under %d px apart\n", state,
                        s_seen[i].text, (int)s_seen[i].box.x1, (int)s_seen[i].box.y1, (int)s_seen[i].box.x2,
                        (int)s_seen[i].box.y2, s_seen[j].text, (int)s_seen[j].box.x1, (int)s_seen[j].box.y1,
                        (int)s_seen[j].box.x2, (int)s_seen[j].box.y2, GAP);
                abort();
            }
        }
    }
}

/* Every shown label under o, its text GAP px beside each shown rim icon on its rows (kept for apart_labels); how
 * many there were. */
static int walk_labels(lv_obj_t *o, lv_obj_t *const icons[3], const char *state)
{
    int labels = 0;
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); i++) {
        lv_obj_t *c = lv_obj_get_child(o, (int32_t)i);
        if (c == icons[0] || c == icons[1] || c == icons[2] || !lv_obj_is_visible(c)) {
            continue;
        }
        if (lv_obj_check_type(c, &lv_label_class) && lv_label_get_text(c)[0]) {
            lv_area_t t = text_box(c);
            for (int k = 0; k < 3; k++) {
                lv_area_t b = coords(icons[k]);
                if (shown(icons[k]) && !(t.y1 > b.y2 || b.y1 > t.y2) && !apart(t, b, GAP)) {
                    fprintf(stderr, "%s: \"%s\" (%d,%d)-(%d,%d) meets rim icon %d (%d,%d)-(%d,%d)\n", state,
                            lv_label_get_text(c), (int)t.x1, (int)t.y1, (int)t.x2, (int)t.y2, k, (int)b.x1,
                            (int)b.y1, (int)b.x2, (int)b.y2);
                    abort();
                }
            }
            labels++;
            assert(s_nseen < (int)(sizeof(s_seen) / sizeof(s_seen[0])));
            s_seen[s_nseen].box = t;
            s_seen[s_nseen].obj = c;
            s_seen[s_nseen++].text = lv_label_get_text(c);
        }
        labels += walk_labels(c, icons, state);
    }
    return labels;
}

/* The label under o saying text, or NULL. */
static lv_obj_t *find_label(lv_obj_t *o, const char *text)
{
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); i++) {
        lv_obj_t *c = lv_obj_get_child(o, (int32_t)i);
        if (lv_obj_check_type(c, &lv_label_class) && !strcmp(lv_label_get_text(c), text)) {
            return c;
        }
        lv_obj_t *l = find_label(c, text);
        if (l) {
            return l;
        }
    }
    return NULL;
}

/* A call hint's lines, each centred in the label, their letters (capitals' top to the baseline) inside the ring. */
static bool lines_inside(lv_obj_t *l)
{
    lv_area_t c = coords(l);
    const lv_font_t *f = lv_obj_get_style_text_font(l, 0);
    const int lh = lv_font_get_line_height(f), base = lh - f->base_line;
    lv_font_glyph_dsc_t g;
    const int cap = lv_font_get_glyph_dsc(f, &g, 'H', 0) ? base - (g.ofs_y + g.box_h) : 0;
    char text[64];
    strlcpy(text, lv_label_get_text(l), sizeof(text));
    int y = c.y1 - s_h / 2;
    for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n"), y += lh) {
        lv_point_t sz;
        lv_text_get_size(&sz, line, f, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        int x1 = (c.x1 + c.x2 + 1 - sz.x) / 2 - s_w / 2, x2 = x1 + sz.x;
        int y1 = y + cap, y2 = y + base;
        int fx = abs(x1) > abs(x2) ? abs(x1) : abs(x2), fy = abs(y1) > abs(y2) ? abs(y1) : abs(y2);
        if (fx * fx + fy * fy > s_ring_in * s_ring_in) {
            return false;
        }
    }
    return true;
}

static bool hint_fits(lv_obj_t *l)
{
    return lines_inside(l) && (!s_home || clear_of_buttons(coords(l)));
}

/* Frames of the UI's own tick, with the simulator's clock. */
static void run_frames(int n)
{
    for (int i = 0; i < n; i++) {
        sim_time_advance_us(40000);
        lv_timer_handler();
    }
    lv_obj_update_layout(lv_screen_active());
}

static void show_reply(bool heard, float t)
{
    sim_services_set_speaker(heard);
    muse_state_set_caption("%s", "The museum opens at ten tomorrow. You can take the riverside path and stop for "
                                 "coffee along the way, then catch the ferry back before it gets dark.");
    update_status(MUSE_MODE_SPEAKING, t);
    lv_obj_update_layout(lv_screen_active());
    assert(s_answer == (heard ? ANSWER_HEARD : ANSWER_READ));
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    const int q = atoi(argv[1]);
    const bool home = !strcmp(argv[2], "home");
    assert(q >= 0 && q <= 3 && (home || !strcmp(argv[2], "classic")));
    setenv("MUSE_SIM_BOARD", "stopwatch", 1);
    sim_time_reset();
    sim_services_reset();
    lv_init();
    muse_state_init();
    s_copy = *sim_board_get();
    assert(s_copy.rim_controls && s_copy.set_rotation);
    const muse_button_hint_t upright[3] = { s_copy.talk_hint, s_copy.speaker_hint, s_copy.power_hint };
    s_copy.set_rotation = turn_copy;
    s_copy.touch = home;
    muse_board = &s_copy;
    muse_settings_set_rotation(q);
    assert(muse_ui_start() == ESP_OK);
    assert(s_home == home);
    sim_services_set_call(true);
    lv_obj_update_layout(lv_screen_active());

    lv_obj_t *const icons[3] = { s_ptt_hint, s_spk_hint, s_pwr_hint };
    const muse_button_hint_t at[3] = { muse_board->talk_hint, muse_board->speaker_hint, muse_board->power_hint };
    lv_area_t box[3];
    for (int i = 0; i < 3; i++) {
        /* Where the turn puts the key; on a turned home, moved along y only, off Speaker and Call. */
        muse_button_hint_t want = turned(upright[i], q);
        assert(at[i].align == LV_ALIGN_CENTER && at[i].x == want.x && at[i].y == want.y);
        box[i] = coords(icons[i]);
        assert(box[i].x2 - box[i].x1 + 1 == RIM_ICON_BOX && box[i].y2 - box[i].y1 + 1 == RIM_ICON_BOX);
        int dy = box[i].y1 - ((s_h - RIM_ICON_BOX) / 2 + want.y);
        assert(box[i].x1 == (s_w - RIM_ICON_BOX) / 2 + want.x && abs(dy) <= (home && q ? 20 : 0));
        /* Every corner inside the ring's inner edge. */
        for (int c = 0; c < 4; c++) {
            int x = (c & 1 ? box[i].x2 + 1 : box[i].x1) - s_w / 2, y = (c & 2 ? box[i].y2 + 1 : box[i].y1) - s_h / 2;
            assert(x * x + y * y <= s_ring_in * s_ring_in);
        }
        assert(shown(icons[i]) && (!home || clear_of_buttons(box[i])));
    }

    /* Ready, not set up, without its SDK token, and showing a passkey: every label clear of the icons. */
    static const struct { const char *name; bool paired, token; uint32_t passkey; } STATES[] = {
        { "ready", true, true, 0 }, { "not set up", false, true, 0 }, { "no SDK token", false, false, 0 },
        { "passkey", false, true, 123456 },
    };
    sim_stubs_set_clock(10, 9, false);
    for (size_t k = 0; k < sizeof(STATES) / sizeof(STATES[0]); k++) {
        sim_services_set_paired(STATES[k].paired);
        g_sim_no_sdk_token = !STATES[k].token;
        sim_services_set_ble(STATES[k].passkey ? MUSE_BLE_CONNECTED : MUSE_BLE_ADVERTISING, "MuseGadget-M5SW-43A0E4",
                             STATES[k].passkey);
        run_frames(30);
        s_nseen = 0;
        int labels = walk_labels(lv_screen_active(), icons, STATES[k].name);
        apart_labels(STATES[k].name);
        s_nseen = 0;
        labels += walk_labels(lv_layer_top(), icons, STATES[k].name);
        apart_labels(STATES[k].name);
        assert(labels >= 2);
        /* The home's set-up line: on one line as before upright, wrapped between the icons where a turn needs it. */
        lv_obj_t *state = home && !STATES[k].paired ? find_label(lv_screen_active(), STATES[k].token ? "Open Muse app"
                                                                                                     : "SDK token needed")
                                                    : NULL;
        assert(!home || STATES[k].paired || state);
        if (state && q == 0) {
            assert(lv_obj_get_style_width(state, 0) == LV_SIZE_CONTENT && lv_obj_get_height(state) < 40);
        }
    }
    sim_services_set_paired(true);
    g_sim_no_sdk_token = false;
    sim_services_set_ble(MUSE_BLE_CONNECTED, "MuseGadget-M5SW-43A0E4", 0);
    run_frames(30);

    if (!home) {
        /* The state, name and caption lines: GAP px beside any icon on their rows, each at least half its full
         * width. Upright only the caption narrows, to 224 px: the power icon's box is on its first line. */
        lv_obj_t *const lines[3] = { s_state_lbl, s_name_lbl, s_caption_lbl };
        const int full[3] = { 280, 280, CAPTION_W }, upright_w[3] = { 280, 280, 224 };
        for (int k = 0; k < 3; k++) {
            /* As wide as the line's text can run, on the rows its font takes (the state's runs below its box). */
            lv_area_t a = coords(lines[k]);
            int w = a.x2 - a.x1 + 1, text_h = lv_font_get_line_height(lv_obj_get_style_text_font(lines[k], 0));
            assert(w >= full[k] / 2 && (q || w == upright_w[k]));
            a.y2 = a.y1 + (text_h > a.y2 - a.y1 + 1 ? text_h : a.y2 - a.y1 + 1) - 1;
            for (int i = 0; i < 3; i++) {
                assert(a.y1 > box[i].y2 || box[i].y1 > a.y2 || apart(a, box[i], GAP));
            }
        }
        lv_area_t caption = coords(s_caption_lbl);
        caption.x1 = (s_w - CAPTION_W) / 2;
        caption.x2 = caption.x1 + CAPTION_W - 1;
        assert(q || !apart(caption, box[2], 0));
    }

    /* Read pages at every Text size: clear of the icons, which stay. */
    float t = 1.0f;
    for (int size = MUSE_TEXT_XSMALL; size <= MUSE_TEXT_XLARGE; size++) {
        muse_settings_set_text_size(size);
        show_reply(false, t += 1.0f);
        assert(s_read_size == size);
        lv_area_t page = coords(s_reply_lbl);
        for (int i = 0; i < 3; i++) {
            assert(apart(page, box[i], GAP) && shown(icons[i]));
        }
    }
    /* Upright, the icons move no read page: each is the page laid out with no rim icons at all. */
    if (q == 0) {
        const muse_button_hint_t rim[3] = { s_rim[0], s_rim[1], s_rim[2] };
        for (int size = MUSE_TEXT_XSMALL; size <= MUSE_TEXT_XLARGE; size++) {
            layout_read(size);
            const answer_layout_t with = s_answers[ANSWER_READ];
            memset(s_rim, 0, sizeof(s_rim));
            layout_read(size);
            const answer_layout_t *none = &s_answers[ANSWER_READ];
            assert(with.cols == none->cols && with.lines == none->lines && with.top == none->top);
            memcpy(s_rim, rim, sizeof(rim));
        }
        layout_read(MUSE_TEXT_XLARGE);
    }
    /* The heard band hides the icons it covers, and only those, while it's up: upright power; at 90° clockwise the
     * key at 5 o'clock (speaker here); upside down none (a column narrower); at 90° counterclockwise the talk key at
     * 7 o'clock and power at 4:30. */
    static const int HIDDEN[4] = { 1 << 2, 1 << 1, 0, 1 << 0 | 1 << 2 };
    show_reply(true, t += 1.0f);
    lv_area_t band = coords(s_reply_lbl);
    for (int i = 0; i < 3; i++) {
        bool under = !apart(band, box[i], 0);
        assert(!shown(icons[i]) == under && under == !!(HIDDEN[q] & 1 << i));
    }
    update_status(MUSE_MODE_IDLE, t += 1.0f);
    assert(s_answer < 0);
    for (int i = 0; i < 3; i++) {
        assert(shown(icons[i]));
    }

    /* A push-to-talk call's hints, the talk key's three and End call: each shown one inside the ring, GAP px from all
     * three rim icons (its own too) and Speaker and Call, and GAP px from every other label showing (walk_labels and
     * apart_labels below); shown exactly as SHOWN says for this row and face. The talk key's longest shows on the
     * classic face at every row, and both upright. */
    lv_obj_t *const hints[2] = { s_talk_hint_lbl, s_end_hint_lbl };
    static const char *const TALK[] = { "Release", "HOLD TO\nTALK", "HOLD TO\nINTERRUPT" };
    /* [home][row]: bit k with TALK[k] up, the talk key's shown; bit 3 + k, End call shown */
    static const int SHOWN[2][4] = { { 0x3f, 0x3f, 0x3f, 0x3f }, { 0x3f, 0x3b, 0x3f, 0x3f } };
    int got = 0;
    muse_state_set_caption("%s", "");   /* the reply's caption off the home's state line */
    run_frames(10);
    for (int k = 0; k < 3; k++) {
        s_call_hint = TALK[k];
        run_frames(3);
        for (int i = 0; i < 2; i++) {
            if (!shown(hints[i])) {
                continue;
            }
            got |= 1 << (3 * i + k);
            if (q == 0) {   /* upright, where they always were: under their icons, pushed out towards the rim */
                assert(s_call_hint_at[i].x == s_rim[i].x + (s_rim[i].x < 0 ? -CALL_HINT_OUT : CALL_HINT_OUT));
                assert(s_call_hint_at[i].y == s_rim[i].y + (s_rim[i].y < 0 ? 36 : -36));
            }
            assert(hint_fits(hints[i]));
            for (int j = 0; j < 3; j++) {
                assert(apart(text_box(hints[i]), box[j], GAP));
            }
        }
        s_nseen = 0;
        walk_labels(lv_screen_active(), icons, TALK[k]);
        apart_labels(TALK[k]);
    }
    printf("rotation %d %s: call hints shown 0x%x\n", q, argv[2], got);
    assert(got == SHOWN[home][q] && (home || (got & 4)) && (q || got == 0x3f));
    const bool idle_shown[2] = { shown(hints[0]), shown(hints[1]) };
    /* The home's locked face hides the rim icons, and their call hints with them. */
    if (home) {
        assert(muse_passcode_set("1234"));
        muse_passcode_lock_now();
        run_frames(5);
        assert(!shown(icons[0]) && !shown(icons[1]) && !shown(hints[0]) && !shown(hints[1]));
        muse_passcode_turn_off();
        run_frames(5);
        assert(shown(icons[0]) && shown(icons[1]));
        assert(shown(hints[0]) == idle_shown[0] && shown(hints[1]) == idle_shown[1]);
    }
    /* Under the heard band, a hint goes with its icon or where the band would cover it. */
    show_reply(true, t += 1.0f);
    lv_obj_update_layout(lv_screen_active());
    band = coords(s_reply_lbl);
    for (int i = 0; i < 2; i++) {
        assert(!shown(hints[i]) || (shown(icons[i]) && apart(band, coords(hints[i]), 0)));
    }
    if (q == 0) {
        assert(shown(hints[0]) && shown(hints[1]));   /* upright, neither meets the band */
    }
    printf("rotation %d %s: rim icons moved %d, %d, %d px down\n", q, argv[2],
           (int)(box[0].y1 - ((s_h - RIM_ICON_BOX) / 2 + turned(upright[0], q).y)),
           (int)(box[1].y1 - ((s_h - RIM_ICON_BOX) / 2 + turned(upright[1], q).y)),
           (int)(box[2].y1 - ((s_h - RIM_ICON_BOX) / 2 + turned(upright[2], q).y)));
    printf("rotation %d %s: call hints talk %s, end %s; with a heard reply talk %s, end %s\n", q, argv[2],
           idle_shown[0] ? "shown" : "hidden", idle_shown[1] ? "shown" : "hidden", shown(hints[0]) ? "shown" : "hidden",
           shown(hints[1]) ? "shown" : "hidden");
    s_call_hint = NULL;
    update_status(MUSE_MODE_IDLE, t += 1.0f);
    assert(!shown(hints[0]) && !shown(hints[1]));
    lv_deinit();
    return 0;
}

<!--
Copyright (c) Meta Platforms, Inc. and affiliates.

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
-->

# LVGL's own API in apps

An app can build its screen with LVGL's own calls, as LVGL's docs and
examples write them, instead of `ui_*`. Include `lvgl.h` after `gadget.h`:

```c
#include "gadget.h"
#include "lvgl.h"

GADGET_EXPORT(on_start) void on_start(void)
{
    lv_obj_t *label = lv_label_create(lv_screen_active());
    lv_label_set_text(label, "Hello");
    lv_obj_set_style_text_font(label, &lv_font_montserrat_28, 0);
    lv_obj_center(label);
}
```

The gadget runs LVGL 9.6.0 and serves about 1,000 of its functions from the
`lvgl` import module. `api/lvgl.capabilities.json` lists them;
`python3 api/gen_lvgl.py --why NAME` says why one isn't served.
`examples/stopwatch_lvgl.c` and `examples/charts_lvgl.c` are whole apps.

## What's served

- Objects: create, delete, clean, parents and children, flags and states
  (the per-flag setters too), user data.
- Position, size, alignment, scrolling, and flex and grid layouts
  (`lv_obj_set_grid_dsc_array`, `lv_obj_set_grid_cell`).
- Styles: `lv_obj_set_style_*` on an object, and shared `lv_style_t` styles
  (`lv_style_init`, `lv_style_set_*`, `lv_obj_add_style`), with their getters.
- Colours (`lv_color_hex`, `lv_palette_main`...), areas and points, and
  `lv_text_get_size`.
- Widgets: label, button, image, line, arc, bar, slider, switch, checkbox,
  roller, dropdown, textarea, keyboard, scale (not its sections or needles),
  spinner, table, chart (series, cursors, `lv_chart_set_series_values`) and
  canvas.
- Images by symbol (`LV_SYMBOL_OK`), file (`"S:/photo.png"`, the gadget's own
  files, or a path on the VM) or an `lv_image_dsc_t` in the app.
- Drawing on a canvas: `lv_canvas_init_layer`, `lv_draw_rect`,
  `lv_draw_label`, `lv_draw_line`, `lv_draw_arc`, `lv_draw_triangle` and their
  `_dsc_init`s, `lv_canvas_finish_layer`; `lv_canvas_set_px`,
  `lv_canvas_fill_bg`.
- Events: `lv_obj_add_event_cb` and its getters (`lv_event_get_code`,
  `lv_event_get_target_obj`, `lv_event_get_user_data`...), and the input
  device's (`lv_indev_get_point(lv_indev_active(), &p)`, gesture direction,
  key).
- Timers (`lv_timer_create`...) and animations (`lv_anim_t`, `lv_anim_start`,
  the `lv_anim_path_*` curves), `lv_tick_get`, `lv_rand` and LVGL's maths.
- Text: `lv_label_set_text_fmt`, `lv_snprintf`, and the getters that return
  text (`lv_label_get_text`, `lv_textarea_get_text`...).
- `lv_malloc`, `lv_strlen` and LVGL's other C library calls.

A call the gadget doesn't serve fails at link time, naming it.

## How the gadget's LVGL differs

- An `lv_obj_t *` is the object's `ui_*` handle, so the two APIs mix:
  `GADGET_LV_HANDLE(obj)` and `GADGET_LV_OBJ(handle)` convert. Never read an
  object's memory through the pointer.
- `lv_screen_active()` and `lv_layer_top()` are the app's screen. It stays
  where the gadget put it, opaque, square and untransformed, so the gadget's
  screen under it stays hidden: it can't be moved, resized, hidden or
  deleted. A call that would fade it (`lv_obj_fade_*`), make it see-through
  (opacity, background opacity, blend mode), round its corners, translate or
  transform it is refused, whether it sets the screen's own style, gives it
  a shared style or sets one it has (`ui_*` calls return `ERR_UNSUPPORTED`),
  and so is one that removes all its own styles (its parts' or a state's may
  go) or its theme, shrinks where it takes touches, stops it taking them or
  bubbles its events to the gadget's screen. Setting it as it is (`LV_OPA_COVER`, a translate of 0,
  `LV_SCALE_NONE`) or styling its parts (its scrollbar) is fine. Whatever
  else the app does to it (colours, states, styles) goes back when the app
  stops.
  `lv_display_get_horizontal_resolution(NULL)` and the vertical one give its
  size.
- Objects LVGL makes itself (a dropdown's list, a textarea's label) have no
  handle: calls that would return one return `NULL`.
- A shared style lives in the app's memory: call `lv_style_init` before using
  it. An app has up to 32 shared styles, and one object takes up to 32 of the
  app's styles (shared ones and local selectors together).
- Fonts are the gadget's: `lv_font_montserrat_14`, `_16`, `_20`, `_28` and
  `_48`. A board without one traps when it's used.
- The `ui_*` limits apply: 256 objects, text up to 4096 bytes (a label's or
  textarea's whole text included), tables up to 256 rows and 16 columns.
  Positions are kept within 4096 px; shadows, radii and dashes within 64 px.
- Drop shadows (`drop_shadow_*` styles, and a draw descriptor's
  `base.drop_shadow_*`) aren't drawn: LVGL 9.6 draws one through a layer as
  large as the whole shape, not just what's on screen. Blur (`blur_*`) isn't
  served: LVGL 9.6 copies rows past a layer a few rows high. Gradients are
  none, vertical or horizontal, from two stops or more. `lv_obj_set_style_anim`
  and `lv_style_set_anim` aren't served: LVGL would keep the animation.
- Callbacks (events, timers, animations) run just after LVGL's, on the
  app's turn: the event's getters say what it was then, it's too late to
  stop it (`lv_event_stop_bubbling` does nothing), and draw events aren't
  delivered. A held press or a scroll gives only its latest event, and a
  timer late by several periods runs once.
- An animation's `exec_cb` that's one of LVGL's functions, as in
  `(lv_anim_exec_xcb_t)lv_obj_set_x` or `lv_obj_set_style_opa`, runs on the
  gadget's side, smoothly; one of the app's own runs on its turn with the
  latest value. Paths must be LVGL's (`lv_anim_path_*`); `get_value_cb`
  isn't served. Up to 16 timers, 32 animations and 128 event callbacks.
- Text getters copy LVGL's text into the app: the pointer stays good until
  the same getter is called again.
- LVGL keeps none of the app's memory: grid tracks, line points and images
  are copied when they're set (change them by setting them again), and a
  canvas's pixels are the gadget's (RGB565 only; the buffer passed to
  `lv_canvas_set_buffer` isn't used). Images and canvases share the screen's
  pixel count; a grid has up to 8 tracks a side; a chart, 4 series and 1,024
  points (no scatter or curve charts).
- Each `lv_draw_*` call draws before it returns. Of a descriptor's pointers
  only a label's `text` and `font` are read (`bg_image_src` and the like are
  ignored), and its sizes are bounded as styles' are.
- LVGL can't refuse a call, so a call it would crash on traps the app with
  the reason (`app.status` shows it): a deleted object, the wrong widget
  (`lv_arc_set_value` on a label), a style `lv_style_init` never saw, a
  pointer outside the app's memory, a limit above, an object swapped with its
  own parent or child, a keyboard given anything but a textarea, text that
  isn't whole UTF-8 characters, a password bullet of more than one character,
  an infinite roller whose options have no height (a letter space of minus
  the line), a speed of 0 (`lv_anim_speed` below 10), more than 1000 scale
  ticks, `LV_PCT` or `LV_SIZE_CONTENT` for a part's size (a local style
  on a part other than the main one: a part's size is pixels), or text past
  the app's memory budget.
  A chart axis, arc or scale whose min equals its max runs min to min + 1.
- The text LVGL keeps counts against the budget, as `ui_*`'s does: a label's,
  a dropdown's options, an infinite roller's up to 15 times, a password beside
  a bullet for each character, a table's cells with their arrays. Text typed
  into a text area (by a person or a keyboard) stays within 4096 bytes and the
  budget too: past them it isn't added (deleting always works).

## Building

`build.py` compiles an app that includes `lvgl.h` against LVGL 9.6.0's public
headers, with `lvgl_app/lv_conf.h` (the gadget's configuration) and
`lvgl_app/gadget_lvgl.c` (stand-ins for the fonts, the text getters) and
`lvgl_app/gadget_lvgl_support.c` (callbacks, formatting, LVGL's C library
calls), declaring the functions in `api/lvgl.capabilities.json` again as
imports from `lvgl`. It fetches the headers from GitHub once into
`~/.cache/muse-gadget-sdk/`, checking each against
`api/lvgl.capabilities.json`, or uses `--lvgl DIR` (or `$GADGET_LVGL`), an LVGL
checkout at v9.6.0. Then it checks every `lvgl` import as it checks `gadget`'s.

The gadget serves the same file through `app.api` (`"file":
"lvgl.capabilities.json"`; `device.guide`'s `wasm.lvgl` says how many parts),
with `lvgl_app/`'s files in it: saved beside `build.py`, it's all an app's
build needs, which is how Muse builds them (`MUSE.md`).
`tools/muse/app.py --lvgl-api --out FILE` fetches it over USB.

## How the gadget serves it

For changing the firmware side (`components/muse_apps/`):

- `api/gen_lvgl.py` reads LVGL's headers through the wasm compiler, as an
  app sees them, and `api/lvgl.allow.txt` (headers served, denials and their
  reasons, ranges, structures apps pass), and writes the firmware's table
  `muse_apps_lvgl_table.h`, `lvgl_app/gadget_lvgl.c` and
  `api/lvgl.capabilities.json`.
- Every function is the same WAMR raw native, `lvgl_native`
  (`muse_apps_lvgl.c`), with its table entry attached: it converts and checks
  each argument by the entry's shape, then calls the function through its own
  prototype. Objects are `muse_apps_ui.c`'s, so `ui_*`'s limits and guards
  hold for both APIs.
- Callbacks (`muse_apps_lvgl_cb.c`) are kept on LVGL's task and run on the
  app's turn through two trampolines the app exports (`gadget_lvgl_cb1` and
  `_cb2`, in `lvgl_app/gadget_lvgl_support.c`), metered and type-checked like
  any callback. LVGL keeps drawing while one runs, until its first LVGL call
  takes LVGL's lock (kept until it returns, as for `on_event`). An
  animation's `exec_cb` that's one of LVGL's functions is found from the
  module's import and element sections and runs on LVGL's task.
- Charts, grids, images and canvases (`muse_apps_lvgl_draw.c`): series and
  cursors are checked handles, arrays are copied through the object table,
  and draw descriptors are read field by field by converters generated from
  clang's wasm32 record layouts.
- `app.api`'s `lvgl.capabilities.json` is built from the table, with
  `lvgl_app/`'s files embedded in the firmware.

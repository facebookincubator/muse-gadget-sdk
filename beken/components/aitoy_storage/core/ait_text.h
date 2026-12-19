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
 * Small text helpers for the storage component: a console line assembler (USB
 * serial input), a bounded JSON writer for command results, and a reader for
 * a flat JSON object's fields (command parameters). Plain C.
 */
#ifndef AIT_TEXT_H
#define AIT_TEXT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- console lines ---- */
#define AIT_LINE_MAX 200

typedef struct {
	char buf[AIT_LINE_MAX + 1];
	size_t len;
	bool overflow;          /* the line ran past AIT_LINE_MAX: dropped at its end */
	bool last_cr;           /* the previous byte was CR (CR LF ends one line) */
} ait_line_t;

void ait_line_init(ait_line_t *l);
/* Feeds one byte. Returns true when a line is complete: the line is l->buf (NUL ended, no CR/LF;
 * empty lines are not returned). Backspace and DEL take back a byte, Ctrl-C drops the line. When echo
 * is given, echo and echo_len say what to send back (at most 3 bytes). */
bool ait_line_feed(ait_line_t *l, uint8_t c, uint8_t *echo, size_t *echo_len);

/* ---- UTF-8 ---- */
/* The length of the valid UTF-8 character at p (n bytes left), 1-4, with *cp its code point; 0 if p doesn't
 * start one (a stray continuation byte, an overlong form, a surrogate, past U+10FFFF, cut short). */
size_t ait_utf8_char(const uint8_t *p, size_t n, uint32_t *cp);
/* Text from outside made safe for a log line, a caption or JSON, in place (never longer): control characters
 * (C0, DEL, C1) dropped, a tab made a space, each byte that doesn't start a valid character made '?'. */
void ait_text_clean(char *s);
/* The longest prefix of s within max bytes that doesn't cut a UTF-8 character. */
size_t ait_utf8_cut(const char *s, size_t max);

/* ---- JSON out (strings come out valid UTF-8: a byte that isn't is written as U+FFFD) ---- */
typedef struct {
	char *buf;
	size_t cap, len;
	bool overflow;
	bool comma;             /* the next value needs a comma before it */
} ait_json_t;

void ait_json_init(ait_json_t *j, char *buf, size_t cap);
void ait_json_raw(ait_json_t *j, const char *s);
void ait_json_obj(ait_json_t *j);                       /* { */
void ait_json_arr(ait_json_t *j);                       /* [ */
void ait_json_end_obj(ait_json_t *j);                   /* } */
void ait_json_end_arr(ait_json_t *j);                   /* ] */
void ait_json_key(ait_json_t *j, const char *k);        /* "k": (the value follows) */
void ait_json_str(ait_json_t *j, const char *s);
void ait_json_strn(ait_json_t *j, const char *s, size_t n);
void ait_json_int(ait_json_t *j, long long v);
void ait_json_bool(ait_json_t *j, bool v);
void ait_json_null(ait_json_t *j);
/* Done: the length. A result that didn't fit is replaced by an error result (0 if even that doesn't). */
size_t ait_json_done(ait_json_t *j);
/* A point to come back to: rewind drops what was written after the mark (an entry that didn't fit). */
typedef struct {
	size_t len;
	bool comma;
} ait_json_mark_t;
ait_json_mark_t ait_json_mark(const ait_json_t *j);
void ait_json_rewind(ait_json_t *j, ait_json_mark_t m);
/* {"ok":false,"error":{"code":code,"message":msg}} */
size_t ait_json_error(char *out, size_t cap, const char *code, const char *msg);

/* ---- JSON in: one flat object's members ---- */
typedef enum { AIT_JV_NONE = 0, AIT_JV_STRING, AIT_JV_NUMBER, AIT_JV_BOOL, AIT_JV_NULL, AIT_JV_OTHER, AIT_JV_LONG } ait_jv_t;

/* The type of member key in the object text (NULL or "" = none: AIT_JV_NONE; not an object:
 * AIT_JV_OTHER for every key). Strings are unescaped into out (cap with the NUL), never cut: one that
 * doesn't fit is AIT_JV_LONG; numbers must be integers. */
ait_jv_t ait_json_get(const char *obj, const char *key, char *out, size_t cap, long long *num, bool *b);
/* The object text parses as one JSON object. */
bool ait_json_is_object(const char *obj);

#ifdef __cplusplus
}
#endif

#endif

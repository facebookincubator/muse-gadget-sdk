// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdlib.h>
#include <string.h>

#include "tf_card.h"

static inline const char *weather_spaces(const char *p) {
    return p + strspn(p, " \t");
}

static inline bool weather_number(const char *p, char **end, int *value) {
    long n = strtol(p, end, 10);
    if (*end == p || n < -150 || n > 150) return false;
    *value = (int)n;
    return true;
}

static inline const char *weather_separator(const char *p) {
    static const char *const separators[] = {"~", "-", "～", "–", "—", "至", "到"};
    for (unsigned i = 0; i < sizeof(separators) / sizeof(separators[0]); ++i) {
        size_t size = strlen(separators[i]);
        if (!strncmp(p, separators[i], size)) return p + size;
    }
    return NULL;
}

static inline epd420_weather_icon_t weather_condition_icon(const char *condition) {
    static const struct {
        epd420_weather_icon_t icon;
        const char *terms[12];
    } conditions[] = {
        {EPD420_WEATHER_SNOW, {"雪", "snow", "sleet"}},
        {EPD420_WEATHER_RAIN, {"雨", "雷", "rain", "shower", "drizzle", "storm"}},
        {EPD420_WEATHER_FOG, {"雾", "霧", "霾", "fog", "mist", "haze"}},
        {EPD420_WEATHER_CLOUD, {"多云", "多雲", "阴", "陰", "cloud", "overcast"}},
        {EPD420_WEATHER_SUN, {"晴", "sun", "clear"}},
    };
    char lower[sizeof(((epd420_weather_day_t *)0)->condition)];
    unsigned i = 0;
    for (; condition[i] && i < sizeof(lower) - 1; ++i) {
        char c = condition[i];
        lower[i] = c >= 'A' && c <= 'Z' ? (char)(c + ('a' - 'A')) : c;
    }
    lower[i] = '\0';
    for (unsigned k = 0; k < sizeof(conditions) / sizeof(conditions[0]); ++k) {
        for (unsigned n = 0; n < 12 && conditions[k].terms[n]; ++n) {
            if (strstr(lower, conditions[k].terms[n])) return conditions[k].icon;
        }
    }
    return EPD420_WEATHER_OTHER;
}

static inline void weather_copy_span(char *out, size_t capacity, const char *p, const char *end) {
    while (end > p && (end[-1] == ' ' || end[-1] == '\t')) --end;
    size_t bytes = (size_t)(end - p);
    if (bytes >= capacity) {
        bytes = capacity - 1;
        while (bytes && ((unsigned char)p[bytes] & 0xc0) == 0x80) --bytes;
    }
    memcpy(out, p, bytes);
    out[bytes] = '\0';
}

static inline const char *weather_date(const char *p) {
    static const char *const labels[] = {
        "今天", "明天", "后天", "後天", "今日", "明日", "今", "明",
        "周一", "周二", "周三", "周四", "周五", "周六", "周日",
        "星期一", "星期二", "星期三", "星期四", "星期五", "星期六", "星期日",
        "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun",
        "Today ", "Tomorrow ",
    };
    if (*p >= '0' && *p <= '9') {
        const char *end = p + strspn(p, "0123456789");
        if (*end == '/' || *end == '-') {
            char sep = *end;
            const char *part = end + 1;
            end = part + strspn(part, "0123456789");
            if (end == part) return p;
            if (sep == '-') {
                if (*end != '-') return p;
                part = end + 1;
                end = part + strspn(part, "0123456789");
                if (end == part) return p;
            }
            return end;
        }
    }
    for (unsigned i = 0; i < sizeof(labels) / sizeof(labels[0]); ++i) {
        size_t n = strlen(labels[i]);
        if (!strncmp(p, labels[i], n)) {
            char next = p[n];
            if (n != 3 || (unsigned char)p[0] >= 128 ||
                !((next >= 'A' && next <= 'Z') || (next >= 'a' && next <= 'z'))) return p + n;
        }
    }
    return p;
}

static inline bool weather_summary_day(const char *line, epd420_weather_day_t *day, char *unit) {
    line = weather_spaces(line);
    const char *date_end = weather_date(line);
    if (date_end == line) {
        const char *colon = strchr(line, ':');
        const char *after = colon ? colon + 1 : NULL;
        if (!after) {
            colon = strstr(line, "：");
            if (colon) after = colon + strlen("：");
        }
        if (after) {
            const char *start = weather_spaces(after);
            const char *end = weather_date(start);
            if (end != start) {
                line = start;
                date_end = end;
            }
        }
    }
    if (date_end == line) return false;
    weather_copy_span(day->date, sizeof(day->date), line, date_end);
    const char *condition = weather_spaces(date_end);
    for (const char *p = condition; *p; ++p) {
        if ((*p < '0' || *p > '9') && *p != '-') continue;
        if (p > condition && p[-1] >= '0' && p[-1] <= '9') continue;
        char *end;
        if (!weather_number(p, &end, &day->low)) continue;
        const char *separator = weather_spaces(end);
        if (!strncmp(separator, "°", sizeof("°") - 1)) separator += sizeof("°") - 1;
        const char *upper = weather_separator(weather_spaces(separator));
        if (!upper || !weather_number(upper, &end, &day->high) || day->high < day->low) continue;
        if (p == condition) continue;
        weather_copy_span(day->condition, sizeof(day->condition), condition, p);
        day->icon = weather_condition_icon(day->condition);
        const char *rest = weather_spaces(end);
        if (!strncmp(rest, "°", sizeof("°") - 1)) rest = weather_spaces(rest + sizeof("°") - 1);
        if (*rest == 'C' || *rest == 'F') {
            if (*unit && *unit != *rest) return false;
            *unit = *rest++;
        } else if (!strncmp(rest, "℃", sizeof("℃") - 1)) {
            if (*unit && *unit != 'C') return false;
            *unit = 'C';
            rest += sizeof("℃") - 1;
        }
        day->rain = -1;
        const char *percent = strchr(rest, '%');
        if (percent) {
            const char *digits = percent;
            while (digits > rest && (digits[-1] == ' ' || digits[-1] == '\t')) --digits;
            const char *start = digits;
            while (start > rest && start[-1] >= '0' && start[-1] <= '9') --start;
            int rain;
            if (weather_number(start, &end, &rain) && end == digits && rain >= 0 && rain <= 100) {
                day->rain = rain;
            }
        }
        return true;
    }
    return false;
}

// Read a labeled city line or the city prefix of a valid forecast row.
static inline void epd420_weather_summary_city(const char *summary, char *city, size_t capacity) {
    static const char *const labels[] = {"City:", "City：", "城市:", "城市："};
    const char *line = weather_spaces(summary);
    const char *end = line + strcspn(line, "\r\n;|");
    for (unsigned i = 0; i < sizeof(labels) / sizeof(labels[0]); ++i) {
        size_t length = strlen(labels[i]);
        if ((size_t)(end - line) > length && !strncmp(line, labels[i], length)) {
            const char *value = weather_spaces(line + length);
            if (value < end) weather_copy_span(city, capacity, value, end);
            return;
        }
    }
    if (weather_date(line) != line) return;
    const char *separator = strchr(line, ':');
    const char *wide = strstr(line, "：");
    if (wide && (!separator || wide < separator)) separator = wide;
    if (!separator || separator >= end) return;
    const char *day_start = weather_spaces(separator + (*separator == ':' ? 1 : sizeof("：") - 1));
    epd420_weather_day_t day = {0};
    char unit = '\0';
    if (day_start < end && weather_summary_day(day_start, &day, &unit)) {
        weather_copy_span(city, capacity, line, separator);
    }
}

// The saved dashboard text is bounded and remains the source for this fallback.
static inline unsigned epd420_weather_from_summary(const char *summary, epd420_weather_t *out) {
    unsigned count = 0;
    char unit = '\0';
    bool skipped_heading = false;
    if (out) memset(out, 0, sizeof(*out));
    while (*summary) {
        const char *end = summary + strcspn(summary, "\r\n;|");
        const char *wide_sep = strstr(summary, "；");
        if (wide_sep && wide_sep < end) end = wide_sep;
        size_t length = (size_t)(end - summary);
        const char *start = weather_spaces(summary);
        if (length >= EPD420_DESK_TEXT) return 0;
        if (start < end) {
            char line[EPD420_DESK_TEXT];
            weather_copy_span(line, sizeof(line), start, end);
            epd420_weather_day_t day = {0};
            if (weather_summary_day(line, &day, &unit)) {
                if (count == EPD420_WEATHER_DAYS) return 0;
                if (out) out->days[count] = day;
                ++count;
            } else {
                if (count || skipped_heading || strpbrk(line, "0123456789")) return 0;
                skipped_heading = true;
            }
        }
        summary = end == wide_sep ? end + sizeof("；") - 1 : end + strspn(end, "\r\n;|");
    }
    if (out) out->unit = unit;
    return count;
}

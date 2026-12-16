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

#include "wifi_known.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "config_store.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "link.wifi_known";

#define SSID_KEY     "ssid"
#define PASSWORD_KEY "password"
#define AUTH_KEY     "wifi_auth"
#define HIDDEN_KEY   "wifi_hidden"
#define OTHERS_KEY   "wifi_others"
#define CHANNEL_KEY  "wifi_channel"
#define PROXY_KEY    "wifi_proxy"
#define PROXY_JSON_MAX 1280
// A trial (wifi_known_trial_begin()): the network on trial, by name, written
// last and erased first; the saved networks from before it, the first as one
// JSON record and the rest as "wifi_others" holds them.
#define TRIAL_KEY        "wifi_trial"
#define TRIAL_FIRST_KEY  "wifi_trial_f"
#define TRIAL_OTHERS_KEY "wifi_trial_o"
// A revert the trial owes (wifi_known_trial_owe_revert()), and how many times
// the network on trial was joined (wifi_known_trial_joins()).
#define TRIAL_OWED_KEY   "wifi_trial_r"
#define TRIAL_JOINS_KEY  "wifi_trial_n"
// The first network's kind, saved as "<kind>:<ssid>": bound to the name, as
// its proxy is, since older firmware (an update rolled back) changes the first
// network without knowing the key.
#define AUTH_VALUE_MAX (16 + 1 + WIFI_KNOWN_SSID_MAX + 1)

// The NVS string limit; saving drops the oldest networks until their
// credentials and proxy settings fit.
#define OTHERS_JSON_MAX 4000

static SemaphoreHandle_t s_lock;

static void lock(void) {
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock(void) {
    if (s_lock) xSemaphoreGive(s_lock);
}

static void wipe(void *buf, size_t len) {
    volatile unsigned char *p = buf;
    while (len--) *p++ = 0;
}

void wifi_known_wipe(wifi_known_list_t *list) {
    if (list) wipe(list, sizeof(*list));
}

void wifi_known_init(void) {
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
}

static bool secured(wifi_known_auth_t auth) {
    return auth == WIFI_KNOWN_AUTH_PSK || auth == WIFI_KNOWN_AUTH_SAE;
}

// Whether a proxy set up for a network of one kind may go out over one of the
// other under the same name: only between two secured ones, or two that
// aren't. An unknown kind matches nothing.
static bool same_kind(wifi_known_auth_t a, wifi_known_auth_t b) {
    bool known = a != WIFI_KNOWN_AUTH_UNKNOWN && a != WIFI_KNOWN_AUTH_UNSUPPORTED
                 && b != WIFI_KNOWN_AUTH_UNKNOWN && b != WIFI_KNOWN_AUTH_UNSUPPORTED;
    return known && secured(a) == secured(b);
}

// The kind a record saved before the kind was kept had, from its password:
// unknown with none.
static wifi_known_auth_t auth_of_password(const char *password) {
    if (!password) return WIFI_KNOWN_AUTH_UNKNOWN;
    return password[0] ? WIFI_KNOWN_AUTH_PSK : WIFI_KNOWN_AUTH_OPEN;
}

// A saved kind: one this firmware doesn't know (newer firmware's) is unknown.
static wifi_known_auth_t auth_from_saved_name(const char *name) {
    wifi_known_auth_t auth = wifi_known_auth_from_name(name);
    return auth == WIFI_KNOWN_AUTH_UNSUPPORTED ? WIFI_KNOWN_AUTH_UNKNOWN : auth;
}

static bool valid(const char *ssid, const char *password) {
    return ssid && ssid[0] && strlen(ssid) <= WIFI_KNOWN_SSID_MAX
           && strlen(password ? password : "") <= WIFI_KNOWN_PASS_MAX;
}

static int find(const wifi_known_list_t *list, const char *ssid) {
    for (int i = 0; i < list->count; i++) {
        if (strcmp(list->nets[i].ssid, ssid) == 0) return i;
    }
    return -1;
}

// Adds a network at the end, unless the list is full or already has it.
// hidden: 1, 0, or WIFI_KNOWN_HIDDEN_UNKNOWN.
static void append(wifi_known_list_t *list, const char *ssid,
                   const char *password, wifi_known_auth_t auth, int hidden) {
    if (list->count >= WIFI_KNOWN_MAX || !valid(ssid, password)
        || find(list, ssid) >= 0) {
        return;
    }
    wifi_known_net_t *net = &list->nets[list->count++];
    memset(net, 0, sizeof(*net));
    strcpy(net->ssid, ssid);
    strcpy(net->password, password ? password : "");
    net->auth = auth == WIFI_KNOWN_AUTH_UNSUPPORTED ? WIFI_KNOWN_AUTH_UNKNOWN : auth;
    net->hidden = hidden > 0;
    net->hidden_unknown = hidden == WIFI_KNOWN_HIDDEN_UNKNOWN;
}

// A saved network's visibility, as append() takes it.
static int visibility_of(const wifi_known_net_t *net) {
    return net->hidden ? 1 : net->hidden_unknown ? WIFI_KNOWN_HIDDEN_UNKNOWN : 0;
}

// Frees a parsed or built list, clearing the passwords cJSON copied.
static void delete_json(cJSON *root) {
    network_proxy_delete_json(root);
}

static void free_json_text(char *text) {
    if (!text) return;
    wipe(text, strlen(text));
    cJSON_free(text);
}

// One network as a JSON record: its name "s", "h" when hidden ("u" when
// that isn't known), its password
// "p" with its kind "a" (both left out when the kind isn't known, so it never
// reads back as an open network's) and its proxy. NULL without memory.
static cJSON *net_json(const wifi_known_net_t *net) {
    cJSON *item = cJSON_CreateObject();
    const char *auth = wifi_known_auth_name(net->auth);
    bool built = item && cJSON_AddStringToObject(item, "s", net->ssid)
                 && (!auth || (cJSON_AddStringToObject(item, "p", net->password)
                               && cJSON_AddStringToObject(item, "a", auth)))
                 && (!net->hidden || cJSON_AddTrueToObject(item, "h"))
                 && (net->hidden || !net->hidden_unknown || cJSON_AddTrueToObject(item, "u"));
    if (built && net->proxy.type != NETWORK_PROXY_OFF) {
        cJSON *proxy = network_proxy_json(&net->proxy);
        built = proxy && cJSON_AddItemToObject(item, "proxy", proxy);
        if (!built) delete_json(proxy);
    }
    if (!built) {
        delete_json(item);
        return NULL;
    }
    return item;
}

// Adds the network a JSON record (net_json) holds. One saved before the kind
// was kept takes it from its password ("p").
static void add_net_json(wifi_known_list_t *list, const cJSON *item) {
    cJSON *s = cJSON_GetObjectItemCaseSensitive(item, "s");
    cJSON *p = cJSON_GetObjectItemCaseSensitive(item, "p");
    cJSON *a = cJSON_GetObjectItemCaseSensitive(item, "a");
    if (!cJSON_IsString(s)) return;
    const char *password = cJSON_IsString(p) ? p->valuestring : NULL;
    wifi_known_auth_t auth = a ? (cJSON_IsString(a) ? auth_from_saved_name(a->valuestring)
                                                    : WIFI_KNOWN_AUTH_UNKNOWN)
                               : auth_of_password(password);
    int hidden = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(item, "h")) ? 1
                 : cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(item, "u")) ? WIFI_KNOWN_HIDDEN_UNKNOWN : 0;
    // The first network half written (a power cut while it was saved: its
    // kind or password not there yet) defers to its whole copy here, which
    // a save keeps among the others until the first is done (save_locked()).
    if (list->count && !strcmp(list->nets[0].ssid, s->valuestring)
        && !wifi_known_auth_fits(list->nets[0].auth, list->nets[0].password)
        && password && valid(s->valuestring, password) && wifi_known_auth_fits(auth, password)) {
        wifi_known_net_t *first = &list->nets[0];
        wipe(first->password, sizeof(first->password));
        strcpy(first->password, password);
        first->auth = auth;
        first->hidden = hidden == 1;
        first->hidden_unknown = hidden == WIFI_KNOWN_HIDDEN_UNKNOWN;
        network_proxy_parse(cJSON_GetObjectItemCaseSensitive(item, "proxy"), &first->proxy);
        return;
    }
    int before = list->count;
    append(list, s->valuestring, password ? password : "", auth, hidden);
    if (list->count > before) {
        network_proxy_parse(cJSON_GetObjectItemCaseSensitive(item, "proxy"),
                             &list->nets[before].proxy);
    }
}

// Adds the networks a JSON list holds. False when there's text that doesn't
// parse as one (no memory, say): what it holds wasn't read.
static bool add_nets_json(wifi_known_list_t *list, const char *text) {
    cJSON *root = cJSON_Parse(text);
    bool read = cJSON_IsArray(root);
    if (read) {
        cJSON *item;
        cJSON_ArrayForEach(item, root) add_net_json(list, item);
    }
    delete_json(root);
    return read;
}

// The first network's password and kind as saved. False when one of them is
// there but couldn't be read: the kind is then unknown, and a list saved
// from what was read would lose them. A kind saved for another name (older
// firmware changed the first network) is none: the password says.
static bool read_first(const char *ssid, char *pass, size_t cap, wifi_known_auth_t *auth) {
    char value[AUTH_VALUE_MAX] = {0};
    bool pass_read = config_get_str(PASSWORD_KEY, pass, cap);
    bool pass_there = pass_read || config_key_lookup(PASSWORD_KEY) != CONFIG_KEY_NOT_FOUND;
    bool auth_read = config_get_str(AUTH_KEY, value, sizeof(value));
    bool auth_there = auth_read || config_key_lookup(AUTH_KEY) != CONFIG_KEY_NOT_FOUND;
    if (!pass_read) pass[0] = '\0';
    char *sep = auth_read ? strchr(value, ':') : NULL;
    if (sep) *sep = '\0';
    bool ours = !auth_read || !sep || strcmp(sep + 1, ssid) == 0;
    if (auth_there && ours) {
        // Unread, or not "<kind>:<ssid>" (a newer firmware's), it's unknown.
        *auth = auth_read && sep ? auth_from_saved_name(value) : WIFI_KNOWN_AUTH_UNKNOWN;
    } else {
        *auth = auth_of_password(pass_read ? pass : NULL);
    }
    wipe(value, sizeof(value));
    return (pass_read || !pass_there) && (auth_read || !auth_there);
}

// The value saved for the first network's kind: false for a kind not saved.
static bool auth_value(const wifi_known_net_t *net, char *out, size_t cap) {
    const char *name = wifi_known_auth_name(net->auth);
    if (!name) return false;
    int n = snprintf(out, cap, "%s:%s", name, net->ssid);
    return n > 0 && (size_t)n < cap;
}

// Loads the list. False when part of it couldn't be read (no memory, or a
// read that failed): a list saved from it would drop the networks it
// missed, so update() and wifi_known_snapshot() take none.
static bool load_locked(wifi_known_list_t *list) {
    memset(list, 0, sizeof(*list));
    bool whole = true;
    bool first_unread = false;   // the first network's password or kind couldn't be read
    char ssid[WIFI_KNOWN_SSID_MAX + 1] = {0};
    char pass[WIFI_KNOWN_PASS_MAX + 1] = {0};
    char hidden[2] = {0};
    bool have_first = config_get_str(SSID_KEY, ssid, sizeof(ssid));
    if (!have_first && config_key_lookup(SSID_KEY) != CONFIG_KEY_NOT_FOUND) whole = false;
    if (have_first && ssid[0]) {
        wifi_known_auth_t auth;
        first_unread = !read_first(ssid, pass, sizeof(pass), &auth);
        // No "wifi_hidden" (or one that can't be read): whether it's hidden
        // isn't known (set up before it was stored).
        bool stored = config_get_str(HIDDEN_KEY, hidden, sizeof(hidden));
        append(list, ssid, pass, auth, !stored ? WIFI_KNOWN_HIDDEN_UNKNOWN : hidden[0] == '1');
        wipe(pass, sizeof(pass));
    }

    char *json = malloc(OTHERS_JSON_MAX);
    if (!json) {
        if (list->count) list->nets[0].proxy.type = NETWORK_PROXY_INVALID;
        ESP_LOGW(TAG, "no memory for the other saved networks");
        return false;
    }
    if (list->count && config_key_lookup(PROXY_KEY) != CONFIG_KEY_NOT_FOUND) {
        cJSON *proxy = config_get_str(PROXY_KEY, json, PROXY_JSON_MAX) ? cJSON_Parse(json) : NULL;
        cJSON *owner = cJSON_GetObjectItemCaseSensitive(proxy, "ssid");
        if (!proxy || !cJSON_IsString(owner)) {
            // Not read (no memory, say): not used, and the list isn't saved
            // over, which would put the placeholder in its place.
            list->nets[0].proxy.type = NETWORK_PROXY_INVALID;
            whole = false;
            ESP_LOGW(TAG, "couldn't read the first saved network's proxy");
        } else if (!strcmp(owner->valuestring, list->nets[0].ssid)) {
            network_proxy_parse(proxy, &list->nets[0].proxy);
        }
        // Older firmware can change the first SSID while ignoring this key.
        // Its stale proxy must never be applied to a different network.
        delete_json(proxy);
        wipe(json, OTHERS_JSON_MAX);
    }
    if (config_get_str(OTHERS_KEY, json, OTHERS_JSON_MAX)) {
        // Text that doesn't parse (the parser out of memory, say) holds
        // networks that weren't read: never saved over (as a read that
        // failed), so one failed allocation can't drop the others.
        if (json[0] && !add_nets_json(list, json)) {
            whole = false;
            ESP_LOGW(TAG, "couldn't read the other saved networks");
        }
    } else if (config_key_lookup(OTHERS_KEY) != CONFIG_KEY_NOT_FOUND) {
        whole = false;   // there, but it couldn't be read
        ESP_LOGW(TAG, "couldn't read the other saved networks");
    }
    wipe(json, OTHERS_JSON_MAX);
    free(json);
    // Unread, the first network's kind is unknown: it isn't joined, and its
    // proxy can't be used either (wifi_known_join_proxy()).
    if (first_unread && list->count) list->nets[0].proxy.type = NETWORK_PROXY_INVALID;
    return whole && !first_unread;
}

// Writes a value unless NVS already has it; *changed says which.
static bool put(const char *key, const char *value, bool *changed) {
    size_t len = strlen(value) + 2;   // one more than fits reads as different
    char *current = malloc(len);
    bool same = current && config_get_str(key, current, len)
                && strcmp(current, value) == 0;
    if (current) {
        wipe(current, len);
        free(current);
    }
    if (changed) *changed = !same;
    return same || config_set_str(key, value);
}

// These networks as a JSON list, dropping the last until it fits in
// OTHERS_JSON_MAX (*count says how many went in); NULL text for none.
static bool nets_json(const wifi_known_net_t *const *nets, int *count, char **out) {
    *out = NULL;
    while (*count > 0) {
        cJSON *root = cJSON_CreateArray();
        bool built = root != NULL;
        for (int i = 0; built && i < *count; i++) {
            cJSON *item = net_json(nets[i]);
            if (!item || !cJSON_AddItemToArray(root, item)) {
                delete_json(item);
                built = false;
            }
        }
        char *text = built ? cJSON_PrintUnformatted(root) : NULL;
        delete_json(root);
        if (!text) return false;
        if (strlen(text) < OTHERS_JSON_MAX) {
            *out = text;
            return true;
        }
        free_json_text(text);
        (*count)--;
    }
    return true;
}

// The networks after the first as JSON, or NULL if there are none. Drops the
// oldest until the text fits in OTHERS_JSON_MAX.
static bool others_json(wifi_known_list_t *list, char **out) {
    *out = NULL;
    while (list->count > 1) {
        cJSON *root = cJSON_CreateArray();
        bool built = root != NULL;
        for (int i = 1; built && i < list->count; i++) {
            cJSON *item = net_json(&list->nets[i]);
            if (!item || !cJSON_AddItemToArray(root, item)) {
                delete_json(item);
                built = false;
            }
        }
        char *text = built ? cJSON_PrintUnformatted(root) : NULL;
        delete_json(root);
        if (!text) return false;
        if (strlen(text) < OTHERS_JSON_MAX) {
            *out = text;
            return true;
        }
        free_json_text(text);
        list->count--;
        ESP_LOGW(TAG, "saved networks too long; forgetting %s",
                 list->nets[list->count].ssid);
        wipe(&list->nets[list->count], sizeof(list->nets[0]));
    }
    return true;
}

static bool erase_trial_locked(void) {
    // The name first: without it, the copies are never read.
    bool ok = config_erase_key(TRIAL_KEY);
    ok = config_erase_key(TRIAL_FIRST_KEY) && ok;
    ok = config_erase_key(TRIAL_OTHERS_KEY) && ok;
    ok = config_erase_key(TRIAL_OWED_KEY) && ok;
    return config_erase_key(TRIAL_JOINS_KEY) && ok;
}

static bool save_locked(wifi_known_list_t *list) {
    bool ok = true;
    if (list->count == 0) {
        static const char *const keys[] = {
            SSID_KEY, PASSWORD_KEY, AUTH_KEY, HIDDEN_KEY, OTHERS_KEY, CHANNEL_KEY, PROXY_KEY,
        };
        for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
            if (!config_erase_key(keys[i])) ok = false;
        }
        return ok;
    }

    // Everything that needs memory is built before anything is written: an
    // allocation failing once a different network went first would lose the
    // one it replaced (it isn't among the others yet).
    char *others = NULL;
    if (!others_json(list, &others)) {
        ESP_LOGW(TAG, "no memory to save the Wi-Fi networks");
        return false;
    }
    const wifi_known_net_t *first = &list->nets[0];
    char *proxy_text = NULL;
    if (first->proxy.type != NETWORK_PROXY_OFF) {
        cJSON *proxy = network_proxy_json(&first->proxy);
        bool built = proxy && cJSON_AddStringToObject(proxy, "ssid", first->ssid);
        proxy_text = built ? cJSON_PrintUnformatted(proxy) : NULL;
        delete_json(proxy);
        if (!proxy_text || strlen(proxy_text) >= PROXY_JSON_MAX) {
            free_json_text(proxy_text);
            free_json_text(others);
            ESP_LOGW(TAG, "couldn't save the first Wi-Fi network's proxy");
            return false;
        }
    }
    char auth_text[AUTH_VALUE_MAX];
    bool kind_saved = auth_value(first, auth_text, sizeof(auth_text));
    char stored_ssid[WIFI_KNOWN_SSID_MAX + 1] = {0};
    bool moved = !config_get_str(SSID_KEY, stored_ssid, sizeof(stored_ssid))
                 || strcmp(stored_ssid, first->ssid) != 0;
    // Another network going first takes two writes (the first network's keys,
    // then the others). Ahead of them the others hold both networks, whole
    // (the new first, the old first, and the rest), so a power cut between
    // any two writes loses neither: a first network half written reads its
    // copy there (add_net_json()).
    char *both = NULL;
    if (moved) {
        wifi_known_list_t *stored = malloc(sizeof(*stored));
        const wifi_known_net_t **nets = malloc((WIFI_KNOWN_MAX + 1) * sizeof(*nets));
        bool built = stored && nets;
        if (built) {
            (void)load_locked(stored);
            int n = 0;
            for (int i = 0; i < list->count; i++) nets[n++] = &list->nets[i];
            const wifi_known_net_t *old = stored->count ? &stored->nets[0] : NULL;
            if (old && !strcmp(old->ssid, stored_ssid) && find(list, old->ssid) < 0
                && wifi_known_auth_fits(old->auth, old->password)) {
                nets[n++] = old;
            }
            built = nets_json(nets, &n, &both);
        }
        if (stored) {
            wifi_known_wipe(stored);
            free(stored);
        }
        free(nets);
        if (!built) {
            free_json_text(proxy_text);
            free_json_text(others);
            ESP_LOGW(TAG, "no memory to save the Wi-Fi networks");
            return false;
        }
    }
    char stored[WIFI_KNOWN_PASS_MAX + 1] = {0};
    wifi_known_auth_t stored_auth;
    (void)read_first(stored_ssid, stored, sizeof(stored), &stored_auth);   // unread: unknown, which changes kind
    // A password that can't be read reads empty: only one that isn't matches.
    bool same_password = first->password[0] && strcmp(stored, first->password) == 0;
    wipe(stored, sizeof(stored));
    // The first network's proxy goes with the kind it was saved with. It goes
    // before anything else is written whenever it is dropped, the network
    // changes between secured and not, or another network becomes first, and
    // the new one is written after, so a power cut between the two never
    // leaves a proxy (and its username and password) on the other kind of
    // network (wifi_known_join_proxy()).
    bool proxy_goes = first->proxy.type == NETWORK_PROXY_OFF || moved
                      || !same_kind(stored_auth, first->auth);
    // Likewise its password and kind go when another network becomes first
    // or the kind changes, and come back kind first, password last. A power
    // cut anywhere leaves each name with its own kind or none, never another
    // (weaker) one: the old pair goes kind first where its password says the
    // same kind (open, WPA2), password first where it doesn't (OWE, WPA3,
    // which reads as OWE, or unjoinable, without one); the new name reads as
    // unknown until its kind is there, then as that kind, joinable once its
    // password fits.
    // The same network with the same password, between two kinds that both
    // take it (WPA2 heard as WPA3 alone once joined: app.c joined_kind()), has
    // only its kind rewritten: a power cut leaves it joinable as one or the
    // other, never without its password.
    bool kind_only = !moved && secured(stored_auth) && secured(first->auth) && same_password;
    bool relabel = (moved || stored_auth != first->auth) && !kind_only;
    bool kind_last = stored_auth == WIFI_KNOWN_AUTH_OWE || stored_auth == WIFI_KNOWN_AUTH_SAE;
    // Each write failing stops the ones after it.
    bool written = (!both || put(OTHERS_KEY, both, NULL))
                   && (!proxy_goes || config_erase_key(PROXY_KEY))
                   // Its visibility goes with the old name: a power cut before
                   // the new one's is written leaves it unknown (asked for by
                   // name), never the old network's "not hidden".
                   && (!moved || config_erase_key(HIDDEN_KEY))
                   && (!relabel
                       || (kind_last ? config_erase_key(PASSWORD_KEY) && config_erase_key(AUTH_KEY)
                                     : config_erase_key(AUTH_KEY) && config_erase_key(PASSWORD_KEY)))
                   && put(SSID_KEY, first->ssid, NULL);
    // The saved channel was the previous first network's.
    if (written && moved && !config_erase_key(CHANNEL_KEY)) ok = false;
    if (written) {
        written = kind_saved ? put(AUTH_KEY, auth_text, NULL) && put(PASSWORD_KEY, first->password, NULL)
                             : config_erase_key(PASSWORD_KEY) && config_erase_key(AUTH_KEY);
    }
    wipe(auth_text, sizeof(auth_text));
    free_json_text(both);
    if (!written) {
        ESP_LOGW(TAG, "saving the Wi-Fi networks failed");
        free_json_text(proxy_text);
        free_json_text(others);
        return false;
    }
    if (first->hidden ? !put(HIDDEN_KEY, "1", NULL)
                      : first->hidden_unknown ? !config_erase_key(HIDDEN_KEY)
                                        : !put(HIDDEN_KEY, "0", NULL)) {
        ok = false;
    }

    if (proxy_text && !put(PROXY_KEY, proxy_text, NULL)) ok = false;
    free_json_text(proxy_text);

    if (others) {
        if (!put(OTHERS_KEY, others, NULL)) ok = false;
        free_json_text(others);
    } else if (!config_erase_key(OTHERS_KEY)) {
        ok = false;
    }
    if (!ok) ESP_LOGW(TAG, "saving the Wi-Fi networks failed");
    return ok;
}

int wifi_known_load(wifi_known_list_t *list) {
    lock();
    (void)load_locked(list);
    unlock();
    return list->count;
}

// Loads the list, lets edit() build the new one from it, and saves that.
// edit() returns whether the change ends a trial: one that drops a network,
// which a revert must not bring back.
static bool update(bool (*edit)(const wifi_known_list_t *cur,
                                wifi_known_list_t *next, const void *arg),
                   const void *arg) {
    wifi_known_list_t *lists = malloc(2 * sizeof(*lists));
    if (!lists) {
        ESP_LOGW(TAG, "no memory to update the saved networks");
        return false;
    }
    lock();
    bool ok = load_locked(&lists[0]);
    if (ok) {
        memset(&lists[1], 0, sizeof(lists[1]));
        bool ends_trial = edit(&lists[0], &lists[1], arg);
        ok = save_locked(&lists[1]);
        if (ok && ends_trial && config_key_lookup(TRIAL_KEY) != CONFIG_KEY_NOT_FOUND
            && !erase_trial_locked()) {
            ESP_LOGW(TAG, "couldn't end the Wi-Fi trial");
        }
    } else {
        ESP_LOGW(TAG, "the saved networks couldn't all be read; not changing them");
    }
    unlock();
    wipe(lists, 2 * sizeof(*lists));
    free(lists);
    return ok;
}

typedef struct {
    const char *ssid;
    const char *password;
    wifi_known_auth_t auth;
    int hidden;
} remember_arg_t;

static bool edit_remember(const wifi_known_list_t *cur,
                          wifi_known_list_t *next, const void *arg) {
    const remember_arg_t *r = arg;
    int at = find(cur, r->ssid);
    int hidden = r->hidden != -1 ? r->hidden : at >= 0 ? visibility_of(&cur->nets[at]) : 0;
    append(next, r->ssid, r->password, r->auth, hidden);
    // A proxy set up for the network secured (or not) stays with that one:
    // its username and password must not go out over the other, which
    // nobody set a proxy up for.
    if (at >= 0 && same_kind(cur->nets[at].auth, r->auth)) {
        next->nets[0].proxy = cur->nets[at].proxy;
    }
    for (int i = 0; i < cur->count; i++) {
        int before = next->count;
        append(next, cur->nets[i].ssid, cur->nets[i].password,
               cur->nets[i].auth, visibility_of(&cur->nets[i]));
        if (next->count > before) next->nets[before].proxy = cur->nets[i].proxy;
    }
    // A trial stays: a setup's own save runs within it (wifi_known.h).
    return false;
}

bool wifi_known_remember(const char *ssid, const char *password, wifi_known_auth_t auth, int hidden) {
    if (!valid(ssid, password) || !wifi_known_auth_fits(auth, password)) return false;
    remember_arg_t arg = { ssid, password ? password : "", auth, hidden };
    return update(edit_remember, &arg);
}

static bool edit_forget(const wifi_known_list_t *cur,
                        wifi_known_list_t *next, const void *arg) {
    const char *ssid = arg;
    for (int i = 0; i < cur->count; i++) {
        if (strcmp(cur->nets[i].ssid, ssid) == 0) continue;
        int before = next->count;
        append(next, cur->nets[i].ssid, cur->nets[i].password,
               cur->nets[i].auth, visibility_of(&cur->nets[i]));
        if (next->count > before) next->nets[before].proxy = cur->nets[i].proxy;
    }
    return true;
}

bool wifi_known_forget(const char *ssid) {
    if (!ssid || !ssid[0]) return true;
    return update(edit_forget, ssid);
}

static bool edit_keep_only(const wifi_known_list_t *cur,
                           wifi_known_list_t *next, const void *arg) {
    const char *ssid = arg;
    for (int i = 0; i < cur->count; i++) {
        if (strcmp(cur->nets[i].ssid, ssid) != 0) continue;
        append(next, cur->nets[i].ssid, cur->nets[i].password,
               cur->nets[i].auth, visibility_of(&cur->nets[i]));
        if (next->count) next->nets[0].proxy = cur->nets[i].proxy;
        break;
    }
    return false;   // the trial went first (wifi_known_keep_only())
}

bool wifi_known_keep_only(const char *ssid) {
    if (!ssid || !ssid[0]) return false;
    // Saved, in a list read whole (else nothing changes); then the trial,
    // verified gone, so nothing saved before is left to go back to; then the
    // list with it alone.
    wifi_known_list_t *now = wifi_known_snapshot();
    bool saved = now && find(now, ssid) >= 0;
    wifi_known_drop(now);
    if (!saved) return false;
    lock();
    bool ok = erase_trial_locked();
    unlock();
    return ok && update(edit_keep_only, ssid);
}

// Needs nothing read: it works on a list that can't be. (On the heap, as
// every list here: callers' stacks are small.)
bool wifi_known_forget_all(void) {
    wifi_known_list_t *none = calloc(1, sizeof(*none));
    if (!none) return false;
    lock();
    bool ok = save_locked(none);
    ok = erase_trial_locked() && ok;
    unlock();
    free(none);
    return ok;
}

bool wifi_known_lookup(const char *ssid, bool *found, wifi_known_auth_t *auth) {
    *found = false;
    *auth = WIFI_KNOWN_AUTH_UNKNOWN;
    wifi_known_list_t *list = malloc(sizeof(*list));
    if (!list) return false;
    lock();
    bool whole = load_locked(list);
    unlock();
    int at = ssid ? find(list, ssid) : -1;
    if (at >= 0) {
        *found = true;
        *auth = list->nets[at].auth;
    }
    wifi_known_wipe(list);
    free(list);
    // Found among the others, it's known whatever else couldn't be read;
    // the first (whose kind may be what couldn't), or not found, only if all
    // of it was.
    return at > 0 || whole;
}

bool wifi_known_get_proxy(const char *ssid, network_proxy_config_t *out) {
    memset(out, 0, sizeof(*out));
    wifi_known_list_t *list = malloc(sizeof(*list));
    if (!list) { out->type = NETWORK_PROXY_INVALID; return false; }
    wifi_known_load(list);
    int at = find(list, ssid);
    if (at >= 0) *out = list->nets[at].proxy;
    wifi_known_wipe(list);
    free(list);
    return at >= 0;
}

wifi_known_list_t *wifi_known_snapshot(void) {
    wifi_known_list_t *list = malloc(sizeof(*list));
    if (!list) return NULL;
    lock();
    bool whole = load_locked(list);
    unlock();
    if (!whole) {
        wifi_known_drop(list);
        return NULL;
    }
    return list;
}

// Needs nothing read, as wifi_known_forget_all(): the list a setup left
// behind may be one that can't all be.
bool wifi_known_put_back(wifi_known_list_t *snapshot) {
    if (!snapshot) return true;
    lock();
    bool ok = save_locked(snapshot);
    unlock();
    wifi_known_drop(snapshot);
    return ok;
}

void wifi_known_drop(wifi_known_list_t *snapshot) {
    if (!snapshot) return;
    wifi_known_wipe(snapshot);
    free(snapshot);
}

// A trial runs: its name and the copy of the first network are there.
static bool trial_running_locked(void) {
    return config_key_lookup(TRIAL_KEY) != CONFIG_KEY_NOT_FOUND
           && config_key_lookup(TRIAL_FIRST_KEY) != CONFIG_KEY_NOT_FOUND;
}

bool wifi_known_trial_rename(const char *ssid) {
    if (!ssid || !ssid[0] || strlen(ssid) > WIFI_KNOWN_SSID_MAX) return false;
    lock();
    // Another network on trial: its joins start over.
    bool ok = !trial_running_locked()
              || (config_set_str(TRIAL_KEY, ssid) && config_erase_key(TRIAL_JOINS_KEY));
    unlock();
    return ok;
}

bool wifi_known_trial_begin(const wifi_known_list_t *before, const char *ssid) {
    if (!ssid || !ssid[0] || strlen(ssid) > WIFI_KNOWN_SSID_MAX) return false;
    lock();
    bool running = trial_running_locked();
    unlock();
    // One running already keeps its copy: the networks from before the first
    // setup Muse hasn't answered since.
    if (running) return wifi_known_trial_rename(ssid);
    if (!before || before->count == 0) return true;   // nothing to go back to
    wifi_known_list_t *copy = malloc(sizeof(*copy));
    if (!copy) return false;
    memcpy(copy, before, sizeof(*copy));
    cJSON *first = net_json(&copy->nets[0]);
    char *first_text = first ? cJSON_PrintUnformatted(first) : NULL;
    delete_json(first);
    char *others = NULL;
    bool ok = first_text && others_json(copy, &others);
    wifi_known_wipe(copy);
    free(copy);
    if (ok) {
        lock();
        // A trial before this one ends first; the name goes last, once the
        // copies it stands for are there.
        ok = erase_trial_locked()
             && (others ? config_set_str(TRIAL_OTHERS_KEY, others) : true)
             && config_set_str(TRIAL_FIRST_KEY, first_text)
             && config_set_str(TRIAL_KEY, ssid);
        unlock();
    }
    free_json_text(first_text);
    free_json_text(others);
    if (!ok) ESP_LOGW(TAG, "couldn't keep the saved networks for a Wi-Fi trial");
    return ok;
}

bool wifi_known_trial_ssid(char *ssid, size_t cap) {
    return trial_running_locked() && config_get_str(TRIAL_KEY, ssid, cap) && ssid[0];
}

bool wifi_known_trial_owe_revert(void) {
    lock();
    bool ok = trial_running_locked() && config_set_str(TRIAL_OWED_KEY, "1");
    unlock();
    return ok;
}

bool wifi_known_trial_owe_clear(void) {
    lock();
    bool ok = config_erase_key(TRIAL_OWED_KEY);
    unlock();
    return ok;
}

bool wifi_known_trial_revert_owed(void) {
    // One it can't read is owed: nothing keeps the network it's for.
    return trial_running_locked() && config_key_lookup(TRIAL_OWED_KEY) != CONFIG_KEY_NOT_FOUND;
}

int wifi_known_trial_joins(int added) {
    lock();
    char text[12] = {0};
    int joins = config_get_str(TRIAL_JOINS_KEY, text, sizeof(text)) ? atoi(text) : 0;
    if (joins < 0) joins = 0;
    if (added > 0 && trial_running_locked()) {
        joins = joins > 1000000 - added ? 1000000 : joins + added;
        snprintf(text, sizeof(text), "%d", joins);
        // Not stored: the count in hand still decides this time.
        if (!config_set_str(TRIAL_JOINS_KEY, text)) ESP_LOGW(TAG, "couldn't count a Wi-Fi trial's join");
    }
    unlock();
    return joins;
}

int wifi_known_trial_joins_read(void) {
    lock();
    char text[12] = {0};
    config_key_lookup_t found = config_key_lookup(TRIAL_JOINS_KEY);
    int joins = found == CONFIG_KEY_NOT_FOUND ? 0
                : found == CONFIG_KEY_FOUND && config_get_str(TRIAL_JOINS_KEY, text, sizeof(text)) ? atoi(text)
                : WIFI_KNOWN_TRIAL_UNSTORED;
    if (joins < 0 && joins != WIFI_KNOWN_TRIAL_UNSTORED) joins = 0;
    unlock();
    return joins;
}

int wifi_known_trial_count_joins(const char *ssid, int added) {
    char name[WIFI_KNOWN_SSID_MAX + 1];
    int joins = -1;
    lock();
    // The trial by that name only: a rename (a setup's) is under the lock too.
    // One whose name can't be read may be it: not stored, so counted again.
    bool running = ssid && trial_running_locked();
    bool named = running && config_get_str(TRIAL_KEY, name, sizeof(name));
    if (running && !named) joins = WIFI_KNOWN_TRIAL_UNSTORED;
    if (named && !strcmp(name, ssid)) {
        // A count that can't be read is never written over (with one from 0).
        char text[12] = {0};
        config_key_lookup_t found = config_key_lookup(TRIAL_JOINS_KEY);
        if (found == CONFIG_KEY_NOT_FOUND) {
            joins = 0;
        } else if (found == CONFIG_KEY_FOUND && config_get_str(TRIAL_JOINS_KEY, text, sizeof(text))) {
            joins = atoi(text);
            if (joins < 0) joins = 0;
        } else {
            joins = WIFI_KNOWN_TRIAL_UNSTORED;
        }
        if (joins >= 0 && added > 0) {
            joins = joins > 1000000 - added ? 1000000 : joins + added;
            snprintf(text, sizeof(text), "%d", joins);
            if (!config_set_str(TRIAL_JOINS_KEY, text)) {
                ESP_LOGW(TAG, "couldn't count a Wi-Fi trial's join");
                joins = WIFI_KNOWN_TRIAL_UNSTORED;
            }
        }
    }
    unlock();
    return joins;
}

bool wifi_known_trial_end(void) {
    lock();
    bool ok = erase_trial_locked();
    unlock();
    return ok;
}

bool wifi_known_trial_revert(void) {
    wifi_known_list_t *list = calloc(1, sizeof(*list));
    char *json = malloc(OTHERS_JSON_MAX);
    char name[WIFI_KNOWN_SSID_MAX + 1];
    bool ok = list && json;
    lock();
    // A trial whose name can't be read now isn't over: not put back.
    if (ok && trial_running_locked() && !wifi_known_trial_ssid(name, sizeof(name))) ok = false;
    if (ok && trial_running_locked()) {
        cJSON *first = config_get_str(TRIAL_FIRST_KEY, json, OTHERS_JSON_MAX) ? cJSON_Parse(json) : NULL;
        if (cJSON_IsObject(first)) add_net_json(list, first);
        delete_json(first);
        ok = list->count == 1;
        if (ok && config_key_lookup(TRIAL_OTHERS_KEY) != CONFIG_KEY_NOT_FOUND) {
            ok = config_get_str(TRIAL_OTHERS_KEY, json, OTHERS_JSON_MAX) && add_nets_json(list, json);
        }
        // Not read whole, or not saved: the trial stays, for another try.
        // Saved, the networks are back: copies that won't go are left for
        // the next trial, factory reset or forget_all to erase.
        ok = ok && save_locked(list);
        if (ok && !erase_trial_locked()) ESP_LOGW(TAG, "couldn't erase the Wi-Fi trial's copies");
    }
    unlock();
    if (json) {
        wipe(json, OTHERS_JSON_MAX);
        free(json);
    }
    if (list) {
        wifi_known_wipe(list);
        free(list);
    }
    if (!ok) ESP_LOGW(TAG, "couldn't put back the saved networks from before the Wi-Fi trial");
    return ok;
}

bool wifi_known_join_proxy(const char *ssid, wifi_known_auth_t auth, network_proxy_config_t *out) {
    memset(out, 0, sizeof(*out));
    wifi_known_list_t *list = malloc(sizeof(*list));
    if (!list) { out->type = NETWORK_PROXY_INVALID; return false; }
    wifi_known_load(list);
    int at = find(list, ssid);
    bool same = at >= 0 && same_kind(list->nets[at].auth, auth);
    if (same) *out = list->nets[at].proxy;
    wifi_known_wipe(list);
    free(list);
    return same;
}

bool wifi_known_set_proxy(const char *ssid, const network_proxy_config_t *proxy) {
    if (!ssid || !network_proxy_valid(proxy)) return false;
    wifi_known_list_t *list = malloc(sizeof(*list));
    if (!list) return false;
    lock();
    bool whole = load_locked(list);
    int at = whole ? find(list, ssid) : -1;
    bool ok = false;
    if (at >= 0) {
        list->nets[at].proxy = *proxy;
        if (proxy->type == NETWORK_PROXY_OFF) memset(&list->nets[at].proxy, 0, sizeof(*proxy));
        ok = save_locked(list);
    }
    unlock();
    wifi_known_wipe(list);
    free(list);
    return ok;
}

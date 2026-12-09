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

/* Host harness for mg_unlock.c (the console's open bench words): stdin
 * lines "t <us>", "auto", "take", "arm" / "disarm" (the USB
 * console's >pair.auto / >pair.auto=0),
 * "auto? <line>" (whether a Nordic UART line changes state), "remote <proven>
 * <safe> <line>" (whether a release build runs it),
 * or a Nordic UART line after "> ";
 * prints each reply. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mg_unlock.h"

int main(void)
{
    mg_unlock_t u;
    mg_unlock_init(&u);
    long long now = 1;
    char line[512], out[160];
    while (fgets(line, sizeof(line), stdin)) {
        line[strcspn(line, "\n")] = 0;
        if (!strncmp(line, "t ", 2)) now = atoll(line + 2);
        else if (!strcmp(line, "auto")) printf("auto %d\n", mg_unlock_auto_armed(&u, now));
        else if (!strcmp(line, "take")) printf("take %d\n", mg_unlock_auto_take(&u, now));
        else if (!strncmp(line, "auto? ", 6)) printf("%s\n", mg_unlock_automation_word(line + 6) ? "automation" : "diagnostic");
        else if (!strncmp(line, "remote ", 7) && strlen(line) > 11)
            printf("%s\n", mg_unlock_remote_ok(line + 11, line[7] == '1', line[9] == '1') ? "runs" : "locked");
        else if (!strcmp(line, "arm")) mg_unlock_pair_auto(&u, now, true);
        else if (!strcmp(line, "disarm")) mg_unlock_pair_auto(&u, now, false);
        else if (!strncmp(line, "> ", 2)) printf("%s\n", mg_unlock_line(&u, line + 2, now, out, sizeof(out)) ? out : "(not mine)");
        fflush(stdout);
    }
    return 0;
}

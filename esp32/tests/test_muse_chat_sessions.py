# Copyright (c) Meta Platforms, Inc. and affiliates.
# Copyright (c) 2026 Tetsuya81
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Host tests for Muse sub-session NVS store, PSRAM chat log, and session event/history helpers."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from host_cjson import cjson_dir, cjson_source  # noqa: E402
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components/muse"
JSON = cjson_dir()


class MuseChatSessions(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)

        # Fake ESP-IDF / FreeRTOS / NVS headers for host compilation.
        (out / "esp_err.h").write_text(
            "#pragma once\n"
            "typedef int esp_err_t;\n"
            "#define ESP_OK 0\n"
            "#define ESP_FAIL -1\n"
            "#define ESP_ERR_NO_MEM 0x101\n"
            "#define ESP_ERR_INVALID_ARG 0x102\n"
            "#define ESP_ERR_INVALID_STATE 0x103\n"
            "#define ESP_ERR_NOT_FOUND 0x105\n"
            "#define ESP_ERR_NVS_NOT_FOUND 0x1102\n"
        )
        (out / "esp_heap_caps.h").write_text(
            "#pragma once\n"
            "#include <stdlib.h>\n"
            "#define MALLOC_CAP_SPIRAM 1\n"
            "#define MALLOC_CAP_8BIT 2\n"
            "static inline void *heap_caps_malloc(size_t n, int c) { (void)c; return malloc(n); }\n"
            "static inline void *heap_caps_calloc(size_t n, size_t s, int c) { (void)c; return calloc(n, s); }\n"
            "static inline void *heap_caps_realloc(void *p, size_t n, int c) { (void)c; return realloc(p, n); }\n"
            "static inline void heap_caps_free(void *p) { free(p); }\n"
        )
        (out / "nvs.h").write_text(
            "#pragma once\n"
            "#include <stddef.h>\n"
            "#include \"esp_err.h\"\n"
            "typedef int nvs_handle_t;\n"
            "typedef enum { NVS_READONLY = 0, NVS_READWRITE = 1 } nvs_open_mode_t;\n"
            "esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *out);\n"
            "esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len);\n"
            "esp_err_t nvs_set_str(nvs_handle_t h, const char *key, const char *val);\n"
            "esp_err_t nvs_erase_key(nvs_handle_t h, const char *key);\n"
            "esp_err_t nvs_commit(nvs_handle_t h);\n"
            "void nvs_close(nvs_handle_t h);\n"
        )
        (out / "minimp3.h").write_text("#pragma once\ntypedef struct { int dummy; } mp3dec_t;\n")
        (out / "freertos").mkdir()
        (out / "freertos/FreeRTOS.h").write_text("#pragma once\n#define portMAX_DELAY 0\n")
        (out / "freertos/semphr.h").write_text(
            "#pragma once\n"
            "typedef void *SemaphoreHandle_t;\n"
            "static inline SemaphoreHandle_t xSemaphoreCreateMutex(void) { static int m; return &m; }\n"
            "static inline int xSemaphoreTake(SemaphoreHandle_t s, int t) { (void)s; (void)t; return 1; }\n"
            "static inline int xSemaphoreGive(SemaphoreHandle_t s) { (void)s; return 1; }\n"
        )

        # Shared in-memory fake NVS implementation for host tests.
        (out / "fake_nvs.h").write_text(
            "#pragma once\n"
            "#include <stdbool.h>\n"
            "#include \"esp_err.h\"\n"
            "void fake_nvs_reset(void);\n"
            "void fake_nvs_fail(bool all, const char *key);\n"
            "void fake_nvs_fail_erase(bool fail);\n"
            "void fake_nvs_put(const char *key, const char *val);\n"
            "bool fake_nvs_has(const char *key);\n"
            "const char *fake_nvs_get(const char *key);\n"
            "void fake_nvs_fail_get(const char *key);\n"
        )
        (out / "fake_nvs.c").write_text(r'''
#include "fake_nvs.h"
#include "nvs.h"
#include "muse_owner_keys.h"
#include <string.h>

static const char *const s_keys[] = {"chat_sid", "chat_sids"};
#define FAKE_KEYS (sizeof(s_keys) / sizeof(s_keys[0]))
static bool s_has[FAKE_KEYS];
static char s_val[FAKE_KEYS][1024];
static bool s_fail_all, s_fail_erase;
static const char *s_fail_key, *s_fail_get_key;

static int slot(const char *k)
{
    for (size_t i = 0; i < FAKE_KEYS; i++) {
        if (!strcmp(k, s_keys[i])) return (int)i;
    }
    return -1;
}

void fake_nvs_reset(void)
{
    memset(s_has, 0, sizeof(s_has));
    memset(s_val, 0, sizeof(s_val));
    s_fail_all = s_fail_erase = false;
    s_fail_key = s_fail_get_key = NULL;
}

void fake_nvs_fail_get(const char *key)
{
    s_fail_get_key = key;
}

void fake_nvs_fail(bool all, const char *key)
{
    s_fail_all = all;
    s_fail_key = key;
}

void fake_nvs_fail_erase(bool fail)
{
    s_fail_erase = fail;
}

void fake_nvs_put(const char *k, const char *v)
{
    int i = slot(k);
    strlcpy(s_val[i], v, sizeof(s_val[i]));
    s_has[i] = true;
}

const char *fake_nvs_get(const char *k)
{
    int i = slot(k);
    return s_has[i] ? s_val[i] : NULL;
}

bool fake_nvs_has(const char *k)
{
    int i = slot(k);
    return i >= 0 && s_has[i];
}

esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *out)
{
    (void)ns; (void)mode;
    *out = 1;
    return ESP_OK;
}

esp_err_t nvs_get_str(nvs_handle_t h, const char *k, char *out, size_t *len)
{
    (void)h;
    if (s_fail_get_key && !strcmp(k, s_fail_get_key)) return ESP_FAIL;
    int i = slot(k);
    if (i < 0 || !s_has[i]) return ESP_ERR_NVS_NOT_FOUND;
    size_t n = strlen(s_val[i]) + 1;
    if (*len < n) return ESP_ERR_NO_MEM;
    memcpy(out, s_val[i], n);
    *len = n;
    return ESP_OK;
}

esp_err_t nvs_set_str(nvs_handle_t h, const char *k, const char *v)
{
    (void)h;
    if (s_fail_all || (s_fail_key && !strcmp(k, s_fail_key))) return ESP_FAIL;
    int i = slot(k);
    if (i < 0) return ESP_ERR_INVALID_ARG;
    strlcpy(s_val[i], v, sizeof(s_val[i]));
    s_has[i] = true;
    return ESP_OK;
}

esp_err_t nvs_erase_key(nvs_handle_t h, const char *k)
{
    (void)h;
    if (s_fail_erase) return ESP_FAIL;
    int i = slot(k);
    if (i < 0 || !s_has[i]) return ESP_ERR_NVS_NOT_FOUND;
    s_has[i] = false;
    s_val[i][0] = '\0';
    return ESP_OK;
}

esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }
void nvs_close(nvs_handle_t h) { (void)h; }
''')

        cc = shlex.split(os.environ.get("CC", "cc"))
        san = sanitizer_flags("-fno-sanitize-recover=undefined")
        cjson_srcs = [str(p) for p in cjson_source(JSON)]
        compat = ["-include", str(ROOT / "tests/host_compat.h")]
        inc = ["-I", str(out), "-I", str(ROOT / "tests"), "-I", str(MUSE), "-I", str(JSON)]

        cjson_obj = out / "cjson.o"
        log_obj = out / "muse_chat_log.o"
        sess_obj = out / "muse_chat_sessions.o"
        ext_obj = out / "muse_chat_session_ext.o"
        nvs_obj = out / "fake_nvs.o"

        subprocess.run(cc + ["-c", *cjson_srcs, "-o", str(cjson_obj), *san], check=True)
        for src, obj in [
            (MUSE / "muse_chat_log.c", log_obj),
            (MUSE / "muse_chat_sessions.c", sess_obj),
            (MUSE / "muse_chat_session_ext.c", ext_obj),
            (out / "fake_nvs.c", nvs_obj),
        ]:
            subprocess.run(
                cc + ["-Wall", "-Wextra", "-Werror", *compat, *inc, "-c", str(src), "-o", str(obj), *san],
                check=True,
            )

        # 1) C harness testing muse_chat_sessions.c, muse_chat_log.c, and muse_chat_session_ext.c directly.
        c_src = out / "test_chat_core.c"
        c_src.write_text(r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "fake_nvs.h"
#include "muse_owner_keys.h"
#include "muse_chat_sessions.h"
#include "muse_chat_log.h"
#include "muse_chat_session_ext.h"

static int s_notified;
static void on_changed(void) { s_notified++; }

static void test_note_head_and_paths(void)
{
    char a[MUSE_NOTE_HEAD_MAX], b[MUSE_CHAT_EXT_NOTE_HEAD_MAX];
    size_t na = muse_note_head(a, sizeof(a), "gadget-1234");
    size_t nb = muse_chat_ext_note_head(b, sizeof(b), "gadget-1234", "");
    assert(na > 0 && na == nb && strcmp(a, b) == 0);
    assert(strstr(a, "session_id") == NULL);

    size_t ns = muse_chat_ext_note_head(b, sizeof(b), "gadget-1234", "stopwatch-01");
    assert(ns > na);
    char full[MUSE_CHAT_EXT_NOTE_HEAD_MAX + 32];
    snprintf(full, sizeof(full), "%sAAAA%s", b, MUSE_HATCH_NOTE_TAIL);
    cJSON *j = cJSON_Parse(full);
    assert(j != NULL);
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(j, "node_id")), "gadget-1234") == 0);
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(j, "session_id")), "stopwatch-01") == 0);
    cJSON_Delete(j);

    /* Invalid and reserved session IDs rejected. */
    assert(muse_chat_ext_note_head(b, sizeof(b), "gadget-1234", "bad id") == 0);
    assert(muse_chat_ext_note_head(b, sizeof(b), "gadget-1234", "bad\"id") == 0);
    assert(muse_chat_ext_note_head(b, sizeof(b), "gadget-1234", "Main") == 0);
    char too_long[66];
    memset(too_long, 'a', 65);
    too_long[65] = '\0';
    assert(muse_chat_ext_note_head(b, sizeof(b), "gadget-1234", too_long) == 0);
    too_long[64] = '\0';
    assert(muse_chat_ext_note_head(b, sizeof(b), "gadget-1234", too_long) > 0);

    /* History path builder always stays at limit=1 (64 KiB frame bound). */
    char path[MUSE_CHAT_EXT_HIST_PATH_MAX];
    muse_chat_ext_history_path(path, sizeof(path), "stopwatch");
    assert(strcmp(path, "/chat/history?session_id=stopwatch&limit=1") == 0);
    muse_chat_ext_history_path(path, sizeof(path), "");
    assert(strcmp(path, "/chat/history?limit=1") == 0);

    /* History buffer growth and overflow cap. */
    size_t hcap = 8, hlen = 0;
    bool hover = false;
    char *hbuf = malloc(hcap);
    assert(hbuf != NULL);
    const uint8_t chunk1[] = "0123456789abcdef";
    muse_chat_ext_hist_append(&hbuf, &hcap, &hlen, &hover, chunk1, 16, 20);
    assert(!hover && hlen == 16 && hcap == 20);
    const uint8_t chunk2[] = "ZZZZZ";
    muse_chat_ext_hist_append(&hbuf, &hcap, &hlen, &hover, chunk2, 5, 20);
    assert(hover && hlen == 19);
    free(hbuf);
}

static void test_chat_log_and_utf8(void)
{
    assert(muse_chat_log_init() == ESP_OK);
    muse_chat_log_forget();
    uint32_t ep = muse_chat_log_epoch();
    assert(ep >= 1);

    char *buf = malloc(MUSE_CHAT_LOG_POOL_CAP);
    assert(buf != NULL);
    muse_chat_msg_view_t msgs[MUSE_CHAT_LOG_MAX_MSGS];
    muse_chat_log_meta_t meta;

    muse_chat_log_upsert(ep, "stopwatch", MUSE_CHAT_ROLE_USER, "u1", "今日の天気は？", false);
    muse_chat_log_upsert(ep, "stopwatch", MUSE_CHAT_ROLE_ASSISTANT, "a1", "晴れです。", false);
    muse_chat_log_upsert(ep, "stopwatch", MUSE_CHAT_ROLE_USER, "u2", "ありがとう", false);

    /* In-place update (grow then shrink) preserves subsequent messages. */
    muse_chat_log_upsert(ep, "stopwatch", MUSE_CHAT_ROLE_ASSISTANT, "a1", "東京は晴れで最高気温は22度です。", false);
    muse_chat_log_upsert(ep, "stopwatch", MUSE_CHAT_ROLE_ASSISTANT, "a1", "快晴", false);

    /* insert_if_absent does not overwrite existing complete row, inserts when missing,
     * and respects before_id when a reply arrived before the ACK. */
    muse_chat_log_insert_if_absent(ep, "stopwatch", MUSE_CHAT_ROLE_USER, "u1", "truncated-ack", true, NULL);
    muse_chat_log_insert_if_absent(ep, "stopwatch", MUSE_CHAT_ROLE_USER, "u3", "ack-only-prompt", false, NULL);
    muse_chat_log_upsert(ep, "stopwatch", MUSE_CHAT_ROLE_ASSISTANT, "a4", "reply-before-ack", false);
    muse_chat_log_insert_if_absent(ep, "stopwatch", MUSE_CHAT_ROLE_USER, "u4", "prompt-after-reply", false, "a4");

    size_t n = muse_chat_log_read("stopwatch", &meta, msgs, MUSE_CHAT_LOG_MAX_MSGS, buf, MUSE_CHAT_LOG_POOL_CAP);
    assert(n == 6 && meta.count == 6);
    assert(strcmp(msgs[0].text, "今日の天気は？") == 0 && !msgs[0].truncated);
    assert(strcmp(msgs[1].text, "快晴") == 0);
    assert(strcmp(msgs[2].text, "ありがとう") == 0);
    assert(strcmp(msgs[3].text, "ack-only-prompt") == 0);
    assert(msgs[4].role == MUSE_CHAT_ROLE_USER && strcmp(msgs[4].text, "prompt-after-reply") == 0);
    assert(msgs[5].role == MUSE_CHAT_ROLE_ASSISTANT && strcmp(msgs[5].text, "reply-before-ack") == 0);

    /* Oversized UTF-8 prompt copy and log storage truncate on UTF-8 boundary. */
    char *big = malloc(20000);
    size_t pos = 0;
    while (pos + 3 < 19990) {
        memcpy(big + pos, "あ", 3);
        pos += 3;
    }
    big[pos] = '\0';
    bool cut = false;
    char *prompt_copy = muse_chat_ext_copy_prompt(big, &cut);
    assert(prompt_copy != NULL && cut);
    size_t plen = strlen(prompt_copy);
    assert(plen > 1024 && plen < MUSE_CHAT_LOG_MSG_MAX && plen % 3 == 0);
    free(prompt_copy);

    muse_chat_log_upsert(ep, "jp", MUSE_CHAT_ROLE_ASSISTANT, "big1", big, false);
    n = muse_chat_log_read("jp", &meta, msgs, MUSE_CHAT_LOG_MAX_MSGS, buf, MUSE_CHAT_LOG_POOL_CAP);
    assert(n == 1 && msgs[0].truncated && strlen(msgs[0].text) % 3 == 0);
    free(big);

    /* Full 24-msg log: before_id pointing at oldest drops the older row (never appends at tail),
     * while before_id pointing at an interior row evicts oldest and preserves order before anchor. */
    char id_buf[16], txt_buf[16];
    for (int i = 0; i < MUSE_CHAT_LOG_MAX_MSGS; i++) {
        snprintf(id_buf, sizeof(id_buf), "f%d", i);
        snprintf(txt_buf, sizeof(txt_buf), "msg%d", i);
        muse_chat_log_upsert(ep, "full", MUSE_CHAT_ROLE_USER, id_buf, txt_buf, false);
    }
    muse_chat_log_upsert_before(ep, "full", MUSE_CHAT_ROLE_USER, "too-old", "older-than-f0", false, "f0");
    n = muse_chat_log_read("full", &meta, msgs, MUSE_CHAT_LOG_MAX_MSGS, buf, MUSE_CHAT_LOG_POOL_CAP);
    assert(n == MUSE_CHAT_LOG_MAX_MSGS && strcmp(msgs[0].text, "msg0") == 0 && strcmp(msgs[n - 1].text, "msg23") == 0);
    muse_chat_log_upsert_before(ep, "full", MUSE_CHAT_ROLE_USER, "before-f5", "ins-f5", false, "f5");
    n = muse_chat_log_read("full", &meta, msgs, MUSE_CHAT_LOG_MAX_MSGS, buf, MUSE_CHAT_LOG_POOL_CAP);
    assert(n == MUSE_CHAT_LOG_MAX_MSGS && strcmp(msgs[0].text, "msg1") == 0);
    assert(strcmp(msgs[4].text, "ins-f5") == 0 && strcmp(msgs[5].text, "msg5") == 0);

    /* Eviction (> 24 msgs) and multi-session LRU (> 4 slots) + forget() epoch fencing. */
    muse_chat_log_forget();
    uint32_t stale_ep = ep;
    ep = muse_chat_log_epoch();
    assert(ep > stale_ep);
    /* Stale-epoch write (from an account connection before CMD_FORGET) must be rejected. */
    muse_chat_log_upsert(stale_ep, "s1", MUSE_CHAT_ROLE_ASSISTANT, "old-acct", "leak", false);
    assert(muse_chat_log_read("s1", &meta, msgs, MUSE_CHAT_LOG_MAX_MSGS, buf, MUSE_CHAT_LOG_POOL_CAP) == 0);
    for (int i = 0; i < 30; i++) {
        char id[16], txt[32];
        snprintf(id, sizeof(id), "id-%d", i);
        snprintf(txt, sizeof(txt), "msg-%d", i);
        muse_chat_log_upsert(ep, "s1", (i % 2) ? MUSE_CHAT_ROLE_ASSISTANT : MUSE_CHAT_ROLE_USER, id, txt, false);
    }
    n = muse_chat_log_read("s1", &meta, msgs, MUSE_CHAT_LOG_MAX_MSGS, buf, MUSE_CHAT_LOG_POOL_CAP);
    assert(n == MUSE_CHAT_LOG_MAX_MSGS && strcmp(msgs[0].text, "msg-6") == 0 && strcmp(msgs[n - 1].text, "msg-29") == 0);

    muse_chat_log_forget();
    ep = muse_chat_log_epoch();
    uint32_t epoch_before = 0;
    muse_chat_log_read("", &meta, NULL, 0, NULL, 0);
    epoch_before = meta.epoch;
    const char *sids[] = {"a", "b", "c", "d", "e"};
    for (int i = 0; i < 5; i++) {
        muse_chat_log_upsert(ep, sids[i], MUSE_CHAT_ROLE_USER, "x", sids[i], false);
    }
    assert(muse_chat_log_read("a", &meta, msgs, MUSE_CHAT_LOG_MAX_MSGS, buf, MUSE_CHAT_LOG_POOL_CAP) == 0);
    for (int i = 1; i < 5; i++) {
        assert(muse_chat_log_read(sids[i], &meta, msgs, MUSE_CHAT_LOG_MAX_MSGS, buf, MUSE_CHAT_LOG_POOL_CAP) == 1);
    }
    muse_chat_log_forget();
    assert(muse_chat_log_read("e", &meta, msgs, MUSE_CHAT_LOG_MAX_MSGS, buf, MUSE_CHAT_LOG_POOL_CAP) == 0);
    assert(meta.epoch > epoch_before);
    free(buf);
}

static void test_sessions_nvs(void)
{
    fake_nvs_reset();
    s_notified = 0;
    muse_chat_sessions_set_listener(on_changed);
    assert(muse_chat_sessions_init() == ESP_OK);

    char cur[MUSE_CHAT_SESSION_MAX + 1];
    char lbl[MUSE_CHAT_LABEL_MAX + 1];
    muse_chat_session_info_t list[MUSE_CHAT_SESSIONS_MAX];

    /* Fresh boot defaults to preset "stopwatch" with a generated UUID v4 persisted across reload. */
    muse_chat_session_get(cur);
    muse_chat_session_label_get(lbl);
    assert(muse_chat_session_is_uuid(cur));
    assert(strcmp(lbl, MUSE_CHAT_SESSION_DEFAULT) == 0);
    assert(muse_chat_sessions_list(list, MUSE_CHAT_SESSIONS_MAX) == 1);
    char sw_uuid[MUSE_CHAT_SESSION_MAX + 1];
    strlcpy(sw_uuid, cur, sizeof(sw_uuid));
    assert(muse_chat_sessions_init() == ESP_OK);
    muse_chat_session_get(cur);
    assert(strcmp(cur, sw_uuid) == 0);

    /* Explicit switch to Main persists "" across reload. */
    assert(muse_chat_session_set("") == ESP_OK);
    assert(s_notified == 1);
    assert(muse_chat_sessions_init() == ESP_OK);
    muse_chat_session_get(cur);
    muse_chat_session_label_get(lbl);
    assert(cur[0] == '\0' && lbl[0] == '\0');

    /* Reserved "main" alias and invalid labels rejected. */
    assert(muse_chat_session_set("bad id") == ESP_ERR_INVALID_ARG);
    assert(muse_chat_session_set("main") == ESP_ERR_INVALID_ARG);
    assert(muse_chat_session_set("Main") == ESP_ERR_INVALID_ARG);
    assert(muse_chat_session_add("MAIN") == ESP_ERR_INVALID_ARG);

    /* Auto-add with generated UUID & capacity limit (8). */
    assert(muse_chat_session_set("work-1") == ESP_OK);
    assert(s_notified == 2);
    muse_chat_session_get(cur);
    muse_chat_session_label_get(lbl);
    assert(muse_chat_session_is_uuid(cur) && strcmp(lbl, "work-1") == 0);
    const char *more[] = {"s2", "s3", "s4", "s5", "s6", "s7"};
    for (int i = 0; i < 6; i++) {
        assert(muse_chat_session_add(more[i]) == ESP_OK);
    }
    assert(muse_chat_sessions_list(list, MUSE_CHAT_SESSIONS_MAX) == 8);
    assert(muse_chat_session_add("overflow") == ESP_ERR_NO_MEM);
    assert(muse_chat_session_set("overflow") == ESP_ERR_NO_MEM);

    /* Removing active by label falls back to Main. */
    assert(muse_chat_session_remove("work-1") == ESP_OK);
    assert(s_notified == 3);
    muse_chat_session_get(cur);
    assert(cur[0] == '\0');
    assert(muse_chat_sessions_list(list, MUSE_CHAT_SESSIONS_MAX) == 7);

    /* Removing the active session when it can't be saved keeps it, in RAM and across reload. */
    assert(muse_chat_session_set("s2") == ESP_OK);
    char s2_uuid[MUSE_CHAT_SESSION_MAX + 1];
    muse_chat_session_get(s2_uuid);
    assert(muse_chat_session_is_uuid(s2_uuid));
    fake_nvs_fail(true, NULL);
    assert(muse_chat_session_remove("s2") == ESP_FAIL);
    fake_nvs_fail(false, NULL);
    muse_chat_session_get(cur);
    assert(strcmp(cur, s2_uuid) == 0 && muse_chat_sessions_list(list, MUSE_CHAT_SESSIONS_MAX) == 7);
    assert(muse_chat_sessions_init() == ESP_OK);
    muse_chat_session_get(cur);
    assert(strcmp(cur, s2_uuid) == 0 && muse_chat_sessions_list(list, MUSE_CHAT_SESSIONS_MAX) == 7);

    /* Console helper handles label, explicit label:uuid, Main, and del. */
    assert(!muse_chat_sessions_console("wake?"));
    assert(muse_chat_sessions_console("session.add=ext:11111111-1111-4111-8111-111111111111"));
    assert(muse_chat_sessions_console("session=ext"));
    muse_chat_session_get(cur);
    muse_chat_session_label_get(lbl);
    assert(strcmp(cur, "11111111-1111-4111-8111-111111111111") == 0 && strcmp(lbl, "ext") == 0);
    assert(muse_chat_sessions_console("session=Main"));
    muse_chat_session_get(cur);
    assert(cur[0] == '\0');
    assert(muse_chat_sessions_console("session.del=ext"));

    /* Unlisted UUID whose 8-char prefix matches an existing label gets a unique label. */
    assert(muse_chat_session_remove("s7") == ESP_OK);
    assert(muse_chat_session_remove("s6") == ESP_OK);
    assert(muse_chat_session_add("12345678") == ESP_OK);
    assert(muse_chat_session_set("12345678-1111-4111-8111-111111111111") == ESP_OK);
    muse_chat_session_label_get(lbl);
    assert(strcmp(lbl, "12345678") != 0 && strncmp(lbl, "12345678-", 9) == 0);
    assert(muse_chat_session_remove("12345678-1111-4111-8111-111111111111") == ESP_OK);
    assert(muse_chat_session_remove("12345678") == ESP_OK);

    /* A full existing Muse session UUID (as typed in Add session) becomes the active session. */
    assert(strlen("B557FB00-7D4B-4445-86F3-3E3CCF935B7A") == MUSE_CHAT_UUID_LEN);
    assert(!muse_chat_session_is_uuid("b557fb00-7d4b-4445-86f3-3e3ccf935b7"));
    assert(!muse_chat_session_is_uuid("b557fb00-7d4b-4445-86f3-3e3ccf935b7a0"));
    assert(muse_chat_session_set("B557FB00-7D4B-4445-86F3-3E3CCF935B7A") == ESP_OK);
    muse_chat_session_get(cur);
    muse_chat_session_label_get(lbl);
    assert(strcmp(cur, "b557fb00-7d4b-4445-86f3-3e3ccf935b7a") == 0 && strcmp(lbl, "b557fb00") == 0);
    assert(muse_chat_session_remove("b557fb00") == ESP_OK);

    /* Add session's name step: a named UUID becomes active under that name; an empty name
     * keeps the 8-char id; a name another session uses is refused. */
    assert(muse_chat_session_set_labeled("B557FB00-7D4B-4445-86F3-3E3CCF935B7A", "home") == ESP_OK);
    muse_chat_session_get(cur);
    muse_chat_session_label_get(lbl);
    assert(strcmp(cur, "b557fb00-7d4b-4445-86f3-3e3ccf935b7a") == 0 && strcmp(lbl, "home") == 0);
    assert(muse_chat_session_add_labeled("b557fb00-7d4b-4445-86f3-3e3ccf935b7a", "") == ESP_OK);
    muse_chat_session_label_get(lbl);
    assert(strcmp(lbl, "home") == 0);
    assert(muse_chat_session_add_labeled("22222222-2222-4222-8222-222222222222", "home") == ESP_ERR_INVALID_ARG);
    assert(muse_chat_session_remove("home") == ESP_OK);
    assert(muse_chat_session_set_labeled("22222222-2222-4222-8222-222222222222", "") == ESP_OK);
    muse_chat_session_label_get(lbl);
    assert(strcmp(lbl, "22222222") == 0);

    /* If selecting it can't be saved (no NVS write succeeds), the named add or rename is
     * undone, in RAM and across reload. */
    {
        muse_chat_session_info_t before[MUSE_CHAT_SESSIONS_MAX], after[MUSE_CHAT_SESSIONS_MAX];
        size_t n_before = muse_chat_sessions_list(before, MUSE_CHAT_SESSIONS_MAX);
        fake_nvs_fail(true, NULL);
        assert(muse_chat_session_set_labeled("33333333-3333-4333-8333-333333333333", "new-one") != ESP_OK);
        assert(muse_chat_session_set_labeled("22222222-2222-4222-8222-222222222222", "renamed") != ESP_OK);
        fake_nvs_fail(false, NULL);
        size_t n_after = muse_chat_sessions_list(after, MUSE_CHAT_SESSIONS_MAX);
        assert(n_after == n_before && memcmp(before, after, n_after * sizeof(after[0])) == 0);
        muse_chat_session_label_get(lbl);
        assert(strcmp(lbl, "22222222") == 0);
        assert(muse_chat_sessions_init() == ESP_OK);
        n_after = muse_chat_sessions_list(after, MUSE_CHAT_SESSIONS_MAX);
        assert(n_after == n_before && memcmp(before, after, n_after * sizeof(after[0])) == 0);
    }
    assert(muse_chat_session_remove("22222222") == ESP_OK);

    /* Account forget with failing nvs_erase_key falls back to empty overwrite and does not
     * resurrect the old account's UUID on reload. */
    assert(muse_chat_session_set("fail-erase-acct") == ESP_OK);
    char old_fail_uuid[MUSE_CHAT_SESSION_MAX + 1];
    muse_chat_session_get(old_fail_uuid);
    fake_nvs_fail_erase(true);
    muse_chat_sessions_forget();
    fake_nvs_fail_erase(false);
    assert(muse_chat_sessions_init() == ESP_OK);
    muse_chat_session_get(cur);
    assert(strcmp(cur, old_fail_uuid) != 0);

    /* Account forget clears in-memory state, notifies, and erases NVS across reboot. */
    assert(muse_chat_session_set("old-acct-sess") == ESP_OK);
    int before_n = s_notified;
    muse_chat_sessions_forget();
    muse_chat_session_get(cur);
    assert(cur[0] == '\0' && muse_chat_sessions_list(list, MUSE_CHAT_SESSIONS_MAX) == 0);
    assert(s_notified == before_n + 1);
    /* Re-init after forget must not restore old account sessions; creates fresh default UUID. */
    assert(muse_chat_sessions_init() == ESP_OK);
    muse_chat_session_get(cur);
    muse_chat_session_label_get(lbl);
    assert(muse_chat_session_is_uuid(cur) && strcmp(cur, sw_uuid) != 0);
    assert(strcmp(lbl, MUSE_CHAT_SESSION_DEFAULT) == 0);
    assert(muse_chat_sessions_list(list, MUSE_CHAT_SESSIONS_MAX) == 1);
    assert(strcmp(list[0].label, MUSE_CHAT_SESSION_DEFAULT) == 0);

    /* First-boot NVS write failure must not leave an unpersisted random UUID active. */
    fake_nvs_reset();
    fake_nvs_fail(false, "chat_sids");
    assert(muse_chat_sessions_init() != ESP_OK);
    muse_chat_session_get(cur);
    assert(cur[0] == '\0' && muse_chat_sessions_list(list, MUSE_CHAT_SESSIONS_MAX) == 0);
    fake_nvs_fail(false, NULL);
    /* and a retry starts clean, with only the default session. */
    assert(muse_chat_sessions_init() == ESP_OK);
    muse_chat_session_label_get(lbl);
    assert(strcmp(lbl, MUSE_CHAT_SESSION_DEFAULT) == 0 && muse_chat_sessions_list(list, MUSE_CHAT_SESSIONS_MAX) == 1);

    /* Sessions saved by older firmware (active session in its own key) load as they were. */
    fake_nvs_reset();
    fake_nvs_put("chat_sids", "11111111-1111-4111-8111-111111111111 home\n"
                              "B557FB00-7D4B-4445-86F3-3E3CCF935B7A work");
    fake_nvs_put("chat_sid", "b557fb00-7d4b-4445-86f3-3e3ccf935b7a");
    assert(muse_chat_sessions_init() == ESP_OK);
    muse_chat_session_get(cur);
    muse_chat_session_label_get(lbl);
    assert(strcmp(cur, "b557fb00-7d4b-4445-86f3-3e3ccf935b7a") == 0 && strcmp(lbl, "work") == 0);
    assert(muse_chat_sessions_list(list, MUSE_CHAT_SESSIONS_MAX) == 2);
    assert(strcmp(list[0].label, "home") == 0 && strcmp(list[1].label, "work") == 0);

    /* Once this firmware saves, the list key alone decides the active session: the old active
     * key only follows it for older firmware, and a stale one there (say a removed session)
     * changes nothing. */
    assert(muse_chat_session_set("home") == ESP_OK);
    assert(strcmp(fake_nvs_get("chat_sid"), "11111111-1111-4111-8111-111111111111") == 0);
    fake_nvs_put("chat_sid", "b557fb00-7d4b-4445-86f3-3e3ccf935b7a");
    assert(muse_chat_sessions_init() == ESP_OK);
    muse_chat_session_label_get(lbl);
    assert(strcmp(lbl, "home") == 0);

    /* A switch whose list can't be saved fails and stays failed across reload; failing to
     * copy it to the old active key doesn't fail it. */
    fake_nvs_fail(false, "chat_sids");
    assert(muse_chat_session_set("work") != ESP_OK);
    fake_nvs_fail(false, NULL);
    muse_chat_session_label_get(lbl);
    assert(strcmp(lbl, "home") == 0);
    assert(muse_chat_sessions_init() == ESP_OK);
    muse_chat_session_label_get(lbl);
    assert(strcmp(lbl, "home") == 0);
    fake_nvs_fail(false, "chat_sid");
    assert(muse_chat_session_set("work") == ESP_OK);
    fake_nvs_fail(false, NULL);
    assert(muse_chat_sessions_init() == ESP_OK);
    muse_chat_session_label_get(lbl);
    assert(strcmp(lbl, "work") == 0);
    assert(muse_chat_session_set("") == ESP_OK);
    assert(muse_chat_sessions_init() == ESP_OK);
    muse_chat_session_get(cur);
    assert(cur[0] == '\0' && muse_chat_sessions_list(list, MUSE_CHAT_SESSIONS_MAX) == 2);

    /* With every session removed, a stale old active key doesn't bring one back. */
    assert(muse_chat_session_set("home") == ESP_OK);
    fake_nvs_fail(false, "chat_sid");
    assert(muse_chat_session_remove("home") == ESP_OK);
    assert(muse_chat_session_remove("work") == ESP_OK);
    fake_nvs_fail(false, NULL);
    assert(muse_chat_sessions_init() == ESP_OK);
    muse_chat_session_get(cur);
    assert(cur[0] == '\0' && muse_chat_sessions_list(list, MUSE_CHAT_SESSIONS_MAX) == 0);

    /* After a downgrade, the list older firmware writes (an account change there reseeds it)
     * is what loads. */
    fake_nvs_put("chat_sids", "44444444-4444-4444-8444-444444444444 stopwatch");
    fake_nvs_put("chat_sid", "44444444-4444-4444-8444-444444444444");
    assert(muse_chat_sessions_init() == ESP_OK);
    muse_chat_session_get(cur);
    assert(strcmp(cur, "44444444-4444-4444-8444-444444444444") == 0);
    assert(muse_chat_sessions_list(list, MUSE_CHAT_SESSIONS_MAX) == 1 && strcmp(list[0].label, "stopwatch") == 0);

    /* An unreadable key fails init, and changes are refused until a later init reads it all. */
    const char *unreadable[] = {"chat_sids", "chat_sid"};
    for (int k = 0; k < 2; k++) {
        fake_nvs_reset();
        fake_nvs_put("chat_sids", "11111111-1111-4111-8111-111111111111 home\n"
                                  "22222222-2222-4222-8222-222222222222 work");
        fake_nvs_put("chat_sid", "22222222-2222-4222-8222-222222222222");
        fake_nvs_fail_get(unreadable[k]);
        assert(muse_chat_sessions_init() != ESP_OK);
        assert(muse_chat_session_set("other") == ESP_ERR_INVALID_STATE);
        assert(muse_chat_session_add("other") == ESP_ERR_INVALID_STATE);
        assert(muse_chat_session_remove("home") == ESP_ERR_INVALID_STATE);
        assert(muse_chat_session_set_labeled("33333333-3333-4333-8333-333333333333", "") ==
               ESP_ERR_INVALID_STATE);
        fake_nvs_fail_get(NULL);
        assert(muse_chat_sessions_init() == ESP_OK);
        muse_chat_session_label_get(lbl);
        assert(strcmp(lbl, "work") == 0 && muse_chat_sessions_list(list, MUSE_CHAT_SESSIONS_MAX) == 2);
    }
}

int main(void)
{
    test_note_head_and_paths();
    test_chat_log_and_utf8();
    test_sessions_nvs();
    return 0;
}
''')
        cls.c_bin = out / "test_chat_core"
        subprocess.run(
            cc + ["-Wall", "-Wextra", "-Werror", *compat, *inc, str(c_src),
                  str(log_obj), str(sess_obj), str(ext_obj), str(nvs_obj), str(cjson_obj),
                  "-o", str(cls.c_bin), *san],
            check=True,
        )

        # 2) Behavioral harness exercising muse_chat_session_ext.c directly with fake transport ops
        behav_src = out / "test_session_behavior.c"
        behav_src.write_text(r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "muse_chat_log.h"
#include "muse_chat_session_ext.h"
#include "muse_chat_sessions.h"

void fake_nvs_reset(void);
void muse_chat_session_changed(void) {}
const char *muse_chat_node_id(void) { return "gadget-test"; }

typedef struct {
    bool connected;
    bool in_turn;
    bool has_sub;
    bool sub_fail_next;
    int clear_ui_calls;
    int clear_pending_calls;
    int close_streams_calls;
    int open_sub_calls;
    int on_sub_failed_calls;
    int schedule_reconnect_calls;
    int emit_sent_calls;
    int fail_turn_calls;
    int open_hist_calls;
    int recover_calls;
    int64_t next_hist_id;
    char last_fail[64];
    char last_sub_body[128];
    char last_hist_path[256];
    char last_recovered_id[80];
    char last_recovered_text[256];
} fake_transport_t;

static void op_clear_ui(void *ctx) { ((fake_transport_t *)ctx)->clear_ui_calls++; }
static void op_clear_pending(void *ctx) { ((fake_transport_t *)ctx)->clear_pending_calls++; }
static void op_fail_turn(void *ctx, const char *why)
{
    fake_transport_t *t = (fake_transport_t *)ctx;
    t->fail_turn_calls++;
    t->in_turn = false;
    strlcpy(t->last_fail, why ? why : "", sizeof(t->last_fail));
}
static void op_emit_sent(void *ctx) { ((fake_transport_t *)ctx)->emit_sent_calls++; }
static void op_close_streams(void *ctx)
{
    fake_transport_t *t = (fake_transport_t *)ctx;
    t->close_streams_calls++;
    t->has_sub = false;
}
static bool op_open_sub(void *ctx, const char *body)
{
    fake_transport_t *t = (fake_transport_t *)ctx;
    t->open_sub_calls++;
    strlcpy(t->last_sub_body, body ? body : "", sizeof(t->last_sub_body));
    if (t->sub_fail_next) {
        t->sub_fail_next = false;
        t->has_sub = false;
        return false;
    }
    t->has_sub = true;
    return true;
}
static int64_t op_open_history(void *ctx, const char *path)
{
    fake_transport_t *t = (fake_transport_t *)ctx;
    if (!t->connected) return 0;
    t->open_hist_calls++;
    strlcpy(t->last_hist_path, path ? path : "", sizeof(t->last_hist_path));
    return ++t->next_hist_id;
}
static void op_on_sub_failed(void *ctx)
{
    fake_transport_t *t = (fake_transport_t *)ctx;
    t->on_sub_failed_calls++;
    t->connected = false;
    t->has_sub = false;
}
static void op_schedule_reconnect(void *ctx) { ((fake_transport_t *)ctx)->schedule_reconnect_calls++; }

static const muse_chat_ext_ops_t OPS = {
    op_clear_ui, op_clear_pending, op_fail_turn, op_emit_sent, op_close_streams,
    op_open_sub, op_open_history, op_on_sub_failed, op_schedule_reconnect,
};

static const char *reply_text_stub(cJSON *payload, const char *id, char **owned)
{
    (void)id;
    *owned = NULL;
    const char *s = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "display_text"));
    if (!s || !s[0]) s = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "content"));
    return s;
}

static fake_transport_t *s_recover_target;
static void recover_stub(cJSON *row, cJSON *item)
{
    (void)item;
    if (!s_recover_target) return;
    s_recover_target->recover_calls++;
    const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(row, "message_id"));
    const char *txt = cJSON_GetStringValue(cJSON_GetObjectItem(row, "display_text"));
    strlcpy(s_recover_target->last_recovered_id, id ? id : "", sizeof(s_recover_target->last_recovered_id));
    strlcpy(s_recover_target->last_recovered_text, txt ? txt : "", sizeof(s_recover_target->last_recovered_text));
}

static void feed_event(muse_chat_ext_state_t *st, const char *json)
{
    cJSON *line = cJSON_Parse(json);
    assert(line != NULL);
    const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(line, "type"));
    if (!type || strcmp(type, "event") != 0) {
        muse_chat_ext_observe_sub_ack(st, line);
        cJSON_Delete(line);
        return;
    }
    const char *ev = cJSON_GetStringValue(cJSON_GetObjectItem(line, "event"));
    cJSON *payload = cJSON_GetObjectItem(line, "payload");
    if (muse_chat_ext_event_matches(st, st->sub_session, payload, line)) {
        muse_chat_ext_log_event(st, ev, payload, line, reply_text_stub);
    }
    cJSON_Delete(line);
}

static void test_main_session_id_filtering(void)
{
    muse_chat_log_forget();
    muse_chat_ext_state_t st = {0};
    st.log_epoch = muse_chat_log_epoch();
    st.sub_session[0] = '\0';

    /* Learn Main's session_id from the subscription ack line. */
    feed_event(&st, "{\"type\":\"subscribed\",\"session_id\":\"main\"}");
    assert(strcmp(st.main_session_id, "main") == 0);

    /* Event from another chat WITHOUT is_thread:true must be rejected on Main. */
    feed_event(&st, "{\"type\":\"event\",\"event\":\"message.user\",\"seq\":1,"
                    "\"payload\":{\"session_id\":\"side\",\"message_id\":\"s1\",\"role\":\"user\",\"display_text\":\"leak\"}}");
    /* Event with is_thread:true must also be rejected on Main. */
    feed_event(&st, "{\"type\":\"event\",\"event\":\"message.user\",\"seq\":2,"
                    "\"payload\":{\"is_thread\":true,\"message_id\":\"s2\",\"role\":\"user\",\"display_text\":\"thread\"}}");
    /* Main event matching main_session_id is accepted. */
    feed_event(&st, "{\"type\":\"event\",\"event\":\"message.user\",\"seq\":3,"
                    "\"payload\":{\"session_id\":\"main\",\"message_id\":\"u1\",\"role\":\"user\",\"display_text\":\"main-ok\"}}");

    char *buf = malloc(MUSE_CHAT_LOG_POOL_CAP);
    muse_chat_msg_view_t msgs[MUSE_CHAT_LOG_MAX_MSGS];
    muse_chat_log_meta_t meta;
    size_t n = muse_chat_log_read("", &meta, msgs, MUSE_CHAT_LOG_MAX_MSGS, buf, MUSE_CHAT_LOG_POOL_CAP);
    assert(n == 1 && strcmp(msgs[0].text, "main-ok") == 0);

    /* Disconnect clears learned main_session_id; Main ACK re-learns it. */
    muse_chat_ext_on_disconnect(&st);
    assert(st.main_session_id[0] == '\0');
    st.log_epoch = muse_chat_log_epoch();
    fake_transport_t t = { .connected = true };
    cJSON *ack = cJSON_Parse("{\"message_id\":\"u2\",\"session_id\":\"main-uuid-2\"}");
    assert(muse_chat_ext_validate_ack(&st, "", ack, NULL, NULL, &OPS, &t));
    assert(strcmp(st.main_session_id, "main-uuid-2") == 0);
    cJSON_Delete(ack);

    /* Reject mismatched session_id after learning from ACK. */
    feed_event(&st, "{\"type\":\"event\",\"event\":\"message.assistant\",\"seq\":4,"
                    "\"payload\":{\"session_id\":\"other-uuid\",\"message_id\":\"r-other\",\"display_text\":\"wrong\"}}");
    n = muse_chat_log_read("", &meta, msgs, MUSE_CHAT_LOG_MAX_MSGS, buf, MUSE_CHAT_LOG_POOL_CAP);
    assert(n == 1);
    free(buf);
}

static void test_unready_user_row_then_ready(void)
{
    muse_chat_log_forget();
    muse_chat_ext_state_t st = {0};
    st.log_epoch = muse_chat_log_epoch();
    strlcpy(st.sub_session, "11111111-1111-4111-8111-111111111111", sizeof(st.sub_session));

    /* Unready voice transcriptions (u1, u2) are deferred and anchored before subsequent
     * messages so delayed ready updates land in chronological order. */
    feed_event(&st, "{\"type\":\"event\",\"event\":\"message.user\",\"seq\":10,"
                    "\"payload\":{\"session_id\":\"11111111-1111-4111-8111-111111111111\",\"is_thread\":true,"
                    "\"message_id\":\"u-voice1\",\"display_text_ready\":false,\"display_text\":\"...\"}}");
    feed_event(&st, "{\"type\":\"event\",\"event\":\"message.user\",\"seq\":11,"
                    "\"payload\":{\"session_id\":\"11111111-1111-4111-8111-111111111111\",\"is_thread\":true,"
                    "\"message_id\":\"u-voice2\",\"display_text_ready\":false,\"display_text\":\"...\"}}");
    /* Reply finishes via delta before either transcription is ready. */
    muse_chat_ext_log_assistant(&st, st.sub_session, "a-reply", "回答です", false);
    /* Ready updates arrive out of order (u2 then u1): final order must be [u1, u2, a-reply]. */
    feed_event(&st, "{\"type\":\"event\",\"event\":\"message.user\",\"seq\":11,"
                    "\"payload\":{\"session_id\":\"11111111-1111-4111-8111-111111111111\",\"is_thread\":true,"
                    "\"message_id\":\"u-voice2\",\"display_text_ready\":true,\"display_text\":\"2つ目の質問\"}}");
    feed_event(&st, "{\"type\":\"event\",\"event\":\"message.user\",\"seq\":10,"
                    "\"payload\":{\"session_id\":\"11111111-1111-4111-8111-111111111111\",\"is_thread\":true,"
                    "\"message_id\":\"u-voice1\",\"display_text_ready\":true,\"display_text\":\"1つ目の質問\"}}");

    char *buf = malloc(MUSE_CHAT_LOG_POOL_CAP);
    muse_chat_msg_view_t msgs[MUSE_CHAT_LOG_MAX_MSGS];
    muse_chat_log_meta_t meta;
    size_t n = muse_chat_log_read(st.sub_session, &meta, msgs, MUSE_CHAT_LOG_MAX_MSGS, buf, MUSE_CHAT_LOG_POOL_CAP);
    assert(n == 3);
    assert(msgs[0].role == MUSE_CHAT_ROLE_USER && strcmp(msgs[0].text, "1つ目の質問") == 0);
    assert(msgs[1].role == MUSE_CHAT_ROLE_USER && strcmp(msgs[1].text, "2つ目の質問") == 0);
    assert(msgs[2].role == MUSE_CHAT_ROLE_ASSISTANT && strcmp(msgs[2].text, "回答です") == 0);
    free(buf);
}

static void test_404_create_voice_prompt_reconcile(void)
{
    muse_chat_log_forget();
    muse_chat_ext_state_t st = {0};
    st.log_epoch = muse_chat_log_epoch();
    const char *sid = "22222222-2222-4222-8222-222222222222";
    strlcpy(st.active_session, sid, sizeof(st.active_session));
    strlcpy(st.sub_session, sid, sizeof(st.sub_session));

    fake_transport_t t = { .connected = true, .in_turn = true, .has_sub = false, .next_hist_id = 100 };
    s_recover_target = &t;
    bool retried = false;

    /* 404 arrives before ACK -> marks sub_pending_create, keeps connection alive. */
    assert(muse_chat_ext_handle_sub_404(&st, true, false, &retried, sid, 1, "", "", NULL, true, &OPS, &t));
    assert(st.sub_pending_create && !retried && t.open_sub_calls == 0);

    /* Voice-note ACK arrives with transcript -> captured as fallback, resubscribes, opens limit=1 history. */
    cJSON *ack = cJSON_Parse("{\"message_id\":\"u-v1\",\"session_id\":\"22222222-2222-4222-8222-222222222222\","
                             "\"is_thread\":true,\"transcript\":\"初回の音声質問\"}");
    char *sent_text = NULL;
    bool sent_trunc = false;
    assert(muse_chat_ext_validate_ack(&st, sid, ack, &sent_text, &sent_trunc, &OPS, &t));
    assert(sent_text != NULL && strcmp(sent_text, "初回の音声質問") == 0);
    cJSON_Delete(ack);

    muse_chat_ext_after_chat_ack(&st, sid, t.has_sub, &retried, 1, "u-v1", "", sent_text, sent_trunc, NULL, true, &OPS, &t);
    free(sent_text);
    assert(retried && !st.sub_pending_create && t.open_sub_calls == 1 && t.has_sub);
    /* History waits until Muse accepts the resubscription, so no reply can land between the two. */
    assert(t.open_hist_calls == 0 && st.hist.stream_id == 0);
    muse_chat_ext_on_sub_ready(&st, false, &OPS, &t);
    assert(strcmp(t.last_hist_path, "/chat/history?session_id=22222222-2222-4222-8222-222222222222&limit=1") == 0);
    int64_t h1 = st.hist.stream_id;
    assert(h1 != 0);

    /* Assistant row with no extractable reply text must NOT trigger recover_fn. */
    const char *hist_blank =
        "{\"ok\":true,\"result\":{\"chat_events\":["
        "{\"seq\":2,\"event_name\":\"message.assistant\",\"session_id\":\"22222222-2222-4222-8222-222222222222\","
        "\"message_id\":\"r-v1\",\"reply_to_message_id\":\"u-v1\",\"display_text\":\"\"}"
        "]}}";
    muse_chat_ext_process_history(&st, st.log_epoch, hist_blank, sid, true, "u-v1", "", NULL,
                                  reply_text_stub, recover_stub);
    assert(t.recover_calls == 0);

    /* Assistant already finished -> limit=1 recovers reply r-v1 without ever requesting limit>1. */
    const char *hist1 =
        "{\"ok\":true,\"result\":{\"chat_events\":["
        "{\"seq\":2,\"event_name\":\"message.assistant\",\"session_id\":\"22222222-2222-4222-8222-222222222222\","
        "\"message_id\":\"r-v1\",\"reply_to_message_id\":\"u-v1\",\"display_text\":\"初回返答です\"}"
        "]}}";
    int opens_before = t.open_hist_calls;
    muse_chat_ext_hist_response(&st, h1, true, hist1, true, 1, "r-v1", reply_text_stub, recover_stub);
    assert(t.recover_calls == 1 && strcmp(t.last_recovered_id, "r-v1") == 0);
    assert(st.hist.stream_id == 0 && t.open_hist_calls == opens_before);

    char *buf = malloc(MUSE_CHAT_LOG_POOL_CAP);
    muse_chat_msg_view_t msgs[MUSE_CHAT_LOG_MAX_MSGS];
    muse_chat_log_meta_t meta;
    size_t n = muse_chat_log_read(sid, &meta, msgs, MUSE_CHAT_LOG_MAX_MSGS, buf, MUSE_CHAT_LOG_POOL_CAP);
    assert(n == 2);
    assert(msgs[0].role == MUSE_CHAT_ROLE_USER && strcmp(msgs[0].text, "初回の音声質問") == 0);
    assert(msgs[1].role == MUSE_CHAT_ROLE_ASSISTANT && strcmp(msgs[1].text, "初回返答です") == 0);

    /* ACK-before-404 order also resubscribes and opens limit=1 once; a second 404 after ACK
     * returns false (drops/reconnects) instead of stalling without a subscription. */
    const char *sid2 = "33333333-3333-4333-8333-333333333333";
    strlcpy(st.sub_session, sid2, sizeof(st.sub_session));
    retried = false;
    assert(muse_chat_ext_handle_sub_404(&st, true, true, &retried, sid2, 2, "u-2", "", NULL, true, &OPS, &t));
    assert(retried && st.hist.stream_id == 0);
    muse_chat_ext_on_sub_ready(&st, false, &OPS, &t);
    assert(st.hist.stream_id != 0);
    assert(strcmp(t.last_hist_path, "/chat/history?session_id=33333333-3333-4333-8333-333333333333&limit=1") == 0);
    assert(!muse_chat_ext_handle_sub_404(&st, true, true, &retried, sid2, 2, "u-2", "", NULL, true, &OPS, &t));
    assert(!st.sub_pending_create);
    muse_chat_ext_hist_response(&st, st.hist.stream_id, false, "", true, 2, NULL, reply_text_stub, recover_stub);
    assert(st.hist.stream_id == 0);
    free(buf);
}

static void test_session_switch_and_override_lifecycle(void)
{
    fake_nvs_reset();
    assert(muse_chat_sessions_init() == ESP_OK);
    muse_chat_log_forget();
    assert(muse_chat_session_add("work") == ESP_OK);
    char sw_id[MUSE_CHAT_SESSION_MAX + 1];
    muse_chat_session_get(sw_id);
    assert(muse_chat_session_set("work") == ESP_OK);
    char work_id[MUSE_CHAT_SESSION_MAX + 1];
    muse_chat_session_get(work_id);
    assert(strcmp(sw_id, work_id) != 0);

    muse_chat_ext_state_t st = {0};
    muse_chat_ext_on_connect(&st, false);
    st.log_epoch = muse_chat_log_epoch();
    assert(strcmp(st.active_session, work_id) == 0 && strcmp(st.sub_session, work_id) == 0);

    fake_transport_t t = { .connected = true, .in_turn = true, .has_sub = true, .next_hist_id = 200 };

    /* Switch active session while mid-turn (and with a deferred backfill pending):
     * cancels turn, clears UI & pending, does not backfill old session, resubscribes to new session. */
    st.backfill_deferred = true;
    assert(muse_chat_session_set(sw_id) == ESP_OK);
    muse_chat_ext_mark_dirty(&st);
    muse_chat_ext_poll(&st, false /* in turn */, true, true, false, &OPS, &t);
    assert(t.fail_turn_calls == 1 && strcmp(t.last_fail, "SESSION CHANGED") == 0);
    assert(t.clear_ui_calls >= 1 && t.clear_pending_calls >= 1 && t.close_streams_calls == 1);
    assert(t.open_sub_calls == 1 && t.open_hist_calls == 0 && !st.backfill_deferred);
    assert(strcmp(st.active_session, sw_id) == 0 && strcmp(st.sub_session, sw_id) == 0);

    /* Switch while disconnected schedules immediate reconnect. */
    t.connected = false;
    assert(muse_chat_session_set("") == ESP_OK);
    muse_chat_ext_apply_session_change(&st, false, false, false, &OPS, &t);
    assert(t.schedule_reconnect_calls == 1 && st.active_session[0] == '\0' && st.sub_session[0] == '\0');

    /* Reopening Chat tile while idle-disconnected schedules reconnect even when session didn't change. */
    int recon_before = t.schedule_reconnect_calls;
    muse_chat_ext_apply_session_change(&st, false, false, false, &OPS, &t);
    assert(t.schedule_reconnect_calls == recon_before + 1);

    /* Offline voice note with session override switches sub for the turn; a non-change poll or
     * CMD_SET_SESSION during the override turn must NOT cancel it, and idle poll restores active. */
    t.connected = true;
    char turn_sid[MUSE_CHAT_SESSION_MAX + 1];
    uint32_t seq1 = 0, seq2 = 0;
    muse_chat_ext_prepare_turn(&st, work_id, turn_sid, &seq1, &OPS, &t);
    assert(strcmp(turn_sid, work_id) == 0 && seq1 == 1);
    assert(muse_chat_ext_ensure_turn_sub(&st, turn_sid, true, &OPS, &t));
    assert(strcmp(st.sub_session, work_id) == 0);
    int fails_before = t.fail_turn_calls;
    muse_chat_ext_mark_dirty(&st);
    assert(muse_chat_ext_is_dirty(&st));
    muse_chat_ext_poll(&st, false /* in turn */, true, true, false, &OPS, &t);
    assert(t.fail_turn_calls == fails_before && strcmp(st.sub_session, work_id) == 0);
    muse_chat_ext_prepare_turn(&st, NULL, turn_sid, &seq2, &OPS, &t);
    assert(turn_sid[0] == '\0' && seq2 == 2);
    /* While a pending late reply is armed on the overridden session, opening Chat (no active
     * change), reconnecting, and idle polling all keep that subscription and pending state intact;
     * once pending finishes, idle poll switches back to Main. */
    int pend_keep = t.clear_pending_calls;
    muse_chat_ext_apply_session_change(&st, false, true, true /* has_pending */, &OPS, &t);
    assert(t.clear_pending_calls == pend_keep && strcmp(st.sub_session, work_id) == 0);
    muse_chat_ext_on_disconnect(&st);
    muse_chat_ext_on_connect(&st, true /* has_pending */);
    st.log_epoch = muse_chat_log_epoch();
    assert(strcmp(st.sub_session, work_id) == 0 && st.active_session[0] == '\0');
    int sub_before = t.open_sub_calls;
    muse_chat_ext_poll(&st, true, true, true, true /* has_pending */, &OPS, &t);
    assert(t.open_sub_calls == sub_before && strcmp(st.sub_session, work_id) == 0);
    muse_chat_ext_poll(&st, true, true, true, false /* pending done */, &OPS, &t);
    assert(t.open_sub_calls == sub_before + 1 && st.sub_session[0] == '\0');
    assert(strcmp(t.last_sub_body, "{}") == 0);

    /* Consuming dirty change during prepare_turn clears pending replies before switching active. */
    int pend_before = t.clear_pending_calls;
    assert(muse_chat_session_set(work_id) == ESP_OK);
    muse_chat_ext_mark_dirty(&st);
    muse_chat_ext_prepare_turn(&st, NULL, turn_sid, &seq2, &OPS, &t);
    assert(t.clear_pending_calls == pend_before + 1 && strcmp(st.active_session, work_id) == 0);

    /* Wrong-session ACK emits SENT (prevents voice resend) and fails turn. */
    cJSON *bad_ack = cJSON_Parse("{\"message_id\":\"u-x\",\"session_id\":\"other\",\"is_thread\":false}");
    int sent_before = t.emit_sent_calls;
    int fail_before = t.fail_turn_calls;
    assert(!muse_chat_ext_validate_ack(&st, work_id, bad_ack, NULL, NULL, &OPS, &t));
    assert(t.emit_sent_calls == sent_before + 1);
    assert(t.fail_turn_calls == fail_before + 1 && strcmp(t.last_fail, "WRONG CHAT SESSION") == 0);
    cJSON_Delete(bad_ack);

    /* Main rejects ACKs that explicitly report is_thread:true or a conflicting session_id. */
    strlcpy(st.main_session_id, "main-id", sizeof(st.main_session_id));
    cJSON *thread_ack = cJSON_Parse("{\"message_id\":\"u-t\",\"session_id\":\"other\",\"is_thread\":true}");
    assert(!muse_chat_ext_validate_ack(&st, "", thread_ack, NULL, NULL, &OPS, &t));
    cJSON_Delete(thread_ack);
    cJSON *wrong_main = cJSON_Parse("{\"message_id\":\"u-w\",\"session_id\":\"other-main\"}");
    assert(!muse_chat_ext_validate_ack(&st, "", wrong_main, NULL, NULL, &OPS, &t));
    cJSON_Delete(wrong_main);
    cJSON *bare_ack = cJSON_Parse("{\"message_id\":\"u-ok\"}");
    assert(muse_chat_ext_validate_ack(&st, "", bare_ack, NULL, NULL, &OPS, &t));
    cJSON_Delete(bare_ack);

    /* Account forget clears epoch, main_session_id, and chat log. */
    muse_chat_log_upsert(st.log_epoch, "", MUSE_CHAT_ROLE_USER, "u-old", "old", false);
    muse_chat_ext_on_forget(&st);
    assert(st.log_epoch == 0 && st.main_session_id[0] == '\0');
    char *buf = malloc(MUSE_CHAT_LOG_POOL_CAP);
    muse_chat_msg_view_t msgs[MUSE_CHAT_LOG_MAX_MSGS];
    muse_chat_log_meta_t meta;
    assert(muse_chat_log_read("", &meta, msgs, MUSE_CHAT_LOG_MAX_MSGS, buf, MUSE_CHAT_LOG_POOL_CAP) == 0);
    free(buf);
}

static void test_backfill_ordering_and_deferral(void)
{
    muse_chat_log_forget();
    muse_chat_ext_state_t st = {0};
    st.log_epoch = muse_chat_log_epoch();
    const char *sid = "44444444-4444-4444-8444-444444444444";
    strlcpy(st.active_session, sid, sizeof(st.active_session));
    strlcpy(st.sub_session, sid, sizeof(st.sub_session));
    fake_transport_t t = { .connected = true, .has_sub = true, .next_hist_id = 300 };

    /* Sub open mid-turn defers backfill until next idle poll (avoids stream slot reuse in turn_finish). */
    muse_chat_ext_on_sub_ready(&st, false, &OPS, &t);
    assert(st.backfill_deferred && t.open_hist_calls == 0);
    muse_chat_ext_poll(&st, true, true, true, false, &OPS, &t);
    assert(!st.backfill_deferred && t.open_hist_calls == 1 && st.hist.stream_id != 0);

    /* Racing live event A arrives before backfill [X, A(stale), B] -> preserves [X, A(live), B]. */
    feed_event(&st, "{\"type\":\"event\",\"event\":\"message.user\",\"seq\":10,"
                    "\"payload\":{\"session_id\":\"44444444-4444-4444-8444-444444444444\",\"is_thread\":true,"
                    "\"message_id\":\"live-A\",\"display_text\":\"ライブA\"}}");
    const char *bf =
        "{\"ok\":true,\"result\":{\"chat_events\":["
        "{\"event_name\":\"message.user\",\"session_id\":\"44444444-4444-4444-8444-444444444444\",\"message_id\":\"old-X\",\"display_text\":\"過去X\"},"
        "{\"event_name\":\"message.user\",\"session_id\":\"44444444-4444-4444-8444-444444444444\",\"message_id\":\"live-A\",\"display_text\":\"古いA\"},"
        "{\"event_name\":\"message.assistant\",\"session_id\":\"44444444-4444-4444-8444-444444444444\",\"message_id\":\"after-B\",\"display_text\":\"後続B[[hatch_widget:w1]]\"}"
        "]}}";
    muse_chat_ext_hist_response(&st, st.hist.stream_id, true, bf, false, 0, NULL, reply_text_stub, NULL);
    assert(st.hist.stream_id == 0);

    char *buf = malloc(MUSE_CHAT_LOG_POOL_CAP);
    muse_chat_msg_view_t msgs[MUSE_CHAT_LOG_MAX_MSGS];
    muse_chat_log_meta_t meta;
    size_t n = muse_chat_log_read(sid, &meta, msgs, MUSE_CHAT_LOG_MAX_MSGS, buf, MUSE_CHAT_LOG_POOL_CAP);
    assert(n == 3);
    assert(strcmp(msgs[0].text, "過去X") == 0);
    assert(strcmp(msgs[1].text, "ライブA") == 0);
    assert(strcmp(msgs[2].text, "後続B") == 0);

    /* History response with conflicting enclosing session_id is rejected even when items omit session_id. */
    muse_chat_ext_on_sub_ready(&st, true, &OPS, &t);
    const char *wrong_env =
        "{\"ok\":true,\"result\":{\"session_id\":\"99999999-9999-4999-8999-999999999999\","
        "\"chat_events\":[{\"event_name\":\"message.assistant\",\"message_id\":\"leak-env\",\"display_text\":\"他チャット\"}]}}";
    muse_chat_ext_hist_response(&st, st.hist.stream_id, true, wrong_env, false, 0, NULL, reply_text_stub, NULL);
    n = muse_chat_log_read(sid, &meta, msgs, MUSE_CHAT_LOG_MAX_MSGS, buf, MUSE_CHAT_LOG_POOL_CAP);
    assert(n == 3);

    /* Racing limit=1 backfill returning a NEWER message (seq=11) than live A (seq=10) keeps [A, B],
     * whereas an OLDER message (seq=9) is inserted before live A as [X, A]. */
    const char *sid_ord = "55555555-5555-4555-8555-555555555555";
    strlcpy(st.sub_session, sid_ord, sizeof(st.sub_session));
    muse_chat_ext_on_sub_ready(&st, true, &OPS, &t);
    feed_event(&st, "{\"type\":\"event\",\"event\":\"message.user\",\"seq\":10,"
                    "\"payload\":{\"session_id\":\"55555555-5555-4555-8555-555555555555\",\"is_thread\":true,"
                    "\"message_id\":\"live-10\",\"display_text\":\"ライブ10\"}}");
    const char *newer_bf =
        "{\"ok\":true,\"result\":{\"chat_events\":["
        "{\"seq\":11,\"event_name\":\"message.assistant\",\"session_id\":\"55555555-5555-4555-8555-555555555555\","
        "\"message_id\":\"newer-11\",\"display_text\":\"新しい11\"}"
        "]}}";
    muse_chat_ext_hist_response(&st, st.hist.stream_id, true, newer_bf, false, 0, NULL, reply_text_stub, NULL);
    n = muse_chat_log_read(sid_ord, &meta, msgs, MUSE_CHAT_LOG_MAX_MSGS, buf, MUSE_CHAT_LOG_POOL_CAP);
    assert(n == 2 && strcmp(msgs[0].text, "ライブ10") == 0 && strcmp(msgs[1].text, "新しい11") == 0);

    const char *sid_old = "66666666-6666-4666-8666-666666666666";
    strlcpy(st.sub_session, sid_old, sizeof(st.sub_session));
    muse_chat_ext_on_sub_ready(&st, true, &OPS, &t);
    feed_event(&st, "{\"type\":\"event\",\"event\":\"message.user\",\"seq\":10,"
                    "\"payload\":{\"session_id\":\"66666666-6666-4666-8666-666666666666\",\"is_thread\":true,"
                    "\"message_id\":\"live-10b\",\"display_text\":\"ライブ10b\"}}");
    const char *older_bf =
        "{\"ok\":true,\"result\":{\"chat_events\":["
        "{\"seq\":9,\"event_name\":\"message.assistant\",\"session_id\":\"66666666-6666-4666-8666-666666666666\","
        "\"message_id\":\"older-9\",\"display_text\":\"古い9\"}"
        "]}}";
    muse_chat_ext_hist_response(&st, st.hist.stream_id, true, older_bf, false, 0, NULL, reply_text_stub, NULL);
    n = muse_chat_log_read(sid_old, &meta, msgs, MUSE_CHAT_LOG_MAX_MSGS, buf, MUSE_CHAT_LOG_POOL_CAP);
    assert(n == 2 && strcmp(msgs[0].text, "古い9") == 0 && strcmp(msgs[1].text, "ライブ10b") == 0);
    free(buf);
}

static void test_switch_during_reconnect_and_backfill_drop(void)
{
    fake_nvs_reset();
    assert(muse_chat_sessions_init() == ESP_OK);
    muse_chat_log_forget();
    char sw_id[MUSE_CHAT_SESSION_MAX + 1];
    muse_chat_session_get(sw_id);
    assert(muse_chat_session_add("work") == ESP_OK);
    assert(muse_chat_session_set("work") == ESP_OK);
    char work_id[MUSE_CHAT_SESSION_MAX + 1];
    muse_chat_session_get(work_id);
    assert(strcmp(sw_id, work_id) != 0);

    muse_chat_ext_state_t st = {0};
    muse_chat_ext_on_connect(&st, false);
    st.log_epoch = muse_chat_log_epoch();
    fake_transport_t t = { .connected = true, .has_sub = true, .next_hist_id = 400 };

    /* A switch queued while reconnecting with a late reply pending still drops that reply and
     * resubscribes to the newly selected session. */
    muse_chat_ext_on_disconnect(&st);
    assert(muse_chat_session_set(sw_id) == ESP_OK);
    muse_chat_ext_mark_dirty(&st);
    muse_chat_ext_on_connect(&st, true /* has_pending */);
    st.log_epoch = muse_chat_log_epoch();
    int pend_before = t.clear_pending_calls;
    muse_chat_ext_apply_session_change(&st, false, true, true /* has_pending */, &OPS, &t);
    assert(t.clear_pending_calls > pend_before);
    assert(strcmp(st.active_session, sw_id) == 0 && strcmp(st.sub_session, sw_id) == 0);

    /* A link lost while backfilling does not refetch the same history on every reconnect;
     * a new live message in that session re-enables it. */
    muse_chat_ext_on_sub_ready(&st, true, &OPS, &t);
    int hist_before = t.open_hist_calls;
    assert(st.hist.stream_id != 0);
    muse_chat_ext_on_disconnect(&st);
    muse_chat_ext_on_connect(&st, false);
    st.log_epoch = muse_chat_log_epoch();
    muse_chat_ext_on_sub_ready(&st, true, &OPS, &t);
    assert(t.open_hist_calls == hist_before && st.hist.stream_id == 0);
    char ev[512];
    snprintf(ev, sizeof(ev), "{\"type\":\"event\",\"event\":\"message.assistant\",\"seq\":5,"
             "\"payload\":{\"session_id\":\"%s\",\"is_thread\":true,"
             "\"message_id\":\"new-1\",\"display_text\":\"new\"}}", sw_id);
    feed_event(&st, ev);
    muse_chat_ext_on_sub_ready(&st, true, &OPS, &t);
    assert(t.open_hist_calls == hist_before + 1);

    /* A side chat accepts only events that name it; unattributed ones may belong to another chat. */
    cJSON *bare = cJSON_Parse("{\"type\":\"event\",\"event\":\"message.assistant\","
                              "\"payload\":{\"message_id\":\"x\",\"display_text\":\"?\"}}");
    assert(!muse_chat_ext_event_matches(&st, st.sub_session, cJSON_GetObjectItem(bare, "payload"), bare));
    cJSON_Delete(bare);
    cJSON *own = cJSON_Parse(ev);
    assert(muse_chat_ext_event_matches(&st, st.sub_session, cJSON_GetObjectItem(own, "payload"), own));
    cJSON_Delete(own);

    /* History rows without their own session_id inherit a verified matching envelope. */
    char hist[512];
    snprintf(hist, sizeof(hist), "{\"ok\":true,\"result\":{\"session_id\":\"%s\",\"is_thread\":true,"
             "\"chat_events\":[{\"event_name\":\"message.assistant\",\"message_id\":\"env-1\","
             "\"display_text\":\"envelope row\"}]}}", sw_id);
    muse_chat_ext_process_history(&st, st.log_epoch, hist, st.sub_session, false, NULL, NULL, NULL,
                                  reply_text_stub, NULL);
    char *buf = malloc(MUSE_CHAT_LOG_POOL_CAP);
    muse_chat_msg_view_t msgs[MUSE_CHAT_LOG_MAX_MSGS];
    muse_chat_log_meta_t meta;
    size_t n = muse_chat_log_read(sw_id, &meta, msgs, MUSE_CHAT_LOG_MAX_MSGS, buf, MUSE_CHAT_LOG_POOL_CAP);
    assert(n >= 1 && strcmp(msgs[n - 1].text, "envelope row") == 0);
    free(buf);

    /* A switch made while a turn's connection is being opened still cancels that turn instead of
     * letting its prompt go to the previous chat. */
    char turn_sid[MUSE_CHAT_SESSION_MAX + 1];
    uint32_t seq = 0;
    muse_chat_ext_prepare_turn(&st, NULL, turn_sid, &seq, &OPS, &t);
    assert(strcmp(turn_sid, sw_id) == 0);
    muse_chat_ext_on_disconnect(&st);
    assert(muse_chat_session_set(work_id) == ESP_OK);
    muse_chat_ext_mark_dirty(&st);
    muse_chat_ext_on_connect(&st, false);
    st.log_epoch = muse_chat_log_epoch();
    t.in_turn = true;
    assert(muse_chat_ext_ensure_turn_sub(&st, turn_sid, true, &OPS, &t));
    int fails_before = t.fail_turn_calls;
    muse_chat_ext_apply_session_change(&st, true /* in turn */, true, false, &OPS, &t);
    assert(t.fail_turn_calls == fails_before + 1 && strcmp(t.last_fail, "SESSION CHANGED") == 0);
    assert(strcmp(st.active_session, work_id) == 0 && strcmp(st.sub_session, work_id) == 0);
}

int main(void)
{
    assert(muse_chat_log_init() == ESP_OK);
    test_main_session_id_filtering();
    test_unready_user_row_then_ready();
    test_404_create_voice_prompt_reconcile();
    test_session_switch_and_override_lifecycle();
    test_backfill_ordering_and_deferral();
    test_switch_during_reconnect_and_backfill_drop();
    return 0;
}
''')
        cls.behav_bin = out / "test_session_behavior"
        subprocess.run(
            cc + ["-Wall", "-Wextra", "-Werror", *compat, *inc, str(behav_src),
                  str(log_obj), str(sess_obj), str(ext_obj), str(nvs_obj), str(cjson_obj),
                  "-o", str(cls.behav_bin), *san],
            check=True,
        )

    def test_chat_core_nvs_log_and_ext(self):
        subprocess.run([str(self.c_bin)], check=True)

    def test_session_behavior_lifecycle(self):
        subprocess.run([str(self.behav_bin)], check=True)


if __name__ == "__main__":
    unittest.main()

/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * Copyright (c) 2026 Tetsuya81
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

#include "muse_chat_log.h"

#include <string.h>
#ifdef ESP_PLATFORM
#include "esp_log.h"
#endif
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

typedef struct {
    muse_chat_role_t role;
    char id[MUSE_CHAT_LOG_ID_MAX];
    uint32_t off;
    uint32_t len;
    bool truncated;
} log_entry_t;

typedef struct {
    bool used;
    char session_id[MUSE_CHAT_LOG_SESSION_MAX + 1];
    uint32_t lru;
    uint32_t revision;
    log_entry_t msgs[MUSE_CHAT_LOG_MAX_MSGS];
    size_t count;
    char *pool;
    size_t pool_used;
} log_slot_t;

static SemaphoreHandle_t s_lock;
static log_slot_t *s_slots;
static uint32_t s_lru_clock;
static uint32_t s_epoch;
static bool s_alloc_failed;

/* Trims a UTF-8 byte length so it never splits a multi-byte character. */
static size_t utf8_safe_len(const char *s, size_t max_len)
{
    size_t n = strnlen(s, max_len);
    if (n == 0 || s[n] == '\0') {
        return n;
    }
    size_t at = n;
    while (at > 0 && ((unsigned char)s[at] & 0xC0) == 0x80) {
        at--;
    }
    if (at < n) {
        return at;
    }
    size_t last = n - 1;
    while (last > 0 && ((unsigned char)s[last] & 0xC0) == 0x80) {
        last--;
    }
    unsigned char lead = (unsigned char)s[last];
    size_t need = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
    if (n - last < need) {
        return last;
    }
    return n;
}

static void slot_compact(log_slot_t *slot)
{
    if (!slot->pool) {
        slot->pool_used = 0;
        slot->count = 0;
        return;
    }
    size_t dst = 0;
    for (size_t i = 0; i < slot->count; i++) {
        size_t bytes = (size_t)slot->msgs[i].len + 1;
        if (slot->msgs[i].off != dst) {
            memmove(slot->pool + dst, slot->pool + slot->msgs[i].off, bytes);
            slot->msgs[i].off = (uint32_t)dst;
        }
        dst += bytes;
    }
    slot->pool_used = dst;
}

static void slot_drop_oldest(log_slot_t *slot)
{
    if (slot->count == 0) {
        return;
    }
    if (slot->count > 1) {
        memmove(&slot->msgs[0], &slot->msgs[1], sizeof(slot->msgs[0]) * (slot->count - 1));
    }
    slot->count--;
    slot_compact(slot);
}

static log_slot_t *find_slot(const char *sid)
{
    if (!s_slots) {
        return NULL;
    }
    for (size_t i = 0; i < MUSE_CHAT_LOG_SLOTS; i++) {
        if (s_slots[i].used && strcmp(s_slots[i].session_id, sid) == 0) {
            return &s_slots[i];
        }
    }
    return NULL;
}

static log_slot_t *obtain_slot(const char *sid)
{
    if (!s_slots) {
        s_slots = heap_caps_calloc(MUSE_CHAT_LOG_SLOTS, sizeof(log_slot_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_slots) {
            s_alloc_failed = true;
            return NULL;
        }
    }
    log_slot_t *slot = find_slot(sid);
    if (slot) {
        slot->lru = ++s_lru_clock;
        return slot;
    }
    /* Prefer an unused slot, else evict the least recently used slot. */
    log_slot_t *victim = &s_slots[0];
    for (size_t i = 0; i < MUSE_CHAT_LOG_SLOTS; i++) {
        if (!s_slots[i].used) {
            victim = &s_slots[i];
            break;
        }
        if (s_slots[i].lru < victim->lru) {
            victim = &s_slots[i];
        }
    }
    if (!victim->pool) {
        victim->pool = heap_caps_malloc(MUSE_CHAT_LOG_POOL_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!victim->pool) {
            s_alloc_failed = true;
#ifdef ESP_PLATFORM
            ESP_LOGW("muse_chat_log", "PSRAM allocation failed for chat log");
#endif
            return NULL;
        }
    }
    memset(victim->pool, 0, MUSE_CHAT_LOG_POOL_CAP);
    victim->used = true;
    strlcpy(victim->session_id, sid, sizeof(victim->session_id));
    victim->lru = ++s_lru_clock;
    victim->revision++;
    victim->count = 0;
    victim->pool_used = 0;
    return victim;
}

esp_err_t muse_chat_log_init(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }
    if (!s_lock) {
        return ESP_ERR_NO_MEM;
    }
    if (!s_slots) {
        s_slots = heap_caps_calloc(MUSE_CHAT_LOG_SLOTS, sizeof(log_slot_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_slots) {
            s_alloc_failed = true;
            return ESP_ERR_NO_MEM;
        }
    }
    if (!s_epoch) {
        s_epoch = 1;
    }
    return ESP_OK;
}

uint32_t muse_chat_log_epoch(void)
{
    if (!s_lock) {
        return 0;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t ep = s_epoch;
    xSemaphoreGive(s_lock);
    return ep;
}

static void chat_log_put(uint32_t epoch, const char *session_id, muse_chat_role_t role, const char *message_id,
                         const char *text, bool truncated, bool overwrite, const char *before_id)
{
    if (!s_lock || !epoch || !text || !text[0]) {
        return;
    }
    const char *sid = (session_id && session_id[0]) ? session_id : "";
    const char *mid = (message_id && message_id[0]) ? message_id : "";

    size_t max_bytes = MUSE_CHAT_LOG_MSG_MAX - 1;
    size_t raw_len = strlen(text);
    size_t keep_len = raw_len;
    if (keep_len > max_bytes) {
        keep_len = utf8_safe_len(text, max_bytes);
        truncated = true;
    }
    if (keep_len == 0) {
        return;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (epoch != s_epoch) {
        xSemaphoreGive(s_lock);
        return;
    }
    log_slot_t *slot = obtain_slot(sid);
    if (!slot) {
        xSemaphoreGive(s_lock);
        return;
    }

    int existing = -1;
    if (mid[0]) {
        for (size_t i = 0; i < slot->count; i++) {
            if (slot->msgs[i].id[0] && strcmp(slot->msgs[i].id, mid) == 0 && slot->msgs[i].role == role) {
                existing = (int)i;
                break;
            }
        }
    }

    if (existing >= 0) {
        if (!overwrite) {
            xSemaphoreGive(s_lock);
            return;
        }
        size_t idx = (size_t)existing;
        log_entry_t *e = &slot->msgs[idx];
        if (e->len == keep_len && e->truncated == truncated &&
            memcmp(slot->pool + e->off, text, keep_len) == 0) {
            xSemaphoreGive(s_lock);
            return;
        }
        while (idx > 0) {
            size_t old_bytes = (size_t)slot->msgs[idx].len + 1;
            if (slot->pool_used - old_bytes + keep_len + 1 <= MUSE_CHAT_LOG_POOL_CAP) {
                break;
            }
            slot_drop_oldest(slot);
            idx--;
        }
        e = &slot->msgs[idx];
        size_t old_bytes = (size_t)e->len + 1;
        size_t other_bytes = slot->pool_used - old_bytes;
        if (other_bytes + keep_len + 1 > MUSE_CHAT_LOG_POOL_CAP) {
            size_t avail = MUSE_CHAT_LOG_POOL_CAP > other_bytes + 1
                ? MUSE_CHAT_LOG_POOL_CAP - other_bytes - 1 : 0;
            keep_len = utf8_safe_len(text, avail);
            truncated = true;
        }
        if (keep_len > 0) {
            size_t new_bytes = keep_len + 1;
            size_t after_off = (size_t)e->off + old_bytes;
            size_t tail_bytes = slot->pool_used - after_off;
            if (new_bytes != old_bytes) {
                if (tail_bytes > 0) {
                    memmove(slot->pool + e->off + new_bytes, slot->pool + after_off, tail_bytes);
                }
                for (size_t j = idx + 1; j < slot->count; j++) {
                    slot->msgs[j].off = (uint32_t)((size_t)slot->msgs[j].off + new_bytes - old_bytes);
                }
                slot->pool_used = other_bytes + new_bytes;
            }
            memcpy(slot->pool + e->off, text, keep_len);
            slot->pool[e->off + keep_len] = '\0';
            e->len = (uint32_t)keep_len;
            e->truncated = truncated;
            slot->revision++;
        }
        xSemaphoreGive(s_lock);
        return;
    }

    bool anchored = false;
    size_t insert_at = slot->count;
    if (before_id && before_id[0]) {
        for (size_t i = 0; i < slot->count; i++) {
            if (slot->msgs[i].id[0] && strcmp(slot->msgs[i].id, before_id) == 0) {
                insert_at = i;
                anchored = true;
                break;
            }
        }
    }

    if (keep_len + 1 > MUSE_CHAT_LOG_POOL_CAP) {
        size_t avail = MUSE_CHAT_LOG_POOL_CAP > 1 ? MUSE_CHAT_LOG_POOL_CAP - 1 : 0;
        keep_len = utf8_safe_len(text, avail);
        truncated = true;
    }
    if (keep_len == 0) {
        xSemaphoreGive(s_lock);
        return;
    }

    while (slot->count >= MUSE_CHAT_LOG_MAX_MSGS ||
           (slot->count > 0 && slot->pool_used + keep_len + 1 > MUSE_CHAT_LOG_POOL_CAP)) {
        if (anchored && insert_at == 0) {
            xSemaphoreGive(s_lock);
            return;
        }
        slot_drop_oldest(slot);
        insert_at = anchored ? insert_at - 1 : slot->count;
    }

    size_t new_bytes = keep_len + 1;
    if (insert_at < slot->count) {
        size_t target_off = slot->msgs[insert_at].off;
        size_t tail_bytes = slot->pool_used - target_off;
        if (tail_bytes > 0) {
            memmove(slot->pool + target_off + new_bytes, slot->pool + target_off, tail_bytes);
        }
        for (size_t j = slot->count; j > insert_at; j--) {
            slot->msgs[j] = slot->msgs[j - 1];
            slot->msgs[j].off = (uint32_t)((size_t)slot->msgs[j].off + new_bytes);
        }
        slot->count++;
        log_entry_t *e = &slot->msgs[insert_at];
        memset(e, 0, sizeof(*e));
        e->role = role;
        strlcpy(e->id, mid, sizeof(e->id));
        e->off = (uint32_t)target_off;
        e->len = (uint32_t)keep_len;
        e->truncated = truncated;
        memcpy(slot->pool + target_off, text, keep_len);
        slot->pool[target_off + keep_len] = '\0';
        slot->pool_used += new_bytes;
    } else {
        log_entry_t *e = &slot->msgs[slot->count++];
        memset(e, 0, sizeof(*e));
        e->role = role;
        strlcpy(e->id, mid, sizeof(e->id));
        e->off = (uint32_t)slot->pool_used;
        e->len = (uint32_t)keep_len;
        e->truncated = truncated;
        memcpy(slot->pool + slot->pool_used, text, keep_len);
        slot->pool[slot->pool_used + keep_len] = '\0';
        slot->pool_used += new_bytes;
    }
    slot->revision++;
    xSemaphoreGive(s_lock);
}

void muse_chat_log_upsert(uint32_t epoch, const char *session_id, muse_chat_role_t role, const char *message_id,
                          const char *text, bool truncated)
{
    chat_log_put(epoch, session_id, role, message_id, text, truncated, true, NULL);
}

void muse_chat_log_insert_if_absent(uint32_t epoch, const char *session_id, muse_chat_role_t role,
                                    const char *message_id, const char *text, bool truncated, const char *before_id)
{
    chat_log_put(epoch, session_id, role, message_id, text, truncated, false, before_id);
}

void muse_chat_log_upsert_before(uint32_t epoch, const char *session_id, muse_chat_role_t role, const char *message_id,
                                 const char *text, bool truncated, const char *before_id)
{
    chat_log_put(epoch, session_id, role, message_id, text, truncated, true, before_id);
}

bool muse_chat_log_has(const char *session_id, muse_chat_role_t role, const char *message_id)
{
    if (!s_lock || !message_id || !message_id[0]) {
        return false;
    }
    const char *sid = (session_id && session_id[0]) ? session_id : "";
    bool found = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    log_slot_t *slot = find_slot(sid);
    if (slot) {
        for (size_t i = 0; i < slot->count; i++) {
            if (slot->msgs[i].role == role && slot->msgs[i].id[0] && strcmp(slot->msgs[i].id, message_id) == 0) {
                found = true;
                break;
            }
        }
    }
    xSemaphoreGive(s_lock);
    return found;
}

size_t muse_chat_log_read(const char *session_id, muse_chat_log_meta_t *meta, muse_chat_msg_view_t *msgs,
                          size_t max_msgs, char *text_buf, size_t text_cap)
{
    if (meta) {
        *meta = (muse_chat_log_meta_t){0};
    }
    if (!s_lock) {
        if (meta) {
            meta->failed = true;
        }
        return 0;
    }
    const char *sid = (session_id && session_id[0]) ? session_id : "";
    size_t copied = 0;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    log_slot_t *slot = find_slot(sid);
    if (meta) {
        meta->epoch = s_epoch;
        meta->failed = s_alloc_failed;
        meta->revision = slot ? slot->revision : 0;
        meta->count = slot ? slot->count : 0;
    }
    if (slot && slot->pool && msgs && max_msgs && text_buf && text_cap) {
        slot->lru = ++s_lru_clock;
        size_t start = slot->count > max_msgs ? slot->count - max_msgs : 0;
        size_t pos = 0;
        for (size_t i = start; i < slot->count && copied < max_msgs; i++) {
            const log_entry_t *e = &slot->msgs[i];
            if (pos + 1 >= text_cap) {
                break;
            }
            size_t avail = text_cap - pos - 1;
            size_t n = e->len;
            bool cut = e->truncated;
            if (n > avail) {
                n = utf8_safe_len(slot->pool + e->off, avail);
                cut = true;
            }
            memcpy(text_buf + pos, slot->pool + e->off, n);
            text_buf[pos + n] = '\0';
            msgs[copied].role = e->role;
            msgs[copied].text = text_buf + pos;
            msgs[copied].truncated = cut;
            pos += n + 1;
            copied++;
        }
    }
    xSemaphoreGive(s_lock);
    return copied;
}

void muse_chat_log_forget(void)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_slots) {
        for (size_t i = 0; i < MUSE_CHAT_LOG_SLOTS; i++) {
            if (s_slots[i].pool) {
                memset(s_slots[i].pool, 0, MUSE_CHAT_LOG_POOL_CAP);
            }
            s_slots[i].used = false;
            s_slots[i].session_id[0] = '\0';
            s_slots[i].count = 0;
            s_slots[i].pool_used = 0;
            s_slots[i].revision++;
        }
    }
    s_epoch++;
    if (!s_epoch) {
        s_epoch = 1;
    }
    s_alloc_failed = false;
    xSemaphoreGive(s_lock);
}

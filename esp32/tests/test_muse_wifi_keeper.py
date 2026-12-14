# Copyright (c) Meta Platforms, Inc. and affiliates.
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

"""Run the production keeper through Wi-Fi stop/resume transitions on the host."""

import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from test_link_ota import function_source

ROOT = Path(__file__).resolve().parents[1]


class MuseWifiKeeper(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        glue = (ROOT / "main/muse_glue.c").read_text()
        wifi = (ROOT / "main/wifi_mgr.c").read_text()
        constants = glue[glue.index("#define CONNECT_TIMEOUT_MS"):glue.index("_Static_assert")]
        code = r'''
#define CONFIG_HOMEHUB_WIFI_SSID ""
#define WIFI_OVERRIDE (CONFIG_HOMEHUB_WIFI_SSID[0] != '\0')
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <setjmp.h>
#include <string.h>
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define pdFALSE 0
#define pdTRUE 1
#define pdMS_TO_TICKS(x) (x)
#define portMAX_DELAY -1
#define BIT_LINK 1
#define BIT_MUSE 2
#define KEEP_BLE 1
#define KEEP_SAVE 2
#define KEEP_FORGET 4
#define KEEP_RELOAD 8
#define KEEP_WIFI 16
#define KEEP_PROXY 32
#define KEEP_SELECT 64
#define STACK_MONITOR_INIT 0
#define BIT_CONNECTED 1
#define BIT_GOT_IP 2
typedef int stack_monitor_t;
typedef void *TimerHandle_t;
enum { APP_WIFI_JOINED, APP_WIFI_NOT_NEARBY, APP_WIFI_FAILED, APP_WIFI_BUSY };
typedef int app_wifi_join_t;
static int s_ready, s_events;
static uint32_t s_creds_gen;
static bool s_keep_connected, s_inited = true;
static atomic_bool s_sta_idle;
static bool wifi_on, connected, timer_pending, gate_busy;
static bool s_away, s_nap, s_chosen, s_joining, s_linked, s_editing;
static char s_ssid[33];
static TimerHandle_t s_reconnect_timer = (void *)1;
static int disconnects, connects, joins, selects;
static bool joined_first;
static int join_failures, first_joins;   /* joins to fail; joins of the chosen network */
static const char *join_failure = "not_found";   /* why a failed join failed */
static const char *wifi_mgr_last_join_failure(void) { return join_failure; }
static uint32_t kicked;
static jmp_buf tick_end;
typedef struct {
    bool on, saved, connected, timer, nap, busy, select;
    const char *ap;   /* the network connected to (default: Office) */
} tick_t;
static tick_t ticks[5];
static unsigned nticks, at;

static void xEventGroupWaitBits(int a, int b, int c, int d, int e) {
    (void)a; (void)b; (void)c; (void)d; (void)e;
}
static void load_creds(void) {}
static void reload_creds(uint32_t *g) { (void)g; }
static bool config_setup_complete(void) { return false; }
static bool config_is_provisioned(void) { return true; }
static bool muse_settings_ble_on(void) { return false; }
static void muse_settings_set_ble_on(bool b) { (void)b; }
static bool muse_settings_wifi_on(void) { return wifi_on; }
static void app_ble_companion_set(bool b) { (void)b; }
static bool none_nearby_lately(void) { return false; }
static bool wifi_mgr_is_connected(void) { return connected; }
static int xTimerStop(TimerHandle_t t, int w) {
    (void)t; (void)w; timer_pending = false; return 1;
}
static bool gate_held;
static int gated_disconnects;   /* made while a setup operation couldn't start */
static void esp_wifi_disconnect(void) { disconnects++; gated_disconnects += gate_held; connected = false; }
static void xEventGroupClearBits(int a, int b) { (void)a; (void)b; }
static void esp_wifi_connect(void) { connects++; }
''' + function_source(wifi, "void wifi_mgr_disconnect(") + "\n" + function_source(
            wifi, "static void reconnect_timer_cb("
        ) + r'''
static bool app_wifi_nap(void) {
    if (gate_busy) return false;
    wifi_mgr_disconnect(); return true;
}
static bool muse_state_asleep(void) { return false; }
static int64_t esp_timer_get_time(void) { return (at + 10LL) * 1000000; }
static app_wifi_join_t app_wifi_join_saved(int timeout, bool first) {
    (void)timeout;
    if (gate_busy) return APP_WIFI_BUSY;
    joins++;
    joined_first = first;
    first_joins += first;
    if (join_failures) { join_failures--; return APP_WIFI_FAILED; }
    // join_saved_networks cancels wifi_mgr's reconnects before scanning.
    wifi_mgr_disconnect();
    connected = true;
    return APP_WIFI_JOINED;
}
typedef struct { int type; } network_proxy_config_t;
typedef struct { unsigned char ssid[33]; } wifi_ap_record_t;
#define ESP_OK 0
#define portENTER_CRITICAL(p) ((void)(p))
#define portEXIT_CRITICAL(p) ((void)(p))
static int s_lock, s_proxy_result, s_saved_count = 2;
static bool s_proxy_pending, proxy_write_ok = true, proxy_read_ok = true;
static char s_proxy_ssid[33] = "Office", ap_ssid[33] = "Office";
static network_proxy_config_t s_proxy_next = {2}, active_proxy;
typedef struct { char ssid[33]; network_proxy_config_t proxy; bool hidden, forgotten; } saved_net_t;
static saved_net_t s_saved[2] = {{"Office", {0}, false, false}, {"Home", {0}, false, false}};
static bool wifi_known_set_proxy(const char *ssid, const network_proxy_config_t *p) { (void)ssid; (void)p; return proxy_write_ok; }
static bool wifi_known_get_proxy(const char *ssid, network_proxy_config_t *p) { (void)ssid; *p = s_proxy_next; return proxy_read_ok; }
static int trial_ends;   /* a person's proxy change ends a Wi-Fi trial (wifi_known.h) */
static bool wifi_known_trial_end(void) { trial_ends++; return true; }
static bool network_proxy_equal(const network_proxy_config_t *a, const network_proxy_config_t *b) { return a->type == b->type; }
static void network_proxy_wipe(void *p, unsigned n) { memset(p, 0, n); }
static void network_proxy_set_active(const network_proxy_config_t *p) { active_proxy = *p; }
static int esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap) { strcpy((char *)ap->ssid, ap_ssid); return ESP_OK; }
static void set_fail(const char *s) { (void)s; }
#undef strlcpy
#define strlcpy(d, s, n) ((size_t)snprintf((d), (n), "%s", (s)))
#define MUSE_WIFI_SAVED_MAX 2
#define MUSE_SSID_MAX 32
#define MUSE_PASS_MAX 64
static char s_pass[MUSE_PASS_MAX + 1];
static unsigned s_edit_setup_gen, setup_gen;
static int creds_saves, forgets;
static bool app_setup_gate_try(void) { if (gate_busy || gate_held) return false; return gate_held = true; }
static void app_setup_gate_give(void) { assert(gate_held); gate_held = false; }
static unsigned app_setup_generation(void) { return setup_gen; }
static void app_wifi_set_credentials(const char *ssid, const char *pass, bool hidden) { (void)ssid; (void)pass; (void)hidden; creds_saves++; }
static bool app_wifi_forget(const char *ssid) { (void)ssid; forgets++; return true; }
static bool s_creds_pending;
static char s_select[MUSE_SSID_MAX + 1], s_select_queued[MUSE_SSID_MAX + 1] = "Home";
static bool select_ok = true;
static bool app_wifi_select_saved(const char *ssid) { assert(gate_held && !strcmp(ssid, s_select_queued)); selects++; return select_ok; }
static bool wifi_mgr_cached_scan_has(const char *ssid) { (void)ssid; return false; }
static void stack_monitor_poll(stack_monitor_t *s) { (void)s; }
static char s_fail[40];
static void keeper_kick(uint32_t bits) { kicked |= bits; }
''' + function_source(glue, "static bool op_wifi_select(") + r'''
static void apply_tick(void) {
    tick_t *t = &ticks[at];
    wifi_on = t->on; s_ssid[0] = t->saved ? 's' : '\0';
    connected = t->connected; timer_pending = t->timer;
    s_nap = t->nap; gate_busy = t->busy;
    s_keep_connected = t->timer || t->connected;
    strcpy(ap_ssid, t->ap ? t->ap : "Office");
    if (t->select) assert(op_wifi_select(s_select_queued));   /* Connect tapped */
}
static void xTaskNotifyWait(int a, unsigned b, uint32_t *pending, int wait) {
    (void)a; (void)b; (void)wait;
    // A scheduled callback runs after the keeper has observed this tick.
    if (timer_pending) {
        timer_pending = false;
        reconnect_timer_cb(s_reconnect_timer);
    }
    if (++at == nticks) longjmp(tick_end, 1);
    kicked = 0;
    apply_tick();
    *pending = KEEP_WIFI | kicked;
}
''' + constants + function_source(glue, "static bool save_saved(") + function_source(glue, "static void save_proxy(") + function_source(glue, "static void keeper_task(") + r'''
static void run(void) {
    apply_tick();
    if (!setjmp(tick_end)) keeper_task(NULL);
}
int main(int argc, char **argv) {
    assert(argc == 2);
    switch (atoi(argv[1])) {
    case 0: // OFF with no IP must still cancel the old retry.
        ticks[0] = (tick_t){ .saved = true, .timer = true };
        nticks = 1; run();
        assert(disconnects == 1 && connects == 0 && joins == 0);
        break;
    case 1: // Forgetting the last network while disconnected has the same rule.
        ticks[0] = (tick_t){ .on = true, .timer = true };
        nticks = 1; run();
        assert(disconnects == 1 && connects == 0 && joins == 0);
        break;
    case 2: // Stable OFF must not call the driver every keeper tick.
        ticks[0] = ticks[1] = ticks[2] = (tick_t){ .saved = true };
        nticks = 3; run();
        assert(disconnects == 1 && connects == 0 && joins == 0);
        break;
    case 3: // An association that finishes late while OFF is disconnected too.
        ticks[0] = (tick_t){ .saved = true };
        ticks[1] = (tick_t){ .saved = true, .connected = true };
        nticks = 2; run();
        assert(disconnects == 2 && !connected && connects == 0);
        break;
    case 4: // ON again rejoins; the next OFF transition cancels a new retry.
        ticks[0] = (tick_t){ .saved = true, .timer = true };
        ticks[1] = (tick_t){ .on = true, .saved = true };
        ticks[2] = (tick_t){ .saved = true, .timer = true };
        nticks = 3; run();
        assert(disconnects == 3 && connects == 0 && joins == 1);
        break;
    case 5: // A connected ON network needs no stop or reconnect.
        ticks[0] = ticks[1] = (tick_t){ .on = true, .saved = true, .connected = true };
        nticks = 2; run();
        assert(disconnects == 0 && connects == 0 && joins == 0 && connected);
        break;
    case 6: // Nap still stops once; a wake resumes the normal join path.
        ticks[0] = (tick_t){ .on = true, .saved = true, .timer = true, .nap = true };
        ticks[1] = (tick_t){ .on = true, .saved = true, .nap = true };
        ticks[2] = (tick_t){ .on = true, .saved = true };
        nticks = 3; run();
        assert(disconnects == 2 && connects == 0 && joins == 1 && connected);
        break;
    case 7: // OFF retries cancellation once the setup operation releases the gate.
        ticks[0] = (tick_t){ .on = true, .saved = true, .busy = true };
        ticks[1] = (tick_t){ .saved = true, .busy = true };
        ticks[2] = (tick_t){ .saved = true, .timer = true };
        nticks = 3; run();
        assert(disconnects == 1 && connects == 0 && joins == 0);
        break;
    case 8: // An initial provisioning join must not be disconnected while busy.
        ticks[0] = (tick_t){ .saved = true, .busy = true };
        nticks = 1; run();
        assert(disconnects == 0 && connects == 0 && joins == 0);
        break;
    case 9: { // Only a durably saved active-network proxy restarts the connection.
        connected = true; s_proxy_pending = true;
        int64_t next = 99; save_proxy(&next);
        assert(disconnects == 1 && next == 0 && active_proxy.type == 2);
        assert(!s_proxy_pending && s_proxy_result == 0 && s_saved[0].proxy.type == 2 && s_proxy_next.type == 0);
        assert(trial_ends == 1);   // the person's change, ended first: a revert never undoes it
        break;
    }
    case 10: { // Failed persistence/readback keeps the working connection intact.
        connected = true; s_proxy_pending = true; proxy_read_ok = false;
        int64_t next = 99; save_proxy(&next);
        assert(disconnects == 0 && next == 99 && active_proxy.type == 0);
        assert(!s_proxy_pending && s_proxy_result == -2 && s_proxy_next.type == 0);
        assert(trial_ends == 1);   // the person's change ended the trial before it was written
        break;
    }
    case 11: { // Editing another network never interrupts the active one.
        connected = true; strcpy(ap_ssid, "Home"); s_proxy_pending = true;
        int64_t next = 99; save_proxy(&next);
        assert(disconnects == 0 && next == 99 && active_proxy.type == 0);
        assert(!s_proxy_pending && s_proxy_result == 0 && s_saved[0].proxy.type == 2);
        break;
    }
    case 12: { // Wi-Fi changes made before the pairing changed hands are dropped, under the gate.
        s_editing = s_creds_pending = true; s_edit_setup_gen = 1; setup_gen = 2; s_saved[0].forgotten = true; strcpy(s_ssid, "Home");
        int64_t next = 99;
        assert(save_saved(&next));
        assert(creds_saves == 0 && forgets == 0 && !gate_held && !s_editing && next == 99);
        break;
    }
    case 13: { // A busy gate writes nothing; the changes stay pending for the next pass.
        s_editing = s_creds_pending = true; gate_busy = true; strcpy(s_ssid, "Home");
        int64_t next = 99;
        assert(!save_saved(&next));
        assert(creds_saves == 0 && s_editing && s_creds_pending);
        break;
    }
    case 14: { // Changes made under the current setup are written.
        s_editing = s_creds_pending = true; s_edit_setup_gen = setup_gen = 3; s_saved[0].forgotten = true; strcpy(s_ssid, "Home");
        int64_t next = 99;
        assert(save_saved(&next));
        assert(creds_saves == 1 && forgets == 1 && !gate_held && !s_editing);
        break;
    }
    case 15: // Choosing another saved network leaves the one in use and joins the chosen one first.
        ticks[0] = (tick_t){ .on = true, .saved = true, .connected = true };
        ticks[1] = (tick_t){ .on = true, .saved = true, .connected = true, .select = true };
        ticks[2] = (tick_t){ .on = true, .saved = true, .connected = true, .ap = "Home" };
        nticks = 3; run();
        assert(selects == 1 && !s_select[0] && !s_editing && !gate_held);
        assert(disconnects >= 1 && gated_disconnects == 1 && joins == 1 && joined_first && connected);
        break;
    case 16: // The gate busy: the connection in use stays until the choice is saved.
        ticks[0] = (tick_t){ .on = true, .saved = true, .connected = true };
        ticks[1] = (tick_t){ .on = true, .saved = true, .connected = true, .busy = true, .select = true };
        ticks[2] = (tick_t){ .on = true, .saved = true, .connected = true, .busy = true };
        nticks = 3; run();
        assert(selects == 0 && disconnects == 0 && joins == 0 && !strcmp(s_select, "Home"));
        break;
    case 17: // A choice that couldn't be saved leaves the connection alone.
        select_ok = false;
        ticks[0] = (tick_t){ .on = true, .saved = true, .connected = true };
        ticks[1] = (tick_t){ .on = true, .saved = true, .connected = true, .select = true };
        ticks[2] = (tick_t){ .on = true, .saved = true, .connected = true };
        nticks = 3; run();
        assert(selects == 1 && disconnects == 0 && joins == 0 && !s_chosen);
        break;
    case 18: // Choosing the network in use doesn't drop it.
        strcpy(s_select_queued, "Office");
        ticks[0] = (tick_t){ .on = true, .saved = true, .connected = true };
        ticks[1] = (tick_t){ .on = true, .saved = true, .connected = true, .select = true };
        ticks[2] = (tick_t){ .on = true, .saved = true, .connected = true };
        nticks = 3; run();
        assert(selects == 1 && disconnects == 0 && joins == 0 && !s_chosen);
        break;
    case 19: { // A choice queued while the keeper woke for something else is saved, not dropped.
        strcpy(s_select, "Home");
        int64_t next = 99;
        assert(save_saved(&next));
        assert(selects == 1 && !s_select[0] && s_chosen && creds_saves == 0);
        assert(save_saved(&next));   /* the choice's own wake: nothing left */
        assert(selects == 1);
        break;
    }
    case 20: { // A password queued while the keeper woke for a choice is saved in the same pass.
        strcpy(s_select, "Home"); s_creds_pending = true; strcpy(s_ssid, "Home");
        int64_t next = 99;
        assert(save_saved(&next));
        assert(creds_saves == 1 && selects == 1 && !s_creds_pending);
        break;
    }
    case 21: // A chosen network missed once (a hotspot's changed BSSID) is tried again by name, not the nearest.
        join_failures = 1;
        ticks[0] = (tick_t){ .on = true, .saved = true, .connected = true };
        ticks[1] = (tick_t){ .on = true, .saved = true, .connected = true, .select = true };
        ticks[2] = (tick_t){ .on = true, .saved = true };
        ticks[3] = (tick_t){ .on = true, .saved = true, .connected = true, .ap = "Home" };
        nticks = 4; run();
        assert(joins == 2 && first_joins == 2 && connected);
        break;
    case 22: { // A choice forgotten before the keeper wrote it isn't joined.
        strcpy(s_saved[0].ssid, "Home"); s_saved[0].forgotten = true;
        strcpy(s_select, "Home"); connected = true;
        int64_t next = 99;
        assert(save_saved(&next));
        assert(selects == 0 && forgets == 1 && disconnects == 0 && !s_chosen && next == 99);
        break;
    }
    case 23: // A chosen network refused for another reason (a wrong password) isn't tried again at once.
        join_failures = 1; join_failure = "wrong_password";
        ticks[0] = (tick_t){ .on = true, .saved = true, .connected = true };
        ticks[1] = (tick_t){ .on = true, .saved = true, .connected = true, .select = true };
        ticks[2] = ticks[3] = (tick_t){ .on = true, .saved = true };
        nticks = 4; run();
        assert(first_joins == 1);
        break;
    case 24: // A new choice made before the last one's retry gets its own retry.
        join_failures = 2;
        ticks[0] = (tick_t){ .on = true, .saved = true, .connected = true };
        ticks[1] = (tick_t){ .on = true, .saved = true, .connected = true, .select = true };
        ticks[2] = (tick_t){ .on = true, .saved = true, .select = true };
        ticks[3] = (tick_t){ .on = true, .saved = true };
        nticks = 4; run();
        assert(first_joins == 3 && connected);
        break;
    case 25: { // A reconnect to the old network still under way is stopped once the choice is saved.
        strcpy(s_select, "Home"); timer_pending = true;
        int64_t next = 99;
        assert(save_saved(&next));
        assert(!timer_pending && gated_disconnects == 1 && s_chosen && next == 0);
        break;
    }
    case 27: // A network that isn't saved (or was forgotten) isn't chosen.
        s_saved[1].forgotten = true;
        assert(!op_wifi_select("Home") && !op_wifi_select("Cafe"));
        assert(!kicked && !s_select[0] && !s_editing);
        break;
    case 26: // A retry put off by a busy radio is still the one retry.
        join_failures = 2;
        ticks[0] = (tick_t){ .on = true, .saved = true, .connected = true };
        ticks[1] = (tick_t){ .on = true, .saved = true, .connected = true, .select = true };
        ticks[2] = (tick_t){ .on = true, .saved = true, .busy = true };
        ticks[3] = ticks[4] = (tick_t){ .on = true, .saved = true };
        nticks = 5; run();
        assert(first_joins == 2);   /* the chosen one, its retry; then the nearest */
        break;
    default: return 2;
    }
    return 0;
}
'''
        source = out / "keeper.c"
        source.write_text(code)
        cls.binary = out / "keeper"
        command = [*shlex.split(os.environ.get("CC", "cc")), "-std=c11", "-Wall",
                   "-Wextra", "-Werror", "-Wno-unused-parameter", "-I", str(out),
                   str(source), "-o", str(cls.binary)]
        compiled = subprocess.run(command, capture_output=True, text=True)
        if compiled.returncode:
            raise AssertionError(compiled.stdout + compiled.stderr)

    def run_case(self, case):
        result = subprocess.run([str(self.binary), str(case)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_off_cancels_pending_reconnect_without_ip(self):
        self.run_case(0)

    def test_no_saved_network_cancels_pending_reconnect(self):
        self.run_case(1)

    def test_stable_off_stops_only_once(self):
        self.run_case(2)

    def test_late_association_while_off_is_disconnected(self):
        self.run_case(3)

    def test_on_rejoins_and_next_off_cancels_again(self):
        self.run_case(4)

    def test_connected_on_is_unchanged(self):
        self.run_case(5)

    def test_nap_and_wake_still_work(self):
        self.run_case(6)

    def test_off_cancellation_retries_after_setup_releases_gate(self):
        self.run_case(7)

    def test_off_does_not_interrupt_setup_while_gate_is_busy(self):
        self.run_case(8)

    def test_saved_active_proxy_restarts_only_after_readback(self):
        self.run_case(9)

    def test_failed_proxy_save_keeps_working_connection(self):
        self.run_case(10)

    def test_another_networks_proxy_keeps_active_connection(self):
        self.run_case(11)

    def test_wifi_changes_from_before_a_reset_are_dropped(self):
        for case in (12, 13, 14):
            with self.subTest(case=case):
                self.run_case(case)

    def test_chosen_saved_network_replaces_the_one_in_use(self):
        self.run_case(15)

    def test_choice_keeps_the_connection_until_saved(self):
        for case in (16, 17, 18):
            with self.subTest(case=case):
                self.run_case(case)

    def test_choice_queued_during_another_save_is_kept(self):
        self.run_case(19)

    def test_password_queued_during_a_choice_is_kept(self):
        self.run_case(20)

    def test_chosen_network_is_retried_once_by_name(self):
        self.run_case(21)

    def test_choice_forgotten_before_it_was_written_is_not_joined(self):
        self.run_case(22)

    def test_chosen_network_retried_only_after_a_miss(self):
        self.run_case(23)

    def test_new_choice_gets_its_own_retry(self):
        self.run_case(24)

    def test_choice_stops_a_reconnect_to_the_old_network(self):
        self.run_case(25)

    def test_busy_radio_does_not_add_a_retry(self):
        self.run_case(26)

    def test_only_a_saved_network_is_chosen(self):
        self.run_case(27)


if __name__ == "__main__":
    unittest.main()

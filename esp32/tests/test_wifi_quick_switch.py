#!/usr/bin/env python3
"""Switching to a saved Wi-Fi network keeps what was saved for it (app_wifi_select_saved on the real wifi_known)."""

from __future__ import annotations

import os
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from host_cjson import cjson_dir, cjson_source, require_cjson  # noqa: E402
from host_sanitizers import sanitizer_flags  # noqa: E402
from test_link_ota import function_source  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
JSON = cjson_dir()

HARNESS = r'''
#define main wifi_known_harness_main
#include "link_wifi_known_harness.c"
#undef main
#define ESP_LOGI(...) ((void)0)
#ifndef ESP_LOGW
#define ESP_LOGW(...) ((void)0)
#endif
static bool joins_secured = true;   // whether this build can join a secured network
static bool wifi_mgr_joins(wifi_known_auth_t auth) { return auth == WIFI_KNOWN_AUTH_OPEN || joins_secured; }

%(app)s

static const network_proxy_config_t SOCKS = {.type = NETWORK_PROXY_SOCKS5, .host = "relay.example", .port = 1080};

// Two saved networks: a relay behind a SOCKS5 proxy (hidden), and a direct one, joined last.
static void two_networks(void) {
    fake_reset();
    remember("relay", "relay-pass", 1);
    CHECK(wifi_known_set_proxy("relay", &SOCKS), "relay proxy");
    remember("home", "home-pass", 0);
}

// The proxy a join of the first saved network uses (wifi_mgr_connect does this lookup).
static network_proxy_config_t first_join_proxy(void) {
    network_proxy_config_t proxy;
    load();
    CHECK(wifi_known_join_proxy(s_list.nets[0].ssid, s_list.nets[0].auth, &proxy), "join proxy");
    return proxy;
}

static void test_select_keeps_what_was_saved(void) {
    two_networks();
    CHECK(app_wifi_select_saved("relay"), "select relay");
    const char *order[] = {"relay", "home"};
    expect_order(order, 2);
    CHECK(!strcmp(s_list.nets[0].password, "relay-pass"), "relay password kept");
    CHECK(s_list.nets[0].hidden, "relay hidden kept");
    CHECK(network_proxy_equal(&s_list.nets[0].proxy, &SOCKS), "relay proxy kept");
    CHECK(!strcmp(s_list.nets[1].password, "home-pass"), "home password kept");
    CHECK(s_list.nets[1].proxy.type == NETWORK_PROXY_OFF, "home stays direct");
}

static void test_unknown_network_changes_nothing(void) {
    two_networks();
    int writes = s_writes;
    CHECK(!app_wifi_select_saved("cafe"), "an unsaved network can't be selected");
    CHECK(s_writes == writes, "nothing written");
    const char *order[] = {"home", "relay"};
    expect_order(order, 2);
    CHECK(network_proxy_equal(&s_list.nets[1].proxy, &SOCKS), "relay proxy intact");
}

static void test_round_trip_switches_the_proxy(void) {
    two_networks();
    network_proxy_config_t proxy = first_join_proxy();
    CHECK(proxy.type == NETWORK_PROXY_OFF, "home joins direct");
    CHECK(app_wifi_select_saved("relay"), "to relay");
    proxy = first_join_proxy();
    CHECK(network_proxy_equal(&proxy, &SOCKS), "relay joins through its proxy");
    CHECK(app_wifi_select_saved("home"), "back home");
    proxy = first_join_proxy();
    CHECK(proxy.type == NETWORK_PROXY_OFF, "home joins direct again");
    CHECK(app_wifi_select_saved("relay"), "relay again");
    proxy = first_join_proxy();
    CHECK(network_proxy_equal(&proxy, &SOCKS), "relay proxy survives the round trip");
}

static void test_unjoinable_network_changes_nothing(void) {
    two_networks();
    joins_secured = false;
    int writes = s_writes;
    CHECK(!app_wifi_select_saved("relay"), "a kind this build can't join isn't chosen");
    joins_secured = true;
    CHECK(s_writes == writes, "nothing written");
}

// Seven ordinary networks fit beside a first one whose proxy credentials
// escape to six bytes a character; choosing one of the seven would move that
// first one in among them and push the last out. The choice is refused and
// every network stays as it was.
static void test_choice_that_would_forget_another_is_refused(void) {
    fake_reset();
    char ssid[WIFI_KNOWN_SSID_MAX + 1], pass[64];
    memset(pass, '"', sizeof(pass) - 1);   /* 126 bytes escaped */
    pass[sizeof(pass) - 1] = '\0';
    network_proxy_config_t mid = {.type = NETWORK_PROXY_SOCKS5, .port = 1080};
    memset(mid.host, 'h', 63);
    mid.host[63] = '.';
    memset(mid.host + 64, 'h', NETWORK_PROXY_HOST_MAX - 64);
    memset(mid.username, 'u', NETWORK_PROXY_AUTH_MAX);
    memset(mid.password, 'w', NETWORK_PROXY_AUTH_MAX);
    for (int i = 0; i < WIFI_KNOWN_MAX - 1; i++) {
        memset(ssid, 'n', WIFI_KNOWN_SSID_MAX);
        ssid[WIFI_KNOWN_SSID_MAX - 1] = (char)('0' + i);
        ssid[WIFI_KNOWN_SSID_MAX] = '\0';
        remember(ssid, pass, 0);
        CHECK(wifi_known_set_proxy(ssid, &mid), "proxy %%d", i);
    }
    network_proxy_config_t big = {.type = NETWORK_PROXY_SOCKS5, .port = 65535};
    memset(big.host, 'a', 63);
    big.host[63] = '.';
    memset(big.host + 64, 'b', NETWORK_PROXY_HOST_MAX - 64);
    memset(big.username, 1, NETWORK_PROXY_AUTH_MAX);
    memset(big.password, 2, NETWORK_PROXY_AUTH_MAX);
    remember("big", pass, 0);
    CHECK(wifi_known_set_proxy("big", &big), "big proxy");
    CHECK(load() == WIFI_KNOWN_MAX, "all %%d fit as they are", WIFI_KNOWN_MAX);
    CHECK(strlen(fake_get("wifi_others")) < 4000, "the others fit");
    wifi_known_list_t *before = wifi_known_snapshot();
    CHECK(before != NULL, "snapshot");
    memset(ssid, 'n', WIFI_KNOWN_SSID_MAX);
    ssid[WIFI_KNOWN_SSID_MAX - 1] = '0';
    CHECK(!app_wifi_select_saved(ssid), "a choice that forgets another is refused");
    CHECK(load() == WIFI_KNOWN_MAX, "none forgotten: %%d", s_list.count);
    for (int i = 0; i < WIFI_KNOWN_MAX; i++) {
        CHECK(!strcmp(s_list.nets[i].ssid, before->nets[i].ssid), "order kept at %%d", i);
        CHECK(!strcmp(s_list.nets[i].password, before->nets[i].password), "password %%d kept", i);
        CHECK(network_proxy_equal(&s_list.nets[i].proxy, &before->nets[i].proxy), "proxy %%d kept", i);
    }
    wifi_known_drop(before);
}

static void test_select_ends_a_trial(void) {
    two_networks();
    wifi_known_list_t *before = wifi_known_snapshot();
    CHECK(before && wifi_known_trial_begin(before, "home"), "trial");
    wifi_known_drop(before);
    CHECK(app_wifi_select_saved("relay"), "select relay");
    char trial[WIFI_KNOWN_SSID_MAX + 1];
    CHECK(!wifi_known_trial_ssid(trial, sizeof(trial)), "the person's choice ends the trial");
}

int main(void) {
    wifi_known_init();
    test_select_keeps_what_was_saved();
    test_unknown_network_changes_nothing();
    test_round_trip_switches_the_proxy();
    test_unjoinable_network_changes_nothing();
    test_choice_that_would_forget_another_is_refused();
    test_select_ends_a_trial();
    puts("ok");
    return 0;
}
'''


class WifiQuickSwitchTest(unittest.TestCase):
    def test_select_saved(self) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            raise unittest.SkipTest("C compiler not available")
        require_cjson(JSON)
        app = (ROOT / "main/app.c").read_text()
        functions = "\n".join(
            function_source(app, signature)
            for signature in (
                "static bool saved_network_joinable(",
                "static int find_saved_network(",
                "bool app_wifi_select_saved(",
            )
        )
        with tempfile.TemporaryDirectory() as tmpdir:
            source = Path(tmpdir) / "wifi_quick_switch.c"
            source.write_text(HARNESS % {"app": functions})
            binary = Path(tmpdir) / "wifi_quick_switch"
            compiled = subprocess.run(
                [*cc, "-std=gnu11", "-Wall", "-Wextra", "-Wno-unused-function", "-DCJSON_NESTING_LIMIT=16",
                 # wifi_known.c gets <stdio.h> through ESP-IDF headers the host fakes lack.
                 "-include", "stdio.h", *sanitizer_flags(),
                 "-I", str(JSON), "-I", str(ROOT / "tests"), "-I", str(ROOT / "tests" / "link_fakes"),
                 "-I", str(ROOT / "main"), str(source),
                 str(ROOT / "main" / "wifi_known.c"), str(ROOT / "components/network_proxy/network_proxy.c"),
                 str(ROOT / "main" / "config_store.c"), str(ROOT / "main" / "device_key.c"),
                 *cjson_source(JSON), "-lm", "-o", str(binary)],
                cwd=ROOT, capture_output=True, text=True,
            )
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            ran = subprocess.run([str(binary)], cwd=ROOT, capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)


if __name__ == "__main__":
    unittest.main()

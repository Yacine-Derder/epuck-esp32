import json
import subprocess
import tempfile
import unittest
from pathlib import Path


class WifiConfigTests(unittest.TestCase):
    source = (Path(__file__).resolve().parents[1] / "main" / "main.c").read_text()

    def test_station_policy(self):
        assignments = {
            "scan_method": "WIFI_ALL_CHANNEL_SCAN",
            "sort_method": "WIFI_CONNECT_AP_BY_SIGNAL",
            "bssid_set": "false",
            "channel": "0",
            "threshold.authmode": "WIFI_AUTH_WPA2_PSK",
        }
        for field, value in assignments.items():
            with self.subTest(field=field):
                self.assertIn(f".{field} = {value},", self.source)
        self.assertIn("esp_wifi_set_ps(WIFI_PS_NONE)", self.source)

    def test_compiled_credential_inputs(self):
        header = Path(__file__).resolve().parents[1] / "main" / "wifi_credentials.h"
        for label, ssid, key, valid in (
            ("absent", None, None, False),
            ("empty", "", "", False),
            ("short", "x", "a" * 7, False),
            ("passphrase", "s" * 32, "a" * 8, True),
            ("hex key", "x", "c" * 64, True),
            ("invalid hex key", "x", "z" * 64, False),
            ("embedded NUL", "a" + chr(0) + "b", "a" * 8, False),
        ):
            with self.subTest(label=label), tempfile.TemporaryDirectory() as tmp:
                directory = Path(tmp)
                (directory / header.name).write_bytes(header.read_bytes())
                if ssid is not None:
                    network = json.dumps(ssid).replace(chr(92) + "u0000", chr(92) + "000")
                    (directory / "wifi_credentials.local.h").write_text(
                        f"#define BRIDGE_WIFI_SSID {network}\n"
                        f"#define BRIDGE_WIFI_PASSPHRASE {json.dumps(key)}\n")
                body = ["#include <assert.h>", '#include "wifi_credentials.h"', "int main(void) {",
                        "  uint8_t ssid[32] = {0}, key[64] = {0};",
                        f"  assert(bridge_wifi_credentials(ssid, key) == {int(valid)});"]
                if valid:
                    body.extend([f"  assert(ssid[{len(ssid)-1}] == {ord(ssid[-1])});",
                                 f"  assert(key[{len(key)-1}] == {ord(key[-1])});"])
                else:
                    body.append("  assert(ssid[0] == 0 && key[0] == 0);")
                body.append("}")
                harness = directory / "check.c"
                harness.write_text("\n".join(body) + "\n")
                executable = directory / "check"
                subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", str(harness),
                                "-o", str(executable)], check=True, capture_output=True)
                subprocess.run([str(executable)], check=True, capture_output=True)

    def test_wifi_disabled_and_storage_policy(self):
        self.assertIn("esp_wifi_set_storage(WIFI_STORAGE_RAM)", self.source)
        self.assertNotIn("nvs_flash_erase", self.source)
        self.assertNotRegex(self.source, r"#define\s+(WIFI_SSID|WIFI_PASS|BRIDGE_WIFI_)")

    def test_link_events_retry_and_gate_transport_on_ip(self):
        handler = self.source.split("static void wifi_event_handler", 1)[1].split(
            "static void wifi_init_sta", 1
        )[0]
        start, connected = handler.split("WIFI_EVENT_STA_CONNECTED", 1)
        connected, disconnected = connected.split("WIFI_EVENT_STA_DISCONNECTED", 1)
        disconnected, got_ip = disconnected.split("IP_EVENT_STA_GOT_IP", 1)
        self.assertIn("esp_wifi_connect();", start)
        self.assertIn("esp_wifi_sta_get_ap_info", connected)
        self.assertNotIn("xEventGroupSetBits", connected)
        loss = disconnected.index("bridge_transport_wifi_lost(reason)")
        clear = disconnected.index("xEventGroupClearBits")
        reconnect = disconnected.index("esp_wifi_connect();")
        self.assertLess(loss, clear)
        self.assertLess(clear, reconnect)
        self.assertIn("xEventGroupSetBits(wifi_event_group, WIFI_CONNECTED_BIT)", got_ip)


if __name__ == "__main__":
    unittest.main()

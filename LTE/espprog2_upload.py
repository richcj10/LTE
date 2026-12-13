# Upload through the ESP-Prog-2 Wi-Fi programmer (RFC2217 bridge).
#
# esptool's own auto-reset does not work over this bridge ("Wrong boot mode"),
# so before every upload this script asks the programmer to reset the ESP32
# into its bootloader (POST /api/reset?boot=1), and platformio.ini tells
# esptool not to reset it again (board_upload.before_reset = no-reset).
# It refuses to start if the programmer reports a session busy.

Import("env")

import json
import socket
import time
import urllib.request

HOST_NAME = "espprog2.local"
HOST_FALLBACK_IP = "192.168.5.106"   # used only if espprog2.local does not resolve


def programmer_host():
    try:
        return socket.gethostbyname(HOST_NAME)
    except OSError:
        return HOST_FALLBACK_IP


def espprog2_bootloader(source, target, env):
    host = programmer_host()
    base = "http://%s" % host
    with urllib.request.urlopen(base + "/api/status", timeout=5) as r:
        status = json.load(r)
    if status.get("uart", {}).get("busy") or status.get("job", {}).get("state") != "idle":
        env.Exit("ESP-Prog-2 is busy (another upload or job running) -- not uploading")
    req = urllib.request.Request(base + "/api/reset?boot=1", data=b"", method="POST")
    with urllib.request.urlopen(req, timeout=10) as r:
        r.read()
    print("ESP-Prog-2 %s: ESP32 reset into bootloader" % host)
    time.sleep(1)
    env.Replace(UPLOAD_PORT="rfc2217://%s:4000?ign_set_control" % host)


env["ENV"]["PYTHONIOENCODING"] = "utf-8"   # esptool's progress bar crashes a cp1252 console
env.AddPreAction("upload", espprog2_bootloader)
env.AddPreAction("uploadfs", espprog2_bootloader)

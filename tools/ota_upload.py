#!/usr/bin/env python3
"""Flash the loop controller over WiFi.

    python3 tools/ota_upload.py <controller-ip-or-host> [firmware.bin]
    pio run -e ota -t upload --upload-port <controller-ip-or-host>

The host can also come from the LOOP_CONTROLLER environment variable.  The
image goes to POST /api/v1/firmware; the controller verifies it, restarts,
and this script waits until it answers again and prints the new version.
Standard library only.
"""
import http.client
import json
import os
import sys
import time
import uuid

DEFAULT_IMAGE = os.path.join(os.path.dirname(__file__), "..", ".pio", "build", "esp32", "firmware.bin")


def get_json(host, path, timeout=4):
    c = http.client.HTTPConnection(host, timeout=timeout)
    try:
        c.request("GET", path)
        r = c.getresponse()
        return json.loads(r.read() or b"{}")
    finally:
        c.close()


def main():
    args = sys.argv[1:]  # positional: pio passes an empty host when no --upload-port is given
    host = (args[0] if args else "") or os.environ.get("LOOP_CONTROLLER", "")
    image = args[1] if len(args) > 1 and args[1] else DEFAULT_IMAGE
    if host.startswith("http://"):
        host = host[len("http://"):]
    host = host.strip("/")
    if not host or "/" in host or host.upper().startswith("COM"):
        sys.exit("ota_upload: give the controller's address, e.g. --upload-port 192.168.1.50 "
                 "(or set LOOP_CONTROLLER)")

    data = open(image, "rb").read()
    if not data or data[0] != 0xE9:
        sys.exit("ota_upload: %s is not an ESP32 firmware image" % image)

    try:
        info = get_json(host, "/api/v1/info")
        status = get_json(host, "/api/v1/status")
    except OSError as e:
        sys.exit("ota_upload: cannot reach %s: %s" % (host, e))
    if status.get("tuning") or status.get("moving"):
        sys.exit("ota_upload: the controller is busy (tuning or moving); try again when it is idle")
    room = info.get("otaMaxBytes")
    if room and len(data) > room:
        sys.exit("ota_upload: image is %d bytes, the OTA slot holds %d" % (len(data), room))
    old_version, old_uptime = info.get("version", "?"), info.get("uptimeS", 0)
    print("Controller %s runs %s; sending %s (%d KB)" % (host, old_version, os.path.basename(image), len(data) // 1024))

    boundary = uuid.uuid4().hex
    head = ("--%s\r\nContent-Disposition: form-data; name=\"firmware\"; filename=\"firmware.bin\"\r\n"
            "Content-Type: application/octet-stream\r\n\r\n" % boundary).encode()
    tail = ("\r\n--%s--\r\n" % boundary).encode()

    c = http.client.HTTPConnection(host, timeout=60)
    c.putrequest("POST", "/api/v1/firmware")
    c.putheader("Content-Type", "multipart/form-data; boundary=" + boundary)
    c.putheader("Content-Length", str(len(head) + len(data) + len(tail)))
    c.endheaders()
    c.send(head)
    chunk = 16 * 1024
    for i in range(0, len(data), chunk):
        c.send(data[i:i + chunk])
        sent = min(i + chunk, len(data))
        print("\r  %3d%%  %d / %d KB" % (sent * 100 // len(data), sent // 1024, len(data) // 1024), end="", flush=True)
    c.send(tail)
    print()
    r = c.getresponse()
    body = r.read().decode(errors="replace")
    c.close()
    if r.status != 200:
        sys.exit("ota_upload: refused (%d): %s" % (r.status, body))
    print("Written and verified; controller restarting...")

    deadline = time.time() + 60
    time.sleep(3)
    while time.time() < deadline:
        try:
            info = get_json(host, "/api/v1/info", timeout=2)
            if info.get("uptimeS", 1 << 30) < old_uptime or info.get("uptimeS", 99) < 60:
                print("Back online: %s -> %s (built %s)" % (old_version, info.get("version"), info.get("built", "?")))
                print("Reload the web page (Ctrl+Shift+R) to get the new page.")
                return
        except (OSError, ValueError):
            pass
        time.sleep(1)
    sys.exit("ota_upload: the controller did not come back within 60 s; check the LCD or the serial port")


if __name__ == "__main__":
    main()

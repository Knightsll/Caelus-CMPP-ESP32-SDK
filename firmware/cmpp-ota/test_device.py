"""Hardware test for one explicitly selected CMPP OTA test board (changes firmware)."""
import argparse
from hashlib import sha256
import http.client
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import socket
import threading
import time
from uuid import uuid4


class Device:
    def __init__(self, address, uid, token):
        self.conn = http.client.HTTPConnection(address, 8080, timeout=30)
        self.sequence = 0
        self.address = address
        self.uid = uid
        self.headers = {"Content-Type": "application/json", "Accept": "application/json, text/event-stream",
                        "Authorization": "Bearer " + token, "MCP-Protocol-Version": "2025-11-25"}

    def rpc(self, method, params, notification=False):
        msg = dict(jsonrpc="2.0", method=method, params=params)
        if not notification:
            self.sequence += 1
            msg["id"] = self.sequence
        conn = self.conn
        try:
            conn.request("POST", "/mcp", json.dumps(msg), self.headers)
            resp = conn.getresponse()
            body = resp.read().decode()
            if resp.status >= 300:
                raise RuntimeError(f"HTTP {resp.status} for {method}")
            session = resp.getheader("MCP-Session-Id")
            if session:
                self.headers["MCP-Session-Id"] = session
            if notification:
                return
            if not body.lstrip().startswith("{"):
                body = next(line[5:].strip() for line in body.splitlines() if line.startswith("data:"))
            reply = json.loads(body)
            if "error" in reply:
                raise RuntimeError(f"{method}: {reply['error']}")
            return reply["result"]
        except (OSError, http.client.HTTPException):
            conn.close()
            raise

    def connect(self):
        self.conn.close()
        self.headers.pop("MCP-Session-Id", None)
        self.rpc("initialize", {"protocolVersion": "2025-11-25", "capabilities": {},
                                "clientInfo": {"name": "ota-test", "version": "1"}})
        self.rpc("notifications/initialized", {}, notification=True)
        manifest = self.resource("manifest")
        assert manifest["device_id"] == self.uid and manifest["profile_id"] == "caelus.ota-test.v1"
        cap, = manifest["capabilities"]
        assert cap["capability_id"] == "firmware.update" and cap["requires_ack"]
        assert cap["command_types"] == ["firmware.update.start"]

    def resource(self, resource):
        result = self.rpc("resources/read", {"uri": "cmpp://" + resource})
        return json.loads(result["contents"][0]["text"])

    def state(self):
        return self.resource("state")["capabilities"]["firmware.update"]

    def start(self, args, dry_run=False, key=None):
        key = key or str(uuid4())
        cmd = dict(schema="cmpp.command.v1", protocol_version="1.0", command_id=key, trace_id=key,
                   target={"device_id": self.uid, "capability_id": "firmware.update"},
                   command_type="firmware.update.start", requested_by="hardware-test", reason="OTA validation",
                   safety_class="irreversible", arguments=args, ttl_ms=5000, idempotency_key=key,
                   dry_run=dry_run, requires_ack=True)
        return self.rpc("tools/call", {"name": "cmpp.execute", "arguments": {"command": cmd}})["structuredContent"]

    def wait_for(self, predicate, reconnect=False):
        end = time.monotonic() + 960
        stale = False
        while time.monotonic() < end:
            try:
                if stale:
                    self.connect()
                    stale = False
                state = self.state()
                if predicate(state):
                    return state
            except (OSError, http.client.HTTPException):
                stale = reconnect
            except RuntimeError:
                if not reconnect:
                    raise
                stale = True
            time.sleep(.5)
        raise TimeoutError("Device did not reach the expected OTA state")


def exercise(opts):
    image = opts.image.read_bytes()
    assert image[32:36] == bytes.fromhex("3254cdab")
    version = image[48:80].split(b"\0")[0].decode()
    assert image[80:112].split(b"\0")[0] == b"cmpp_ota_test"
    payloads = {"/app.bin": image, "/probe.bin": image[:4096]}
    if opts.rollback_image:
        probe = opts.rollback_image.read_bytes()
        assert probe[48:80].split(b"\0")[0] == b"rollback-probe"
        assert probe[80:112].split(b"\0")[0] == b"cmpp_ota_test"
        payloads["/trial.bin"] = probe
    device = Device(opts.address, opts.uid, os.environ["CMPP_TEST_BEARER"])
    device.connect()
    before = device.state()
    assert before["current_version"] != version, "Test requires two distinguishable versions"
    print("Connected", opts.uid, before, flush=True)

    release_image = threading.Event()
    release_image.set()

    class ImageHandler(BaseHTTPRequestHandler):
        def do_GET(self):
            if self.client_address[0] != opts.address or self.path not in payloads:
                self.send_error(404)
                return
            payload = payloads[self.path]
            self.send_response(200)
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            if self.path == "/app.bin":
                release_image.wait(timeout=15)
            try:
                self.wfile.write(payload)
            except (BrokenPipeError, ConnectionResetError):
                pass

        def log_message(self, *args):
            pass

    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.connect((opts.address, 8080))
        local = sock.getsockname()[0]
    with ThreadingHTTPServer((local, 0), ImageHandler) as server:
        threading.Thread(target=server.serve_forever, daemon=True).start()
        args = dict(url=f"http://{local}:{server.server_port}/app.bin", size=len(image), sha256=sha256(image).hexdigest())
        assert device.start(dict(args, size=0))["status"] == "rejected"
        assert device.start(args, dry_run=True)["effect"] == "no_effect"
        assert device.state() == before
        assert device.start(dict(args, size=len(image)-1))["status"] == "completed"
        device.wait_for(lambda s: s["error"] == "size_mismatch")
        assert device.start(dict(args, url=args["url"].replace("/app.bin", "/probe.bin"), size=4096, sha256="0"*64))["status"] == "completed"
        device.wait_for(lambda s: s["error"] == "sha256_mismatch" and s["current_version"] == before["current_version"])
        print("Argument, dry-run, response length and digest checks passed", flush=True)

        if opts.rollback_image:
            probe = payloads["/trial.bin"]
            trial = dict(args, url=args["url"].replace("/app.bin", "/trial.bin"),
                         size=len(probe), sha256=sha256(probe).hexdigest())
            assert device.start(trial)["effect"] == "committed"
            print("Rollback", device.wait_for(lambda s: s["phase"] == "rolled_back" and
                    s["current_version"] == before["current_version"], reconnect=True), flush=True)

        key = str(uuid4())
        release_image.clear()
        try:
            assert device.start(args, key=key)["effect"] == "committed"
            assert device.start(args, key=key)["idempotent_replay"]
            assert device.start(args)["error"]["code"] == "update_in_progress"
        finally:
            release_image.set()
        after = device.wait_for(lambda s: s["current_version"] == version and s["phase"] == "idle", reconnect=True)
        print("Confirmed upgrade", after, flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("address", help="IPv4 address of the selected board")
    parser.add_argument("uid", help="Expected paired CMPP device UID")
    parser.add_argument("image", type=Path, help="cmpp_ota_test application .bin")
    parser.add_argument("--rollback-image", type=Path, help="Application from tests/rollback-probe to exercise rollback over Wi-Fi")
    exercise(parser.parse_args())

"""Verify pinned public signaling and synthetic WebRTC through TURN (no input)."""
import argparse
import base64
import hashlib
import hmac
import http.client
import json
import secrets
import ssl
import subprocess
import time
from pathlib import Path
from urllib.parse import urlsplit, parse_qs

ROOT = Path(__file__).resolve().parents[1]


class Pinned(http.client.HTTPSConnection):
    def __init__(self, endpoint, pin):
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        context.check_hostname = False
        context.verify_mode = ssl.CERT_NONE
        super().__init__(endpoint.hostname, endpoint.port or 443, timeout=12, context=context)
        self.pin = pin.lower()

    def connect(self):
        super().connect()
        if hashlib.sha256(self.sock.getpeercert(binary_form=True)).hexdigest() != self.pin:
            self.close()
            raise RuntimeError("Server certificate fingerprint mismatch")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--transport", choices=["udp", "tcp", "both"], default="both")
    parser.add_argument("--signaling-only", action="store_true")
    parser.add_argument("--config", type=Path, default=ROOT / "output/server/public-server.json")
    parser.add_argument("--host", type=Path, default=ROOT / "output/windows/rdpplus-host.exe")
    parser.add_argument("--signal", type=Path, default=ROOT / "output/windows/rdpplus-signal.exe")
    args = parser.parse_args()
    config = json.loads(args.config.read_text(encoding="utf-8-sig"))
    endpoint = urlsplit(config["server"])

    def call(method, path, token="", body="", expected=200):
        conn = Pinned(endpoint, config["pin"])
        try:
            conn.request(method, path, body, {"Authorization": "Bearer " + token, "Content-Type": "application/json"})
            response = conn.getresponse()
            data = response.read(262145)
            if len(data) > 262144 or response.status != expected:
                raise RuntimeError(f"Public API returned {response.status} for {method} {path.split('?')[0]}")
            return data.decode()
        finally:
            conn.close()

    assert call("GET", "/healthz") == "rdpplus-public-v1"
    print("PASS: public HTTPS reachable with the expected certificate", flush=True)
    if args.signaling_only:
        directory = ROOT / "output/server" / ("agent-test-" + secrets.token_hex(8))
        directory.mkdir()
        process = subprocess.Popen([str(args.signal), "--public-config", str(args.config), "--session-dir", str(directory)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, creationflags=subprocess.CREATE_NO_WINDOW)
        try:
            deadline = time.monotonic() + 20
            while not (directory / "pairing.txt").exists():
                if process.poll() is not None or time.monotonic() > deadline:
                    raise RuntimeError("Windows public bridge did not start")
                time.sleep(0.1)
            host_address, local_token, mode = (directory / "host.conf").read_text().splitlines()
            assert mode == "public"
            values = {key: value[0] for key, value in parse_qs(urlsplit((directory / "pairing.txt").read_text().strip()).query).items()}
            room, key = values["room"], values["key"]
            client_token = hashlib.sha256(key.encode()).hexdigest()
            nonce = secrets.token_urlsafe(32)
            sdp = "v=0\r\ns=public-bridge-test\r\n"
            mac = base64.urlsafe_b64encode(hmac.new(key.encode(), ("offer\n" + nonce + "\n" + sdp).encode(), hashlib.sha256).digest()).decode().rstrip("=")
            exchange = call("POST", "/v1/offer?room=" + room, client_token, "rp1:" + nonce + ":" + mac + "\n" + sdp, 201)

            def local(method, path, body="", expected=200):
                address = urlsplit(host_address)
                connection = http.client.HTTPConnection(address.hostname, address.port, timeout=15)
                try:
                    connection.request(method, path, body, {"Authorization": "Bearer " + local_token})
                    response = connection.getresponse()
                    data = response.read().decode()
                    assert response.status == expected, response.status
                    return data
                finally:
                    connection.close()

            assert local("GET", "/v1/pending") == exchange + "\n" + sdp
            local("PUT", "/v1/answer?id=" + exchange, sdp, 204)
            signed = call("GET", "/v1/answer?room=" + room + "&id=" + exchange, client_token)
            expected_mac = base64.urlsafe_b64encode(hmac.new(key.encode(), ("answer\n" + exchange + "\n" + sdp).encode(), hashlib.sha256).digest()).decode().rstrip("=")
            assert signed == "rp1:" + exchange + ":" + expected_mac + "\n" + sdp
            assert local("GET", "/v1/ice").startswith("rdpplus-ice-v1\nturn:")
            call("DELETE", "/v1/session?room=" + room + "&id=" + exchange, client_token, expected=204)
            print("PASS: Windows bridge -> public server -> client, signed offer/answer and authenticated TURN configuration", flush=True)
        finally:
            process.terminate()
            process.communicate(timeout=15)
            for name in ["host.conf", "pairing.txt"]:
                path = directory / name
                if path.exists():
                    path.unlink()
        return
    registration = json.loads(call("POST", "/v1/register", config["enrollmentToken"], json.dumps({"clientToken": hashlib.sha256(secrets.token_bytes(32)).hexdigest()}), 201))
    room, token = registration["room"], registration["hostToken"]
    ice_path = ROOT / "tmp/public-relay-ice.conf"
    try:
        transports = ["udp", "tcp"] if args.transport == "both" else [args.transport]
        for transport in transports:
            call("PUT", "/h/v1/lease?room=" + room, token, expected=204)
            ice = json.loads(call("GET", "/h/v1/ice?room=" + room, token))
            url = next(value for value in ice["urls"] if value.endswith("transport=" + transport))
            ice_path.write_text("\n".join(["rdpplus-ice-v1", url, url, ice["username"], ice["password"], "relay", ""]), encoding="utf-8")
            result = subprocess.run([str(args.host), "--relay-self-test", str(ice_path)], timeout=75, capture_output=True, text=True)
            summary=[line for line in result.stdout.splitlines() if 'WebRTC loopback (' in line or 'Takeover encrypted input notice=' in line]
            print(f"TURN/{transport.upper()}: {'; '.join(summary)}", flush=True)
            if result.returncode:
                raise RuntimeError(f"TURN/{transport.upper()} video and data-channel verification failed (exit {result.returncode})")
        print("PASS: synthetic video and encrypted data channel used TURN relay only", flush=True)
    finally:
        if ice_path.exists():
            ice_path.unlink()
        call("DELETE", "/h/v1/unregister?room=" + room, token, expected=204)


if __name__ == "__main__":
    main()

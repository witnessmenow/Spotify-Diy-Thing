#!/usr/bin/env python3
"""Optional localhost callback helper for the Spotify DIY Thing.

Spotify requires an HTTPS redirect URI, except for loopback addresses which may
use plain HTTP. The device cannot use 127.0.0.1 (that always means the machine
running the browser), so the authorization flow redirects to this script instead.

Run this on the computer you will use to authorize the device:

    python3 tools/local_callback.py

Then open the device page, click "Authorize this device with Spotify", and
approve the app. This script receives the authorization code and forwards it to
the device (the device's IP and a per-run state token are passed in the OAuth
`state` parameter).

The listener stops by itself after a code has been forwarded successfully, so the
window during which it is reachable is a few seconds. Start it again if you need
to re-authorize.

If you do not want to run this script, you can paste the callback URL from the
browser's address bar directly into the device page instead.

Security notes:
  * Only loopback is bound, so other machines cannot reach the listener.
  * Requests are rejected unless the Host header is the loopback address and any
    Origin/Referer comes from Spotify. This blocks web pages (including DNS
    rebinding) from driving the listener.
  * Redirects are not followed, so a private host cannot bounce the request to
    an external target.
  * The query string is never logged, because it contains the authorization code.
"""

import argparse
import html
import http.server
import ipaddress
import socketserver
import sys
import urllib.parse
import urllib.request

DEFAULT_PORT = 53682
LOOPBACK_HOST = "127.0.0.1"
SPOTIFY_DOMAINS = ("spotify.com",)


class _NoRedirects(urllib.request.HTTPRedirectHandler):
    """Refuse redirects so an internal host cannot bounce us to another target."""

    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


def _is_spotify_url(value):
    try:
        host = (urllib.parse.urlsplit(value).hostname or "").lower()
    except ValueError:
        return False
    return any(host == domain or host.endswith("." + domain) for domain in SPOTIFY_DOMAINS)


def _is_local_device_url(value):
    """True for the device page (an http://<private-ip>/, *.local or loopback URL).

    The flow starts from a link on the device page, and browsers may keep that
    page as the Referer across the Spotify redirect, so it is a trusted source.
    """
    try:
        parsed = urllib.parse.urlsplit(value)
    except ValueError:
        return False

    if parsed.scheme not in ("http", "https"):
        return False

    host = (parsed.hostname or "").lower()
    if host == "localhost" or host.endswith(".local"):
        return True

    try:
        address = ipaddress.ip_address(host)
    except ValueError:
        return False

    return address.is_private or address.is_link_local or address.is_loopback


def _is_trusted_source(value):
    return _is_spotify_url(value) or _is_local_device_url(value)


def parse_device_state(state):
    """Return (ip, port, nonce) from '<nonce>_<ip>[:port]', or None."""
    nonce, separator, address_text = state.rpartition("_")
    if not separator or not nonce:
        return None

    host, _, port_text = address_text.partition(":")
    try:
        address = ipaddress.IPv4Address(host)
        port = int(port_text) if port_text else 80
    except ValueError:
        return None

    if not address.is_private and not address.is_link_local:
        return None
    if not 1 <= port <= 65535:
        return None

    return str(address), port, nonce


class CallbackHandler(http.server.BaseHTTPRequestHandler):
    server_version = "SpotifyDiyCallback/1.0"
    sys_version = ""

    def do_GET(self):
        reason = self._rejection_reason()
        if reason:
            self._log_rejection(reason)
            self._send("Rejected request: {}.".format(html.escape(reason)), 403)
            return

        parsed = urllib.parse.urlparse(self.path)
        if parsed.path.rstrip("/") != "/callback":
            self._send("Not found", 404)
            return

        params = urllib.parse.parse_qs(parsed.query)
        error = params.get("error", [None])[0]
        code = params.get("code", [None])[0]
        state = params.get("state", [""])[0]

        if error:
            self._send("Spotify returned an error: {}".format(html.escape(error)), 400)
            return

        if not code:
            self._send("No authorization code was provided.", 400)
            return

        device = parse_device_state(state)
        if device is None:
            self._send(
                "Authorization received, but the device address was missing or "
                "invalid.<br>Paste this full URL into the device page:<br><code>{}</code>".format(
                    html.escape(self.path)
                ),
                400,
            )
            return

        ip, port, _nonce = device
        target = "http://{}:{}/callback/?{}".format(
            ip, port, urllib.parse.urlencode({"code": code, "state": state})
        )

        try:
            opener = urllib.request.build_opener(_NoRedirects)
            with opener.open(target, timeout=10) as response:
                body = response.read().decode("utf-8", "replace")
            self._send(body, 200)
            self.server.done = True
        except Exception as exc:  # noqa: BLE001 - show the error to the user
            self._send(
                "Could not reach the device at {}:{}: {}.<br>"
                "Paste this full URL into the device page:<br><code>{}</code>".format(
                    ip, port, html.escape(str(exc)), html.escape(self.path)
                ),
                502,
            )

    def _rejection_reason(self):
        """Return why the request should be refused, or None to accept it."""
        port = self.server.server_address[1]
        host = (self.headers.get("Host") or "").strip().lower()
        allowed_hosts = {
            LOOPBACK_HOST + ":" + str(port),
            "localhost:" + str(port),
            "[::1]:" + str(port),
            LOOPBACK_HOST,
            "localhost",
            "[::1]",
        }
        if host not in allowed_hosts:
            return "unexpected Host header ({})".format(host or "missing")

        origin = self.headers.get("Origin")
        if origin and not _is_trusted_source(origin):
            return "unexpected Origin ({}); expected Spotify or the device page".format(origin)

        referer = self.headers.get("Referer")
        if referer and not _is_trusted_source(referer):
            return "unexpected Referer ({}); expected Spotify or the device page".format(referer)

        # Sec-Fetch-Dest is the reliable signal for a top-level navigation.
        # fetch()/XHR report "empty", images "image", scripts "script", etc.
        dest = self.headers.get("Sec-Fetch-Dest")
        if dest and dest != "document":
            return "not a top-level navigation (Sec-Fetch-Dest: {})".format(dest)

        return None

    def _log_rejection(self, reason):
        sys.stdout.write(
            "[callback] rejected: {}\n"
            "           Host={} Origin={} Referer={}\n".format(
                reason,
                self.headers.get("Host"),
                self.headers.get("Origin"),
                self.headers.get("Referer"),
            )
        )
        sys.stdout.flush()

    def _send(self, body, status):
        if "<html>" not in body:
            body = "<html><body><p>{}</p></body></html>".format(body)
        payload = body.encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(payload)))
        self.send_header("X-Content-Type-Options", "nosniff")
        self.end_headers()
        self.wfile.write(payload)

    def log_message(self, fmt, *args):
        # Never log the query string: it contains the authorization code.
        path = urllib.parse.urlsplit(self.path).path or "-"
        sys.stdout.write("[callback] {} {}\n".format(self.command or "-", path))
        sys.stdout.flush()


class ReusableTCPServer(socketserver.TCPServer):
    allow_reuse_address = True
    done = False


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--port",
        type=int,
        default=DEFAULT_PORT,
        help="loopback port to listen on (default: %(default)s)",
    )
    args = parser.parse_args()

    with ReusableTCPServer((LOOPBACK_HOST, args.port), CallbackHandler) as server:
        print(
            "Listening on http://127.0.0.1:{}/callback\n"
            "Leave this running while you authorize the device; it stops after\n"
            "the code has been forwarded.".format(args.port)
        )
        try:
            while not server.done:
                server.handle_request()
        except KeyboardInterrupt:
            print("\nStopped.")
            return

        print("Authorization forwarded. Listener stopped.")


if __name__ == "__main__":
    main()

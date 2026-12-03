"""One-time Spotify login: gets a refresh token and writes it into include/secrets.h.

Usage:  python tools/get_refresh_token.py
Needs SPOTIFY_CLIENT_ID / SPOTIFY_CLIENT_SECRET already filled in include/secrets.h,
and http://127.0.0.1:8888/callback added as a Redirect URI in your Spotify app.
"""
import base64
import http.server
import json
import pathlib
import re
import secrets
import sys
import urllib.parse
import urllib.request
import webbrowser

REDIRECT_URI = "http://127.0.0.1:8888/callback"
SCOPES = "user-read-currently-playing user-read-playback-state user-modify-playback-state"
SECRETS = pathlib.Path(__file__).resolve().parent.parent / "include" / "secrets.h"


def read_define(text, name):
    m = re.search(rf'#define\s+{name}\s+"([^"]*)"', text)
    return m.group(1) if m else ""


def main():
    if not SECRETS.exists():
        sys.exit(f"Missing {SECRETS}. Copy secrets.example.h to secrets.h and fill it in first.")
    text = SECRETS.read_text(encoding="utf-8")
    client_id = read_define(text, "SPOTIFY_CLIENT_ID")
    client_secret = read_define(text, "SPOTIFY_CLIENT_SECRET")
    if not client_id or "paste" in client_id or not client_secret or "paste" in client_secret:
        sys.exit("Fill in SPOTIFY_CLIENT_ID and SPOTIFY_CLIENT_SECRET in include/secrets.h first.")

    state = secrets.token_urlsafe(16)
    auth_url = "https://accounts.spotify.com/authorize?" + urllib.parse.urlencode({
        "client_id": client_id,
        "response_type": "code",
        "redirect_uri": REDIRECT_URI,
        "scope": SCOPES,
        "state": state,
    })

    result = {}

    class Handler(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            q = urllib.parse.parse_qs(urllib.parse.urlparse(self.path).query)
            if q.get("state", [""])[0] != state:
                self.send_response(400); self.end_headers(); return
            result["code"] = q.get("code", [""])[0]
            result["error"] = q.get("error", [""])[0]
            self.send_response(200)
            self.send_header("Content-Type", "text/html")
            self.end_headers()
            msg = "Done! You can close this tab." if result["code"] else f"Error: {result['error']}"
            self.wfile.write(f"<h2 style='font-family:sans-serif'>{msg}</h2>".encode())

        def log_message(self, *a):
            pass

    server = http.server.HTTPServer(("127.0.0.1", 8888), Handler)
    print("Opening browser for Spotify login...\nIf it doesn't open, visit:\n" + auth_url)
    webbrowser.open(auth_url)
    while "code" not in result:
        server.handle_request()
    server.server_close()

    if not result["code"]:
        sys.exit(f"Spotify returned an error: {result['error']}")

    basic = base64.b64encode(f"{client_id}:{client_secret}".encode()).decode()
    req = urllib.request.Request(
        "https://accounts.spotify.com/api/token",
        data=urllib.parse.urlencode({
            "grant_type": "authorization_code",
            "code": result["code"],
            "redirect_uri": REDIRECT_URI,
        }).encode(),
        headers={"Authorization": f"Basic {basic}",
                 "Content-Type": "application/x-www-form-urlencoded"},
    )
    try:
        with urllib.request.urlopen(req) as resp:
            tokens = json.load(resp)
    except urllib.error.HTTPError as e:
        sys.exit(f"Token exchange failed: {e.code} {e.read().decode()}")

    refresh = tokens["refresh_token"]
    new_text = re.sub(r'(#define\s+SPOTIFY_REFRESH_TOKEN\s+)"[^"]*"',
                      lambda m: f'{m.group(1)}"{refresh}"', text)
    SECRETS.write_text(new_text, encoding="utf-8")
    print("Refresh token saved to include/secrets.h")


if __name__ == "__main__":
    main()

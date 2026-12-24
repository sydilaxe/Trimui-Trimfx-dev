#!/usr/bin/env python3
"""A local stand-in for GitHub's releases, to test an app's update (brickio's appupdate.c) without the internet.

Serves the --asset files in DIR (one or more) as the assets of a release tagged TAG, the way GitHub does: the API's
latest-release JSON, then a download link that redirects (with a ~1000-character signed URL) to the file itself.

  python3 fake_github.py DIR --asset App-mustardos.muxapp [--port 8766] [--tag v9.9.9] [--tls CERT KEY]
  (--tls: over HTTPS with that certificate, e.g. a self-signed one the app must not trust)
  APP_UPDATE_API=http://127.0.0.1:8766/latest.json build/app_update APP_DIR

Endpoints:  /latest.json  /download/TAG/ASSET  /asset/ASSET?sig=...
"""
import argparse
import json
import os
import ssl
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dir")
    ap.add_argument("--port", type=int, default=8766)
    ap.add_argument("--tag", default="v9.9.9")
    ap.add_argument("--asset", action="append", required=True)
    ap.add_argument("--tls", nargs=2, metavar=("CERT", "KEY"))
    args = ap.parse_args()
    assets = args.asset
    base = f"{'https' if args.tls else 'http'}://127.0.0.1:{args.port}"

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *a):
            pass

        def send(self, body, status=200):
            self.send_response(status)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            if self.path == "/latest.json":
                release = {"tag_name": args.tag, "assets": [
                    {"name": "notes.txt", "browser_download_url": f"{base}/download/{args.tag}/notes.txt"}] + [
                    {"name": a, "browser_download_url": f"{base}/download/{args.tag}/{a}"} for a in assets]}
                self.send(json.dumps(release, indent=2).encode())
            elif self.path.startswith(f"/download/{args.tag}/") and self.path.split("/")[-1] in assets:
                self.send_response(302)
                self.send_header("Location", f"{base}/asset/{self.path.split('/')[-1]}?sig=" + "x" * 1000)
                self.send_header("Content-Length", "0")
                self.end_headers()
            elif self.path.startswith("/asset/") and self.path[7:].split("?")[0] in assets:
                with open(os.path.join(args.dir, self.path[7:].split("?")[0]), "rb") as f:
                    self.send(f.read())
            else:
                self.send(b"not found", 404)

    server = ThreadingHTTPServer(("127.0.0.1", args.port), Handler)
    if args.tls:
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(*args.tls)
        server.socket = ctx.wrap_socket(server.socket, server_side=True)
    server.serve_forever()


if __name__ == "__main__":
    main()

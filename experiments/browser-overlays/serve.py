#!/usr/bin/env python3
"""Browser-overlay experiment: WebRTC out of an RTP/H.264 stream, plus the client page.

mxl-mv-encode sends the head as RTP/H.264 to udp://127.0.0.1:<rtp-port> (RTP timestamp =
grain index x ticks). Each viewer gets a webrtcbin fed from one tee, so the payloader's RTP
timestamps reach the browser unchanged (no re-encode, no re-payload per viewer).

Signalling (experiment, not WHEP): the server offers, the browser answers.
  POST /offer            -> {"id": n, "sdp": "..."}   (ICE gathered, no trickle)
  POST /answer/<id>      body: answer SDP
  DELETE /session/<id>
Static files: client/ (index.html, overlay.js).
"""
import argparse
import json
import os
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

import gi

gi.require_version("Gst", "1.0")
gi.require_version("GstWebRTC", "1.0")
gi.require_version("GstSdp", "1.0")
from gi.repository import GLib, Gst, GstSdp, GstWebRTC  # noqa: E402

Gst.init(None)
HERE = os.path.dirname(os.path.abspath(__file__))
CLIENT = os.path.join(HERE, "client")
RTP_CAPS = ("application/x-rtp,media=video,encoding-name=H264,payload=96,clock-rate=90000,"
            "packetization-mode=(string)1,profile-level-id=(string)42e01f")


class Hub:
    def __init__(self, port):
        self.pipeline = Gst.parse_launch(
            f'udpsrc port={port} buffer-size=8388608 caps="{RTP_CAPS}" ! queue ! tee name=t allow-not-linked=true')
        self.tee = self.pipeline.get_by_name("t")
        self.sessions = {}
        self.next_id = 1
        self.lock = threading.Lock()
        self.pipeline.set_state(Gst.State.PLAYING)

    def offer(self):
        done = threading.Event()
        result = {}

        def build():
            sid = self.next_id
            self.next_id += 1
            queue = Gst.ElementFactory.make("queue")
            queue.set_property("leaky", 2)
            webrtc = Gst.ElementFactory.make("webrtcbin")
            webrtc.set_property("bundle-policy", GstWebRTC.WebRTCBundlePolicy.MAX_BUNDLE)
            webrtc.set_property("latency", 0)
            self.pipeline.add(queue)
            self.pipeline.add(webrtc)
            sink = webrtc.request_pad_simple("sink_%u")
            queue.get_static_pad("src").link(sink)
            trans = sink.get_property("transceiver")
            trans.set_property("direction", GstWebRTC.WebRTCRTPTransceiverDirection.SENDONLY)
            tee_pad = self.tee.request_pad_simple("src_%u")
            tee_pad.link(queue.get_static_pad("sink"))
            queue.sync_state_with_parent()
            webrtc.sync_state_with_parent()
            self.sessions[sid] = (webrtc, queue, tee_pad)

            def on_gathering(element, _pspec):
                if element.get_property("ice-gathering-state") == GstWebRTC.WebRTCICEGatheringState.COMPLETE and "sdp" not in result:
                    result["sdp"] = element.get_property("local-description").sdp.as_text()
                    result["id"] = sid
                    done.set()

            webrtc.connect("notify::ice-gathering-state", on_gathering)

            # A viewer that went away (tab closed, browser killed) is removed from the tee, so
            # a dead branch never holds the others.
            def on_state(element, _pspec):
                state = element.get_property("connection-state")
                if state in (GstWebRTC.WebRTCPeerConnectionState.FAILED, GstWebRTC.WebRTCPeerConnectionState.CLOSED,
                             GstWebRTC.WebRTCPeerConnectionState.DISCONNECTED):
                    self.close(sid)

            webrtc.connect("notify::connection-state", on_state)

            def on_offer(promise, _):
                reply = promise.get_reply()
                offer = reply.get_value("offer")
                webrtc.emit("set-local-description", offer, Gst.Promise.new())

            webrtc.emit("create-offer", None, Gst.Promise.new_with_change_func(on_offer, None))
            return False

        GLib.idle_add(build)
        if not done.wait(10):
            raise RuntimeError("ICE gathering timed out")
        return result

    def answer(self, sid, sdp_text):
        webrtc = self.sessions[sid][0]
        _, sdp = GstSdp.SDPMessage.new_from_text(sdp_text)
        answer = GstWebRTC.WebRTCSessionDescription.new(GstWebRTC.WebRTCSDPType.ANSWER, sdp)
        promise = Gst.Promise.new()
        webrtc.emit("set-remote-description", answer, promise)
        promise.wait()

    def close(self, sid):
        def drop():
            webrtc, queue, tee_pad = self.sessions.pop(sid, (None, None, None))
            if webrtc is None:
                return False
            tee_pad.unlink(queue.get_static_pad("sink"))
            self.tee.release_request_pad(tee_pad)
            for element in (queue, webrtc):
                element.set_state(Gst.State.NULL)
                self.pipeline.remove(element)
            return False

        GLib.idle_add(drop)


HUB = None
TYPES = {".html": "text/html; charset=utf-8", ".js": "text/javascript", ".css": "text/css", ".json": "application/json"}


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def reply(self, code, body=b"", ctype="application/json"):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        path = self.path.split("?")[0]
        if path == "/":
            path = "/index.html"
        file = os.path.normpath(os.path.join(CLIENT, path.lstrip("/")))
        if not file.startswith(CLIENT) or not os.path.isfile(file):
            return self.reply(404, b"not found", "text/plain")
        with open(file, "rb") as f:
            self.reply(200, f.read(), TYPES.get(os.path.splitext(file)[1], "application/octet-stream"))

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(length).decode()
        if self.path == "/offer":
            return self.reply(200, json.dumps(HUB.offer()).encode())
        if self.path.startswith("/answer/"):
            HUB.answer(int(self.path.split("/")[2]), body)
            return self.reply(204)
        self.reply(404)

    def do_DELETE(self):
        if self.path.startswith("/session/"):
            HUB.close(int(self.path.split("/")[2]))
            return self.reply(204)
        self.reply(404)


def main():
    global HUB
    parser = argparse.ArgumentParser()
    parser.add_argument("--rtp-port", type=int, default=5004)
    parser.add_argument("--http-port", type=int, default=8080)
    args = parser.parse_args()
    HUB = Hub(args.rtp_port)
    loop = GLib.MainLoop()
    threading.Thread(target=loop.run, daemon=True).start()
    ThreadingHTTPServer(("0.0.0.0", args.http_port), Handler).serve_forever()


if __name__ == "__main__":
    main()

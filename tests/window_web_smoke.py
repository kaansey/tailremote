#!/usr/bin/env python3
"""Exercise the window-only entry point in isolated Chromium, without a real host or screen.
Responses use in-page fixtures. The video sender is a second WebRTC peer sourcing a synthetic
canvas, not a desktop capture. Run: python3 tests/window_web_smoke.py
"""
from __future__ import annotations

import functools
import http.server
from pathlib import Path
import tempfile
import threading
import time

from e2e.smoke.cdp import CDPClient
from e2e.smoke.web_harness import find_chrome, launch_chrome, open_cdp_target


FIXTURE = r"""
const realFetch = window.fetch.bind(window);
window.calls = [];
window.controlMessages = [];
window.mode = 'legacy';
window.fetch = async (path, opts = {}) => {
  if (typeof path !== 'string' || !path.startsWith('/api/')) return realFetch(path, opts);
  const body = opts.body ? JSON.parse(opts.body) : {};
  calls.push({path,body,method:opts.method || 'GET'});
  const json = (obj,status=200) => new Response(JSON.stringify(obj), {status});
  if (path === '/api/status') return mode === 'auth' ? json({authRequired:true},401) :
    json({sessionLocked:mode==='locked',windowCapture:mode==='legacy'?undefined:
      {supported:true,viewOnly:true,selection:mode === 'portal' ? 'host-picker' : 'list'}});
  if (path === '/api/windows') return json({windows:[{id:'one-time-ticket',app:'Demo',title:'<b>Fixture</b>'}]});
  if (path === '/api/auth') { window.mode='list'; return json({}); }
  if (path === '/api/window-offer') {
    if (mode === 'stale') return json({error:'Window unavailable'},409);
    if (mode === 'ack-missing') return json({sessionID:'unconfirmed',sdp:'not a window answer'});
    const remote = window.testPeer = new RTCPeerConnection({iceServers:[]});
    remote.ondatachannel = ({channel}) => {
      window.testChannel=channel;
      channel.onmessage = ({data}) => controlMessages.push(data);
    };
    const canvas = document.createElement('canvas');
    const ctx = canvas.getContext('2d'); let tick=0;
    window.paintTimer = setInterval(() => { ctx.fillStyle = ++tick%2?'red':'blue'; ctx.fillRect(0,0,180,90); },70);
    remote.addTrack(canvas.captureStream(15).getVideoTracks()[0]);
    await remote.setRemoteDescription({type:'offer',sdp:body.sdp});
    await remote.setLocalDescription(await remote.createAnswer());
    if (remote.iceGatheringState !== 'complete') await new Promise(resolve => {
      remote.onicegatheringstatechange = () => { if (remote.iceGatheringState === 'complete') resolve(); };
    });
    return json({sessionID:'fixture-session',sdp:remote.localDescription.sdp,viewOnly:true});
  }
  if (path.startsWith('/api/sessions/') && opts.method==='DELETE') {
    clearInterval(window.paintTimer); window.testPeer?.close(); return json({});
  }
  throw new Error('Unexpected API request: ' + path);
};
"""


def main():
    directory = Path(__file__).resolve().parents[1] / "web"
    handler = functools.partial(http.server.SimpleHTTPRequestHandler, directory=str(directory))
    with tempfile.TemporaryDirectory() as td, http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler) as server:
        threading.Thread(target=server.serve_forever, daemon=True).start()
        proc, ws = launch_chrome(find_chrome(), Path(td))
        cdp = CDPClient(ws)
        try:
            _, sid = open_cdp_target(cdp)
            cdp.call("Page.addScriptToEvaluateOnNewDocument", {"source": FIXTURE}, session_id=sid)
            cdp.call("Page.navigate", {"url": f"http://127.0.0.1:{server.server_port}/window.html"}, session_id=sid)
            run = lambda expr: cdp.evaluate(expr, sid)

            def wait(expr):
                start = time.monotonic()
                while time.monotonic() - start < 30:
                    if run(expr):
                        return
                    time.sleep(.10)
                info = run("({status:windowStatus.textContent,remote:window.testPeer?.connectionState,ice:window.testPeer?.iceGatheringState,received:windowVideo.readyState,control:window.controlMessages,paths:window.calls?.map(x=>x.path)})")
                raise AssertionError(f"Timed out: {expr}: {info}")

            wait("windowStatus.textContent.includes('does not offer')")
            assert run("calls.map(x=>x.path)") == ["/api/status"]
            run("mode='locked';windowRefresh.click()")
            wait("windowStatus.textContent.includes('locked')")
            assert run("calls.every(x=>x.path==='/api/status')")
            run("mode='auth';windowRefresh.click()")
            wait("!windowAuth.hidden")
            run("windowCode.value='123456';windowAuth.requestSubmit()")
            wait("!windowPicker.hidden && windowList.options.length===2")
            assert run("windowList.options[1].text") == "Demo · <b>Fixture</b>"
            assert run("windowList.querySelector('b')===null && windowList.value===''")
            run("mode='stale';windowList.value='one-time-ticket';windowPicker.requestSubmit()")
            wait("windowStatus.textContent.includes('unavailable')")
            assert run("windowVideo.hidden && !windowVideo.srcObject")
            run("mode='ack-missing';windowRefresh.click()")
            wait("!windowPicker.hidden")
            run("windowList.value='one-time-ticket';windowPicker.requestSubmit()")
            wait("calls.some(x=>x.path==='/api/sessions/unconfirmed'&&x.method==='DELETE')")
            assert run("windowVideo.hidden")
            run("mode='portal';windowRefresh.click()")
            wait("!windowPicker.hidden && windowList.hidden")
            run("windowPicker.requestSubmit()")
            wait("!windowVideo.hidden && windowVideo.videoWidth>0 && windowStatus.textContent.includes('Live')")
            offer = run("calls.filter(x=>x.path==='/api/window-offer').at(-1).body")
            assert offer["windowId"] == "portal" and offer["audio"] is False
            assert "displayID" not in offer and "m=audio" not in offer["sdp"] and "m=video" in offer["sdp"]
            wait("controlMessages.includes('video-ready')")
            run("testChannel.send('session-locked')")
            wait("windowVideo.hidden && !windowVideo.srcObject && windowStop.hidden")
            assert run("!calls.some(x=>x.path==='/api/offer') && !JSON.stringify(localStorage).includes('Fixture')")
            assert set(run("controlMessages")) <= {"request-keyframe", "video-ready"}
            print("PASS: legacy/locked/auth, literal picker labels, stale ticket, missing acknowledgement, host picker, actual synthetic WebRTC video, lock teardown, no desktop offer.")
        finally:
            cdp.close()
            proc.terminate()
            proc.wait(timeout=10)
            server.shutdown()


if __name__ == "__main__":
    main()

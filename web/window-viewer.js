import { api, getClientId } from './api.js';
import { initLanguage, t } from './i18n.js';

export function windowSelection(host) {
  const cap = host?.windowCapture;
  return cap?.supported === true && cap.viewOnly === true &&
    (cap.selection === 'list' || cap.selection === 'host-picker') ? cap.selection : null;
}

// This is separate from the desktop session state machine: there is no display
// ID, full-screen offer, input sender, audio track, transfer or automatic retry.
export function startWindowViewer() {
  initLanguage();
  const el = (id) => document.getElementById(id);
  const picker = el('windowPicker'), list = el('windowList'), video = el('windowVideo');
  const auth = el('windowAuth'), refresh = el('windowRefresh'), stop = el('windowStop');
  const status = (message) => { el('windowStatus').textContent = message; };
  let revision = 0, peer = null, sessionID = '', mode = null, timer;
  function forgetSession(id) {
    if (typeof id === 'string' && id) {
      fetch('/api/sessions/' + encodeURIComponent(id), { method: 'DELETE', keepalive: true }).catch(() => {});
    }
  }
  function clear() {
    ++revision;
    clearTimeout(timer);
    const prev = peer;
    peer = null;
    prev?.close();
    forgetSession(sessionID);
    sessionID = '';
    video.onplaying = null;
    video.hidden = true;
    video.srcObject = null;
    list.replaceChildren();
    picker.hidden = auth.hidden = stop.hidden = true;
    refresh.disabled = false;
    mode = null;
  }
  function errorState(error) {
    clear();
    if (error?.status === 401 || error?.authRequired) {
      auth.hidden = false;
      status(t('conn.authPlaceholder'));
      el('windowCode').focus();
    } else {
      status(error?.message || t('window.ended'));
    }
  }
  async function load() {
    clear();
    const rev = revision;
    refresh.disabled = true;
    status(t('hud.connecting'));
    try {
      const host = await api('/api/status');
      if (rev !== revision) return;
      if (host.sessionLocked) throw new Error(t('conn.sessionLocked'));
      if (host.sameDevice) throw new Error(t('conn.sameDevice'));
      mode = windowSelection(host);
      if (!mode) throw new Error(t('window.unsupported'));
      const portal = mode === 'host-picker';
      list.disabled = list.hidden = el('windowLabel').hidden = portal;
      el('windowStart').textContent = t(portal ? 'window.portal' : 'window.view');
      if (portal) {
        status(t('window.portalHint'));
      } else {
        const { windows } = await api('/api/windows');
        if (rev !== revision) return;
        // Never put titles or tickets in markup, URLs, logs or storage.
        list.add(new Option(t('window.placeholder'), ''));
        for (const w of Array.isArray(windows) ? windows : []) {
          if (typeof w?.id !== 'string' || !w.id || typeof w.title !== 'string') continue;
          const label = [typeof w.app === 'string' && w.app !== w.title ? w.app : '', w.title]
            .filter(Boolean).join(' · ');
          if (label) list.add(new Option(label, w.id));
        }
        if (list.length === 1) throw new Error(t('window.none'));
        status('');
      }
      picker.hidden = false;
      refresh.disabled = false;
    } catch (e) { if (rev === revision) errorState(e); }
  }
  picker.onsubmit = async (e) => {
    e.preventDefault();
    const portal = mode === 'host-picker';
    const id = portal ? 'portal' : list.value;
    if (!mode || !id || picker.hidden) return;
    clear();
    const rev = revision;
    refresh.disabled = true;
    stop.hidden = false;
    status(t(portal ? 'window.waitHost' : 'window.wait'));
    try {
      const pc = peer = new RTCPeerConnection({ iceServers: [] });
      const end = () => { if (peer === pc) errorState(); };
      pc.onconnectionstatechange = () => {
        if (['failed', 'closed', 'disconnected'].includes(pc.connectionState)) end();
      };
      // The protocol uses the historical "input" channel for two video control
      // messages as well. This page never binds keyboard/pointer/clipboard input.
      const channel = pc.createDataChannel('input');
      channel.onclose = end;
      channel.onmessage = ({ data }) => {
        if (['session-locked', 'session-replaced', 'direction-switched', 'window-closed'].includes(data)) end();
      };
      let decoded = false;
      channel.onopen = () => { if (peer === pc) channel.send(decoded ? 'video-ready' : 'request-keyframe'); };
      video.onplaying = () => {
        if (peer !== pc || decoded) return;
        decoded = true;
        clearTimeout(timer);
        video.hidden = false;
        status(t('window.live'));
        if (channel.readyState === 'open') channel.send('video-ready');
      };
      pc.ontrack = ({ track }) => {
        if (peer !== pc || track.kind !== 'video') return;
        track.onended = end;
        track.onmute = () => { if (decoded) end(); };
        video.srcObject = new MediaStream([track]);
        video.play().catch(end);
      };
      pc.addTransceiver('video', { direction: 'recvonly' });
      await pc.setLocalDescription(await pc.createOffer());
      if (rev !== revision) return;
      const answer = await api('/api/window-offer', 'POST', {
        windowId: id, sdp: pc.localDescription.sdp, codec: 'H264',
        fps: 30, audio: false, showCursor: false, clientId: getClientId(),
      });
      if (rev !== revision) { forgetSession(answer.sessionID); return; }
      sessionID = answer.sessionID;
      if (answer.viewOnly !== true || typeof sessionID !== 'string' || !sessionID || typeof answer.sdp !== 'string') throw new Error(t('window.ended'));
      // The Linux host may prompt after signaling completes. Give the person
      // at the host time to pick a window, without auto-retrying the prompt.
      timer = setTimeout(end, portal ? 150000 : 30000);
      await pc.setRemoteDescription({ type: 'answer', sdp: answer.sdp });
    } catch (err) { if (rev === revision) errorState(err); }
  };
  auth.onsubmit = async (e) => {
    e.preventDefault();
    const code = el('windowCode');
    const token = code.value.trim();
    code.value = '';
    const rev = revision;
    try {
      await api('/api/auth', 'POST', { token });
      if (rev === revision) await load();
    } catch (err) { if (rev === revision) { errorState(err); status(err.message); } }
  };
  refresh.onclick = load;
  stop.onclick = () => { clear(); status(t('window.ended')); };
  window.addEventListener('pagehide', clear);
  window.addEventListener('pageshow', (e) => { if (e.persisted) load(); });
  load();
}

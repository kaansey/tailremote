# Single-window viewing (review prototype)

**View, not control.** The host streams one native window over the existing video transport. If you select an Xcode editor, overlapping Chrome and Spotify windows are not video sources. You cannot type into Xcode in this mode. This is not a shared application workspace: a separate simulator, dialog or second editor may require a new selection. A window can still display sensitive content inside its own surface.

In the browser's **Display** panel choose **View a single window**, or open `/window.html` directly on the same authorized host. Direct navigation does **not** start a desktop session first. Pick a window and select **View window**; on supported Linux systems, someone at the host must choose it in the OS picker. Stop ends the session. A closed window, expired selection, lock or failed connection never triggers an automatic desktop offer. **Open full desktop** is a separate, explicit action.

| Host | Source | Current limits |
| --- | --- | --- |
| macOS | ScreenCaptureKit desktop-independent window | Requires screen-recording permission and an unlocked, active host. Offers a list of on-screen windows; uses a fixed output size. A minimized or missing target ends the session. |
| Linux/Wayland | xdg-desktop-portal ScreenCast + PipeWire | Requires WINDOW source support, source-type metadata and a monitored unlocked graphical session. The host portal must confirm exactly one window; monitor, missing type or cancelled selection is not accepted. No stored consent token. Not an X11 or unattended picker. Availability depends on the compositor and portal, not just the distribution. |
| Windows | Windows.Graphics.Capture window item | **Development build only, off by default.** See [Windows build and validation notes](../windows/README.md). Resize ends the prototype session; choose the window again. |
| Existing native viewers | No UI changes in this repository | Continue to use the desktop. Adding a picker to a separately distributed viewer requires a client update. |

### Client protocol

1. Under normal host authentication, check `GET /api/status` for top-level `windowCapture: { supported: true, viewOnly: true, selection: "list" | "host-picker" }`. Omission, unsupported values, or a locked host mean no picker. Ordinary status does not contain window titles.
2. With `list`, request `GET /api/windows` on demand. The response is `{"windows":[{"id":"<opaque selection>","title":"…","app":"…"}]}` (`app` is optional). Treat selection IDs as transient and private: do not persist or log them. With `host-picker`, use the `portal` selector; do not request titles from Linux.
3. Post a video-only SDP offer to **`/api/window-offer`** with `windowId`, `sdp`, `clientId`, `fps`, `audio:false`, and no display ID. The browser requests H.264. Require `viewOnly:true`, `sessionID`, and `sdp` before applying the answer. Never send these offers to the desktop endpoint: older hosts can ignore unknown JSON fields. There is no system audio track or remote-control UI; the historical `input` channel is used solely for video readiness/keyframe feedback.
4. Close with the existing `DELETE /api/sessions/<id>`. Reconnect by explicitly refreshing/reselecting, not by opening a display. No new public listener or third-party service is needed.

This limits what a **window session** sends and accepts. It is not a new account/permission tier: a peer already authorized for an ordinary full desktop can still start a separate desktop session under the host's normal policy. Do not use this prototype to grant strangers restricted access.

### Before enabling interactive control

- Require an explicit host capability and viewer opt-in; have separate view-only and control permissions and avoid assigning unscoped host access to a window-scoped credential.
- Bind every action to a still-live window and owner. Use a target-scoped OS delivery mechanism, **not** global event injection after a focus check. A focus race, stale geometry or unsupported OS API must leave control disabled.
- Test typing, clicking and drag release while another app steals focus, the window moves/resizes between differently scaled displays, or a modal dialog appears. The unrelated app must receive no events. Explicitly select any additional window; don't include all process windows by default.
- Cover Alt/Command-Tab, OS hotkeys, secure prompts, lock/unlock, target close/recreation, reconnect and cancellation while keys/buttons are down. Clear held state without delivering input to a newly focused app.
- Compare native output on real hardware with another app occluding the target and playing audio. Verify only the chosen window appears, no unrelated audio is negotiated, and legacy clients still stream normally. Where these guarantees cannot be met, keep the platform view-only.

#include "transfer/DropTargetProbe.h"
#include "HostInternal.h"
#include "I18n.h"
#include "Service.h"
#include "WinFs.h"
#include "media/WindowCapturePolicy.h"
#include "media/GraphicsCapture.h"
#include <dwmapi.h>
#include <objbase.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iterator>

namespace tv::host_detail {
namespace {
bool generateId(std::string& out, std::string* err = nullptr) {
    GUID value{};
    if (!setHrError(CoCreateGuid(&value), "Session ID", err)) return false;
    wchar_t str[40]{}; StringFromGUID2(value, str, 40);
    out.clear();
    for (auto c : std::wstring_view(str).substr(1, 36)) out += char(c);
    return true;
}
bool parseFrameRate(JsonVal value, int& out, std::string* err = nullptr) {
    if (value.isInt()) {
        int64_t v = value.i64();
        for (int fps : {30, 60, 90, 120}) if (v == fps) { out = fps; return true; }
    }
    if (err) *err = "Unsupported frame rate";
    return false;
}
bool parseBitrateLimit(JsonVal body, int& out, std::string* err = nullptr) {
    auto value = body["maxBitrateMbps"];
    if (value.isNull()) { out = 50000000; return true; }
    if (!value.isInt()) {
        if (err) *err = "Expected an integer bitrate limit";
        return false;
    }
    out = int(std::clamp(value.num(), 1., 50.)) * 1000000;
    return true;
}
struct StreamOptions {
    std::optional<int> fps;
    std::optional<int> cap;
    std::optional<bool> showCursor;
    std::optional<PixelSize> maxSize;
};
bool parseStreamOptions(JsonVal body, StreamOptions& out, std::string* err = nullptr) {
    if (!body["fps"].isNull()) {
        int v = 0;
        if (!parseFrameRate(body["fps"], v, err)) return false;
        out.fps = v;
    }
    if (body.boolean("updateBitrate", false)) {
        int v = 0;
        if (!parseBitrateLimit(body, v, err)) return false;
        out.cap = v;
    }
    if (body.boolean("updateMaxSize", false)) {
        const auto w = body["maxWidth"], h = body["maxHeight"];
        if (!w.isInt() || !h.isInt() || !((w.i64() == 0 && h.i64() == 0) ||
            (w.i64() >= 320 && w.i64() <= 16384 && h.i64() >= 320 && h.i64() <= 16384))) {
            if (err) *err = "Invalid capture size";
            return false;
        }
        out.maxSize = PixelSize{static_cast<int>(w.i64()), static_cast<int>(h.i64())};
    }
    if (body["showCursor"].isBool()) out.showCursor = body.boolean("showCursor");
    return true;
}
bool parseFiniteDouble(const std::string& raw, double& out) {
    if (raw.empty()) return false;
    char* end = nullptr;
    double v = std::strtod(raw.c_str(), &end);
    if (!end || end == raw.c_str() || *end != '\0' || !std::isfinite(v)) return false;
    out = v;
    return true;
}

RECT resolveDisplayBounds(const std::string& displayId) {
    auto list = displays();
    if (!displayId.empty()) {
        for (const auto& d : list) {
            if (d.id == displayId) return d.bounds;
        }
    }
    for (const auto& d : list) {
        if (d.primary) return d.bounds;
    }
    if (!list.empty()) return list.front().bounds;
    return RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
}
#if defined(TV_EXPERIMENTAL_WINDOW_CAPTURE)
std::wstring windowTitle(HWND hwnd) {
    wchar_t title[512]{};
    const int n = GetWindowTextW(hwnd, title, static_cast<int>(std::size(title)));
    return n > 0 ? std::wstring(title, static_cast<size_t>(n)) : std::wstring{};
}

bool eligibleWindow(HWND hwnd, DWORD pid, DWORD thread) {
    if (!windowCaptureTargetValid(hwnd, pid, thread) || GetShellWindow() == hwnd ||
        (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) != 0) return false;
    DWORD cloaked = 0;
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) || cloaked) return false;
    RECT rect{};
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rect, sizeof(rect)))) return false;
    return rect.right - rect.left > 1 && rect.bottom - rect.top > 1;
}

BOOL CALLBACK collectWindows(HWND hwnd, LPARAM context) {
    auto& found = *reinterpret_cast<std::vector<WindowChoice>*>(context);
    if (found.size() >= 128) return FALSE;
    DWORD pid = 0;
    DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
    if (!eligibleWindow(hwnd, pid, tid)) return TRUE;
    auto title = windowTitle(hwnd);
    if (!title.empty()) {
        WindowChoice choice{};
        if (!generateId(choice.id)) return FALSE;
        choice.hwnd = hwnd; choice.pid = pid; choice.thread = tid; choice.title = std::move(title);
        found.push_back(std::move(choice));
    }
    return TRUE;
}

std::optional<Display> selectWindow(const WindowChoice& choice, std::vector<Display> outputs) {
    if (!windowCaptureDesktopSafe() || !eligibleWindow(choice.hwnd, choice.pid, choice.thread) ||
        windowTitle(choice.hwnd) != choice.title) return std::nullopt;
    RECT rect{};
    if (FAILED(DwmGetWindowAttribute(choice.hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rect, sizeof(rect))))
        return std::nullopt;
    const auto monitor = MonitorFromWindow(choice.hwnd, MONITOR_DEFAULTTONULL);
    if (!monitor) return std::nullopt;
    auto chosen = std::find_if(outputs.begin(), outputs.end(), [&](const Display& d) {
        if (d.monitor == monitor) return true;
        DXGI_OUTPUT_DESC info{};
        return d.output && SUCCEEDED(d.output->GetDesc(&info)) && info.Monitor == monitor;
    });
    if (chosen == outputs.end() || !chosen->adapter) return std::nullopt;
    chosen->id = "window:" + choice.id;
    chosen->window = choice.hwnd;
    chosen->windowPid = choice.pid; chosen->windowThread = choice.thread;
    chosen->windowViewOnly = true;
    chosen->bounds = rect;
    chosen->hdr = false;
    return std::move(*chosen);
}
#endif
} // namespace

bool windowCaptureAvailable(const HostState& state) {
#if defined(TV_EXPERIMENTAL_WINDOW_CAPTURE)
    if (state.test || !windowCaptureDesktopSafe()) return false;
    HRESULT initialized = RoInitialize(RO_INIT_MULTITHREADED);
    if (FAILED(initialized) && initialized != RPC_E_CHANGED_MODE) return false;
    HSTRING_HEADER header{};
    HSTRING name = nullptr;
    auto className = RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureSession;
    using Statics = ABI::Windows::Graphics::Capture::IGraphicsCaptureSessionStatics;
    ComPtr<Statics> statics;
    boolean supported = false;
    const bool ready = SUCCEEDED(WindowsCreateStringReference(className, static_cast<UINT32>(wcslen(className)),
                                      &header, &name)) &&
        SUCCEEDED(RoGetActivationFactory(name, IID_PPV_ARGS(&statics))) && statics &&
        SUCCEEDED(statics->IsSupported(&supported)) && supported;
    statics.Reset();
    if (SUCCEEDED(initialized)) RoUninitialize();
    return ready;
#else
    (void)state;
    return false;
#endif
}

void registerSessionRoutes(http::Server& srv, bool isDirect, HostState& state) {
    auto& test = state.test;
    auto& local = state.local;
    auto& available = state.available;
    auto& mutex = state.mutex;
    auto& net = state.net;
    auto& rtc = state.rtc;
    auto& transfer = state.transfer;
    auto& sessions = state.sessions;
    auto& directCfg = state.directCfg;
    auto& lastSessionError = state.lastSessionError;
    auto& lastSessionErrorAtMs = state.lastSessionErrorAtMs;
    auto& idleSince = state.idleSince;
    auto ownerOf = [isDirect](const Req& r) { return isDirect ? directPeerIP(r) : peerIP(r); };
    auto control = [&, ownerOf](const Req& r, Res& res){
        std::vector<std::shared_ptr<Session>> kicked;
        bool active = false;
        auto owner = ownerOf(r);
        {
            std::lock_guard lock(mutex);
            if (r.method == "POST") {
                for (auto it = sessions.begin(); it != sessions.end(); ) {
                    if (it->second.owner == owner) {
                        kicked.push_back(std::move(it->second.session));
                        it = sessions.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            active = std::any_of(sessions.begin(),sessions.end(),[&](auto& i){return i.second.owner == owner;});
        }
        if (!kicked.empty()) {
            const std::string msg = "direction-switched";
            for (const auto& s : kicked) s->sendMessage(msg);
            Sleep(40);
        }
        auto doc = MutJsonDoc::object();
        doc.root().set("viewing", active);
        reply(res, doc);
    };
    srv.Get("/api/control-state", control);
    srv.Post("/api/control-state", control);
    srv.Get("/api/windows", [&, isDirect, ownerOf](const Req& r, Res& res) {
#if defined(TV_EXPERIMENTAL_WINDOW_CAPTURE)
        if (!windowCaptureAvailable(state)) return replyError(res, "Window capture unavailable", 404);
        const auto owner = ownerOf(r);
        if (owner.empty() || (!isDirect && local(r))) return replyError(res, "Remote authentication required", 403);
        std::vector<WindowChoice> found;
        EnumWindows(collectWindows, reinterpret_cast<LPARAM>(&found));
        if (!windowCaptureDesktopSafe()) return replyError(res, "Window capture unavailable", 404);
        auto now = std::chrono::steady_clock::now();
        auto doc = MutJsonDoc::object();
        auto rows = doc.root().addArr("windows");
        {
            std::lock_guard lock(mutex);
            if (isDirect && (!directCfg.enabled || !isDirectCookieValid(r, directCfg.token)))
                return replyError(res, "Authentication required.", 401);
            std::erase_if(state.windowChoices, [&](const WindowChoice& c) {
                return now > c.deadline || (c.owner == owner && c.direct == isDirect);
            });
            if (state.windowChoices.size() + found.size() > 1024) return replyError(res, "Too many pending selections", 429);
            for (auto& choice : found) {
                rows.pushObj().set("id", choice.id).set("title", i18n::toUtf8(choice.title));
                choice.owner = owner; choice.direct = isDirect;
                choice.deadline = now + std::chrono::seconds(60);
                state.windowChoices.push_back(std::move(choice));
            }
        }
        res.set_header("Cache-Control", "no-store");
        reply(res, doc);
#else
        replyError(res, "Window capture unavailable", 404);
#endif
    });
    auto offerRoute = [&, isDirect, ownerOf](const Req& r, Res& res){
        const bool windowMode = r.path == "/api/window-offer";
        if (windowMode && !windowCaptureAvailable(state)) return replyError(res, "Window capture unavailable", 404);
        if (!test) state.updaterMgr.checkIfStale(resolvedLanguage(), skippedUpdateVersion());
        if (!isDirect && !test && local(r)) return replyError(res, "Open TailRemote from another tailnet device", 403);
        if (!test && !windowMode) wakeDisplay();
        auto offerDoc = parseBody(r.body);
        if (!offerDoc) return replyError(res, "Invalid JSON body", 400);
        auto offer = offerDoc.root();
        if (!offer.isObject()) return replyError(res, "Expected an offer object", 400);
        std::string parseErr;
        int fps = 60, cap = 50000000;
        if (!parseFrameRate(offer["fps"], fps, &parseErr) || !parseBitrateLimit(offer, cap, &parseErr))
            return replyError(res, parseErr, 400);

        std::string dns, key, idErr;
        std::vector<std::string> hostIPs;
        if (!generateId(key, &idErr)) return replyError(res, idErr, 400);
        auto owner = ownerOf(r);
        if (windowMode) {
            if (!offer["windowId"].isString() || offer.str("windowId").empty() || offer["displayID"] || offer["displayId"])
                return replyError(res, "Select a window", 400);
            if (offer.boolean("audio", false)) return replyError(res, "Window offers must be video-only", 400);
        } else if (offer["windowId"] || !offer["displayID"].isString()) {
            return replyError(res, "Missing displayID or invalid window selection", 400);
        }
        const auto displayID = offer.str("displayID");
        const bool showCursor = !windowMode && offer.boolean("showCursor", false);
        std::string clientId;
        if (offer["clientId"].isString()) {
            clientId = offer.str("clientId");
            const auto first = clientId.find_first_not_of(" \t\r\n");
            if (first == std::string::npos) {
                clientId.clear();
            } else {
                const auto last = clientId.find_last_not_of(" \t\r\n");
                clientId = clientId.substr(first, last - first + 1);
                if (clientId.size() > 64) clientId.resize(64);
            }
        }
        auto survivingSessions = [&]() -> size_t {
            if (clientId.empty()) return sessions.size();
            size_t count = 0;
            for (const auto& [sid, active] : sessions) {
                if (active.clientId == clientId) ++count;
            }
            return count;
        };
        Display targetDisplay{};
        {
            std::lock_guard lock(mutex);
            if (survivingSessions() >= 8) return replyError(res, "Host session limit reached", 429);
            if (isDirect) {
                if (!directCfg.enabled || !isDirectCookieValid(r, directCfg.token)) {
                    return replyError(res, "Authentication required.", 401);
                }
                auto directIp = resolveDirectHostIP(r.get_header_value("Host"), owner);
                if (directIp.empty()) return replyError(res, "No active IPv4 interface available for Direct Network.", 500);
                hostIPs = {std::move(directIp)};
            } else {
                hostIPs = net.candidateIps();
                if (hostIPs.empty()) return replyError(res, "No Tailscale IP address", 400);
                if (!test) {
                    for (const auto& peer : net.peers) for (const auto& address : peer.ips)
                        if (address == owner) dns = peer.dns;
                }
            }
            auto outputs=available();
            if (windowMode) {
#if defined(TV_EXPERIMENTAL_WINDOW_CAPTURE)
                auto choice = std::find_if(state.windowChoices.begin(), state.windowChoices.end(), [&](const WindowChoice& c) {
                    return c.owner == owner && c.direct == isDirect && c.id == offer.str("windowId") &&
                           c.deadline >= std::chrono::steady_clock::now();
                });
                if (choice == state.windowChoices.end()) return replyError(res, "Window selection expired; refresh list", 404);
                auto selected = selectWindow(*choice, std::move(outputs));
                state.windowChoices.erase(choice);
                if (!selected) return replyError(res, "Window no longer available", 404);
                targetDisplay = std::move(*selected);
#else
                return replyError(res, "Window capture unavailable", 404);
#endif
            } else {
                auto d=std::find_if(outputs.begin(),outputs.end(),[&](const auto& display){return display.id==displayID;});
                if(d==outputs.end()) return replyError(res, "Display unavailable", 404);
                targetDisplay = *d;
            }
        }
        // Construct Session outside `mutex`.
        std::shared_ptr<Session> session = std::make_shared<Session>(rtc, targetDisplay, fps, cap, showCursor);
        if (!session->valid()) {
            return replyError(res, "TailRTC initialization failed", 400);
        }
        int rejectStatus = 0;
        const char* rejectMsg = nullptr;
        {
            std::lock_guard lock(mutex);
            if (survivingSessions() >= 8) {
                rejectStatus = 429;
                rejectMsg = "Host session limit reached";
            } else if (isDirect && (!directCfg.enabled || !isDirectCookieValid(r, directCfg.token))) {
                rejectStatus = 401;
                rejectMsg = "Authentication required.";
            } else {
                sessions.emplace(key, Active{owner, clientId, hostIPs, isDirect, session});
                idleSince.reset();
            }
        }
        if (rejectStatus != 0) {
            session.reset();
            return replyError(res, rejectMsg, rejectStatus);
        }
        auto failOffer = [&](const std::string& msg) {
            {
                std::lock_guard lock(mutex);
                sessions.erase(key);
                lastSessionError = msg;
                state.lastSessionErrorCode.clear();
                lastSessionErrorAtMs = GetTickCount64();
            }
            return replyError(res, msg, 400);
        };
        if (!windowMode && !isDirect && !test && reverseActive(dns, offer.boolean("switchDirection",false))) {
            std::lock_guard lock(mutex);
            sessions.erase(key);
            auto doc = MutJsonDoc::object();
            doc.root().set("code", "reverse-control").set("error", "The other desktop is controlling this one.");
            return reply(res, doc, 409);
        }
        {
            std::lock_guard lock(mutex);
            if (!sessions.contains(key)) return replyError(res, "Session closed", 404);
        }
        if (!offer["sdp"].isString()) return failOffer("Missing sdp");
        std::string codec = offer.str("codec");
        std::string preferred = offer.str("preferredCodec");
        int hevcLevel = 0;
        if (offer["hevcLevel"].isInt()) {
            const int lvl = static_cast<int>(offer["hevcLevel"].i64());
            if (isValidHevcLevel(lvl)) hevcLevel = lvl;
        }
        int maxWidth = 0;
        int maxHeight = 0;
        if (offer["maxWidth"].isInt() && offer["maxHeight"].isInt()) {
            const int64_t mw = offer["maxWidth"].i64();
            const int64_t mh = offer["maxHeight"].i64();
            if (mw >= 320 && mh >= 320 && mw <= 16384 && mh <= 16384) {
                maxWidth = static_cast<int>(mw);
                maxHeight = static_cast<int>(mh);
            }
        }
        const bool hdr = !windowMode && offer.boolean("hdr", false);
        std::string sdp, ansErr;
        if (!session->answer(offer.str("sdp"), hostIPs, !windowMode && offer.boolean("audio",false), sdp, ansErr,
                             codec, preferred, isDirect, hevcLevel, maxWidth, maxHeight, hdr)) {
            return failOffer(ansErr.empty() ? "Session offer failed" : ansErr);
        }
        std::vector<std::shared_ptr<Session>> displaced;
        {
            std::lock_guard lock(mutex);
            if (isDirect && (!directCfg.enabled || !isDirectCookieValid(r, directCfg.token))) {
                sessions.erase(key);
                return replyError(res, "Authentication required.", 401);
            }
            if (sessions.find(key) == sessions.end()) {
                return replyError(res, isDirect ? "Authentication required." : "Session closed", isDirect ? 401 : 404);
            }
            if (!clientId.empty()) {
                for (auto it = sessions.begin(); it != sessions.end(); ) {
                    if (it->first != key && it->second.clientId != clientId) {
                        displaced.push_back(std::move(it->second.session));
                        it = sessions.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
        }
        if (!displaced.empty()) {
            const std::string msg = "session-replaced";
            for (const auto& s : displaced) s->sendMessage(msg);
            displaced.clear();
        }
        auto doc = MutJsonDoc::object();
        doc.root().set("sessionID", key)
                  .set("sdp", sdp);
        if (windowMode) doc.root().set("viewOnly", true);
        reply(res, doc);
    };
    srv.Post("/api/offer", offerRoute);
    srv.Post("/api/window-offer", offerRoute);
    auto sessionRoute = [&, ownerOf](const Req& r, Res& res) {
        std::shared_ptr<Session> session;
        std::vector<std::string> hostIPs;
        std::string networkPath;
        bool sessDirect = false;
        {
            std::lock_guard lock(mutex);
            auto i = sessions.find(r.segment);
            if (i == sessions.end() || i->second.owner != ownerOf(r)) return replyError(res, "Session closed", 404);
            session = i->second.session;
            sessDirect = i->second.direct;
            if (!i->second.hostIPs.empty()) {
                hostIPs = i->second.hostIPs;
            } else if (!sessDirect) {
                hostIPs = net.candidateIps();
            }
            if (!sessDirect) {
                networkPath = lookupPeerNetworkInfo(net.peers, i->second.owner).networkPath;
            }
            if (r.method == "DELETE") {
                recordSessionDiagLocked(state, session->diagnostics());
                sessions.erase(i);
            }
        }
        if (r.method == "DELETE") return replyEmpty(res);
        if (session->isWindowViewOnly() && r.method == "POST")
            return replyError(res, "Window mode is view-only", 403);
        if (r.method == "POST" && r.path.ends_with("/stream")) {
            const auto bodyDoc = parseBody(r.body);
            if (!bodyDoc) return replyError(res, "Invalid JSON body", 400);
            StreamOptions opts;
            std::string parseErr;
            if (!parseStreamOptions(bodyDoc.root(), opts, &parseErr)) return replyError(res, parseErr, 400);
            if (!session->updateStream(opts.fps, opts.cap, opts.showCursor, &parseErr, opts.maxSize)) return replyError(res, parseErr, 400);
            auto doc = MutJsonDoc::object();
            if (opts.maxSize) doc.root().set("maxSizeApplied", true);
            return reply(res, doc);
        }
        if (r.method == "POST" && r.path.ends_with("/display")) {
            if (session->expired()) return replyError(res, "Session closed", 404);
            const auto bodyDoc = parseBody(r.body);
            if (!bodyDoc) return replyError(res, "Invalid JSON body", 400);
            const auto body = bodyDoc.root();
            if (!body.isObject()) return replyError(res, "Expected a display switch object", 400);
            std::string displayID;
            if (body["displayId"].isString()) displayID = body.str("displayId");
            else if (body["displayID"].isString()) displayID = body.str("displayID");
            if (displayID.empty()) return replyError(res, "Missing displayId", 400);
            StreamOptions opts;
            std::string parseErr;
            if (!parseStreamOptions(body, opts, &parseErr)) return replyError(res, parseErr, 400);
            auto outputs = available();
            auto d = std::find_if(outputs.begin(), outputs.end(), [&](const auto& disp) { return disp.id == displayID; });
            if (d == outputs.end()) return replyError(res, "Display unavailable", 404);
            const Display targetDisplay = *d;
            if (!session->switchDisplay(targetDisplay, opts.fps, opts.cap, opts.showCursor)) {
                return replyError(res, session->expired() ? "Session closed" : "Could not switch display",
                                  session->expired() ? 404 : 500);
            }
            return replyEmpty(res);
        }
        if (r.method == "POST") {
            auto bodyDoc = parseBody(r.body);
            if (!bodyDoc) return replyError(res, "Invalid JSON body", 400);
            if (!bodyDoc["sdp"].isString()) return replyError(res, "Missing sdp", 400);
            std::string sdp, ansErr;
            if (!session->answer(bodyDoc.root().str("sdp"), hostIPs, true, sdp, ansErr, "", "", sessDirect)) {
                return replyError(res, ansErr, 400);
            }
            auto outDoc = MutJsonDoc::object();
            outDoc.root().set("sdp", sdp);
            return reply(res, outDoc);
        }
        auto& s = *session->stats;
        std::lock_guard lock(s.mutex);
        auto doc = MutJsonDoc::object();
        doc.root().set("encoderImplementation", s.backend)
                  .set("powerEfficientEncoder", !s.backend.empty() && s.backend != "h264_mf_software")
                  .set("framesEncoded", s.frames)
                  .set("frameWidth", s.width)
                  .set("frameHeight", s.height)
                  .set("targetBitrate", s.targetBitrate)
                  .set("maxBitrate", s.maxBitrate)
                  .set("captureFps", s.captureFps.load())
                  .set("hdr", s.hdr)
                  .set("totalEncodeTime", s.seconds)
                  .set("error", s.error);
        if (!s.errorCode.empty()) doc.root().set("errorCode", s.errorCode);
        if (!networkPath.empty()) doc.root().set("networkPath", networkPath);
        reply(res, doc);
    };
    auto windowPeer = [&, ownerOf, isDirect](const Req& r) {
        const auto owner = ownerOf(r);
        std::lock_guard lock(mutex);
        return std::any_of(sessions.begin(), sessions.end(), [&](const auto& entry) {
            return entry.second.direct == isDirect && entry.second.owner == owner &&
                entry.second.session->isWindowViewOnly();
        });
    };
    auto handleDropTarget = [&transfer](double normX, double normY, const std::string& displayId, Res& res) {
        if (!std::isfinite(normX) || !std::isfinite(normY)) {
            return replyError(res, "Supply finite x and y coordinates.", 400);
        }
        const RECT bounds = resolveDisplayBounds(displayId);
        auto probed = probeDropTarget(normX, normY, bounds);
        if (probed.kind == "folder" && !probed.path.empty()) {
            transfer.registerProbedFolder(probed.path);
        }
        auto doc = MutJsonDoc::object();
        doc.root().set("kind", probed.kind)
                  .set("label", probed.label)
                  .set("pasteShortcut", "Ctrl+V");
        if (!probed.path.empty()) doc.root().set("path", probed.path);
        reply(res, doc);
    };
    srv.Get("/api/drop-target", [handleDropTarget, windowPeer](const Req& r, Res& res){
        if (windowPeer(r)) return replyError(res, "Window mode is view-only", 403);
        double normX = 0.0, normY = 0.0;
        if (!parseFiniteDouble(r.get_param_value("x"), normX) ||
            !parseFiniteDouble(r.get_param_value("y"), normY)) {
            return replyError(res, "Supply finite x and y coordinates.", 400);
        }
        handleDropTarget(normX, normY, r.get_param_value("display"), res);
    });
    srv.Post("/api/drop-target", [handleDropTarget, windowPeer](const Req& r, Res& res){
        if (windowPeer(r)) return replyError(res, "Window mode is view-only", 403);
        auto bodyDoc = parseBody(r.body);
        if (!bodyDoc || !bodyDoc.root().isObject()) return replyError(res, "Invalid JSON body", 400);
        auto body = bodyDoc.root();
        if (!body["x"].isNum() || !body["y"].isNum()) {
            return replyError(res, "Supply finite x and y coordinates.", 400);
        }
        const std::string displayId = body["display"].isString() ? body.str("display") : "";
        handleDropTarget(body.num("x"), body.num("y"), displayId, res);
    });
    srv.Get("/api/clipboard", [&, windowPeer](const Req& r, Res& res){
        if (windowPeer(r)) return replyError(res, "Window mode is view-only", 403);
        auto doc = MutJsonDoc::object();
        doc.root().set("text", transfer.clipboardText());
        reply(res, doc);
    });
    srv.Post("/api/clipboard", [&, windowPeer](const Req& r, Res& res){
        if (windowPeer(r)) return replyError(res, "Window mode is view-only", 403);
        auto bodyDoc = parseBody(r.body);
        if (!bodyDoc) return replyError(res, "Invalid JSON body", 400);
        auto body = bodyDoc.root();
        if (!body.isObject())
            return replyError(res, "Expected clipboard payload", 400);
        std::string cbErr;
        bool ok = false;
        if (body["html"].isString()) {
            ok = transfer.setClipboardHtml(body.str("html"), body["text"].isString() ? body.str("text") : "", &cbErr);
            if (!ok) return replyError(res, cbErr.empty() ? "Clipboard write failed." : cbErr, 400);
            replyEmpty(res);
            return;
        }
        if (body["text"].isString()) {
            ok = transfer.setClipboardText(body.str("text"), &cbErr);
            if (!ok) return replyError(res, cbErr.empty() ? "Clipboard write failed." : cbErr, 400);
            replyEmpty(res);
            return;
        }
        if (body["files"].isArray()) {
            std::vector<std::string> files;
            body["files"].forEachArray([&](JsonVal item) {
                if (item.isString()) files.push_back(item.str());
            });
            ok = transfer.setClipboardFiles(files, &cbErr);
            if (!ok) return replyError(res, cbErr.empty() ? "Clipboard write failed." : cbErr, 400);
            if (body.boolean("paste", false) && body["x"].isNum() && body["y"].isNum()) {
                const double normX = body.num("x");
                const double normY = body.num("y");
                const std::string displayId = body["display"].isString() ? body.str("display") : "";
                bool pasted = false;
                if (std::isfinite(normX) && std::isfinite(normY)) {
                    pasted = pasteAtDropPoint(normX, normY, resolveDisplayBounds(displayId));
                }
                auto doc = MutJsonDoc::object();
                doc.root().set("pasted", pasted);
                reply(res, doc);
                return;
            }
            replyEmpty(res);
            return;
        }
        return replyError(res, "Expected clipboard text, html, or files", 400);
    });
    srv.Post("/api/files/upload", [&, windowPeer](const Req& r, Res& res, const http::ContentReader& reader){
        if (windowPeer(r)) return replyError(res, "Window mode is view-only", 403);
        std::string filename = r.get_header_value("X-Filename");
        if (filename.empty()) filename = "file";
        std::string relativePath = r.get_header_value("X-Relative-Path");
        std::string transferId = r.get_header_value("X-Transfer-Id");
        std::string entryType = r.get_header_value("X-Entry-Type");
        for (auto& c : entryType) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        std::string destination = r.get_header_value("X-Destination");
        for (auto& c : destination) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (destination != "desktop" && destination != "clipboard" && destination != "folder") destination = "downloads";
        std::string destinationPath = r.get_header_value("X-Destination-Path");
        Transfer::UploadFile upload;
        std::string uploadErr;
        int uploadStatus = 500;
        if (entryType == "directory") {
            reader([](const char*, size_t) { return true; });
            if (!transfer.createUploadDirectory(filename, destination, upload, &uploadErr, relativePath, transferId, &uploadStatus, destinationPath)) {
                replyError(res, uploadErr.empty() ? "Could not create destination directory" : uploadErr, uploadStatus);
                return;
            }
            const std::string utf8Name = i18n::toUtf8(fs::filename(upload.path));
            auto doc = MutJsonDoc::object();
            doc.root().set("name", utf8Name)
                      .set("path", upload.relativePath.empty() ? utf8Name : upload.relativePath)
                      .set("destination", destination)
                      .set("size", uint64_t{0});
            reply(res, doc);
            return;
        }
        if (!transfer.createUploadFile(filename, destination, upload, &uploadErr, relativePath, transferId, &uploadStatus, destinationPath)) {
            replyError(res, uploadErr.empty() ? "Could not create destination file" : uploadErr, uploadStatus);
            return;
        }
        struct FolderLeaseGuard {
            const Transfer* t;
            std::wstring key;
            ~FolderLeaseGuard() { if (t && !key.empty()) t->releaseProbedFolderLease(key); }
        } folderLeaseGuard{&transfer, upload.folderLeaseKey};
        uint64_t bytes = 0;
        bool writeOk = true;
        bool ok = reader([&](const char* data, size_t len) {
            http::globalTransferPacer().pace(len, res.stopFlag);
            if (res.stopFlag && res.stopFlag->load(std::memory_order_relaxed)) {
                writeOk = false;
                return false;
            }
            size_t offset = 0;
            while (offset < len) {
                DWORD chunk = static_cast<DWORD>(std::min<size_t>(len - offset, 1u << 20));
                DWORD written = 0;
                if (!WriteFile(upload.handle, data + offset, chunk, &written, nullptr) || written == 0) {
                    writeOk = false;
                    return false;
                }
                offset += written;
                bytes += written;
            }
            return true;
        });
        if (!ok || !writeOk) {
            // Delete via the open file handle before closing.
            FILE_DISPOSITION_INFO disp{TRUE};
            SetFileInformationByHandle(upload.handle, FileDispositionInfo, &disp, sizeof(disp));
            CloseHandle(upload.handle);
            replyError(res, "File upload failed", 500);
            return;
        }
        CloseHandle(upload.handle);
        const std::string utf8Name = i18n::toUtf8(fs::filename(upload.path));
        auto doc = MutJsonDoc::object();
        doc.root().set("name", utf8Name)
                  .set("path", upload.relativePath.empty() ? utf8Name : upload.relativePath)
                  .set("destination", destination)
                  .set("size", bytes);
        reply(res, doc);
    });
    srv.Get("/api/files/download", [&, windowPeer](const Req& r, Res& res){
        if (windowPeer(r)) return replyError(res, "Window mode is view-only", 403);
        auto token = r.get_param_value("token");
        auto opened = token.empty() ? std::nullopt : transfer.openDownload(token);
        if (!opened) return replyError(res, "File is no longer available.", 404);
        if (!res.file(opened->handle, "application/octet-stream"))
            return replyError(res, "File is no longer available.", 404);
        std::string ascii, encoded;
        for (unsigned char c : opened->name) {
            ascii.push_back((c >= 32 && c < 127 && c != '"' && c != '\\') ? static_cast<char>(c) : '_');
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                c == '-' || c == '_' || c == '.' || c == '~') {
                encoded.push_back(static_cast<char>(c));
            } else {
                char hex[4];
                std::snprintf(hex, sizeof(hex), "%%%02X", c);
                encoded.append(hex);
            }
        }
        res.set_header("X-Frame-Options", "DENY");
        res.set_header("Content-Disposition", "attachment; filename=\"" + ascii + "\"; filename*=UTF-8''" + encoded);
    });
    srv.Get("/api/sessions/{session}/stats", sessionRoute);
    srv.Post("/api/sessions/{session}/audio", sessionRoute);
    srv.Post("/api/sessions/{session}/stream", sessionRoute);
    srv.Post("/api/sessions/{session}/display", sessionRoute);
    srv.Delete("/api/sessions/{session}", sessionRoute);
}
} // namespace tv::host_detail

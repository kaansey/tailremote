#pragma once
#include "DesktopSync.h"

namespace tv {
// Unknown lock/desktop state is not safe for a scoped window session.
inline bool windowCaptureDesktopSafe() {
    const auto desktop = checkThreadInputDesktop();
    if (!desktop.attachedToInput || desktop.isSecure || desktop.mismatch) return false;
    WTSINFOEXW* info = nullptr;
    DWORD bytes = 0;
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION, WTSSessionInfoEx,
                                    reinterpret_cast<LPWSTR*>(&info), &bytes) || !info) return false;
    const bool safe = bytes >= sizeof(*info) && info->Level == 1 &&
        info->Data.WTSInfoExLevel1.SessionFlags == WTS_SESSIONSTATE_UNLOCK;
    WTSFreeMemory(info);
    return safe;
}

inline bool windowCaptureTargetValid(HWND window, DWORD pid, DWORD thread) {
    DWORD currentPid = 0;
    return window && pid && thread && IsWindow(window) && IsWindowVisible(window) &&
        !IsIconic(window) && GetAncestor(window, GA_ROOT) == window &&
        GetWindowThreadProcessId(window, &currentPid) == thread && currentPid == pid;
}
} // namespace tv

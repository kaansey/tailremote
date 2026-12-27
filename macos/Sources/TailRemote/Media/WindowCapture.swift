import AppKit
import CoreGraphics
import ScreenCaptureKit

/// The ticket references a single window and process, never an application or a display.
struct WindowCaptureTarget: Equatable {
    let windowID: CGWindowID
    let processID: pid_t

    static func canCapture() -> Bool {
        guard CGPreflightScreenCaptureAccess(),
              let session = CGSessionCopyCurrentDictionary() as? [String: Any],
              session[kCGSessionOnConsoleKey as String] as? Bool == true,
              session["CGSSessionScreenIsLocked"] as? Bool != true else { return false }
        return true
    }

    func isAvailable() -> Bool {
        guard Self.canCapture(),
              let entries = CGWindowListCopyWindowInfo(.optionIncludingWindow, windowID) as? [[String: Any]] else {
            return false
        }
        return entries.contains {
            ($0[kCGWindowNumber as String] as? NSNumber)?.uint32Value == windowID &&
            ($0[kCGWindowOwnerPID as String] as? NSNumber)?.int32Value == processID &&
            ($0[kCGWindowLayer as String] as? NSNumber)?.intValue == 0 &&
            ($0[kCGWindowIsOnscreen as String] as? Bool) == true
        }
    }

    static func from(_ window: SCWindow) -> WindowCaptureTarget? {
        guard window.isOnScreen, window.windowLayer == 0,
              window.frame.width > 0, window.frame.height > 0,
              let owner = window.owningApplication,
              owner.processID != ProcessInfo.processInfo.processIdentifier else { return nil }
        return .init(windowID: window.windowID, processID: owner.processID)
    }
}

/// Short-lived opaque tickets prevent guesses of native IDs and cross-peer reuse.
@MainActor
final class WindowCaptureCatalog {
    private struct Ticket {
        let target: WindowCaptureTarget
        let caller: String
        let expiry: Date
    }
    private var tickets: [String: Ticket] = [:]

    func list(caller: String) async throws -> [[String: Any]] {
        guard WindowCaptureTarget.canCapture() else {
            throw PlatformError("Window capture is unavailable.", status: 409)
        }
        let content = try await SCShareableContent.excludingDesktopWindows(true, onScreenWindowsOnly: true)
        guard WindowCaptureTarget.canCapture() else {
            throw PlatformError("Window capture is unavailable.", status: 409)
        }
        return issue(content.windows.compactMap { window in
            guard let target = WindowCaptureTarget.from(window), let owner = window.owningApplication else { return nil }
            return (target, window.title ?? "", owner.applicationName)
        }, caller: caller)
    }

    func issue(_ entries: [(WindowCaptureTarget, String, String)], caller: String, now: Date = Date()) -> [[String: Any]] {
        tickets = tickets.filter { $0.value.expiry > now && $0.value.caller != caller }
        if tickets.count > 1024 { tickets.removeAll() }
        return entries.prefix(256).map { target, title, app in
            let id = UUID().uuidString
            tickets[id] = Ticket(target: target, caller: caller, expiry: now.addingTimeInterval(120))
            return ["id": id, "title": title, "app": app]
        }
    }

    func consume(id: String, caller: String, now: Date = Date()) throws -> WindowCaptureTarget {
        guard let ticket = tickets[id], ticket.caller == caller, ticket.expiry > now else {
            throw PlatformError("Window selection expired. Refresh the window list.", status: 404)
        }
        tickets.removeValue(forKey: id)
        return ticket.target
    }
}

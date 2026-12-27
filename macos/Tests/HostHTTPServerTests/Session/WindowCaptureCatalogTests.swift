import Foundation
import XCTest
@testable import TailRemote

final class WindowCaptureCatalogTests: XCTestCase {
    @MainActor
    func testOpaqueTicketsArePeerBoundAndSingleUse() throws {
        let catalog = WindowCaptureCatalog()
        let target = WindowCaptureTarget(windowID: 42, processID: 900)
        let now = Date()
        let entries = catalog.issue([(target, "Synthetic Editor", "TestApp")], caller: "tailnet:peer1", now: now)
        let id = try XCTUnwrap(entries.first?["id"] as? String)
        XCTAssertNotEqual(id, "42")
        XCTAssertEqual(entries.first?["title"] as? String, "Synthetic Editor")
        XCTAssertEqual(entries.first?["app"] as? String, "TestApp")
        XCTAssertThrowsError(try catalog.consume(id: id, caller: "tailnet:peer2", now: now))
        XCTAssertThrowsError(try catalog.consume(id: id, caller: "direct:peer1", now: now))
        XCTAssertEqual(try catalog.consume(id: id, caller: "tailnet:peer1", now: now), target)
        XCTAssertThrowsError(try catalog.consume(id: id, caller: "tailnet:peer1", now: now))
    }

    @MainActor
    func testTicketsExpireAndRefreshInvalidatesOldSelection() throws {
        let catalog = WindowCaptureCatalog()
        let target = WindowCaptureTarget(windowID: 42, processID: 900)
        let now = Date()
        let entries = catalog.issue([(target, "", "TestApp")], caller: "peer", now: now)
        let old = try XCTUnwrap(entries.first?["id"] as? String)
        let refreshed = catalog.issue([(target, "", "TestApp")], caller: "peer", now: now)
        let fresh = try XCTUnwrap(refreshed.first?["id"] as? String)
        XCTAssertThrowsError(try catalog.consume(id: old, caller: "peer", now: now))
        XCTAssertThrowsError(try catalog.consume(id: fresh, caller: "peer", now: now.addingTimeInterval(121)))
    }

    @MainActor
    func testDedicatedEndpointDoesNotAllowDesktopFallback() async throws {
        let host = HostController()
        let token = "synthetic-token"
        host.directConfig = DirectNetworkConfig(enabled: true, port: 7444, token: token)
        func request(_ path: String, _ body: [String: Any], _ token: String) throws -> HostRequest {
            HostRequest(method: "POST", path: path, body: try JSONSerialization.data(withJSONObject: body),
                        local: false, direct: true, directToken: token,
                        clientIP: "203.0.113.5", hostHeader: "192.168.1.10:7444")
        }
        let bad: [String: Any] = ["fps": 30, "audio": false, "sdp": "v=0"]
        let missing = await host.handle(try request("/api/window-offer", bad, token))
        XCTAssertEqual(missing.status, 400)
        var wrong = bad
        wrong["windowId"] = "not-a-ticket"
        let legacy = await host.handle(try request("/api/offer", wrong, token))
        XCTAssertEqual(legacy.status, 400)
        var ambiguous = wrong
        ambiguous["displayID"] = "primary"
        let ambiguousResponse = await host.handle(try request("/api/window-offer", ambiguous, token))
        XCTAssertEqual(ambiguousResponse.status, 400)
        let forged = await host.handle(try request("/api/window-offer", wrong, token))
        XCTAssertEqual(forged.status, 404)
        var audioOffer = wrong
        audioOffer["sdp"] = "v=0\r\nm=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
        let audioRejected = await host.handle(try request("/api/window-offer", audioOffer, token))
        XCTAssertEqual(audioRejected.status, 400)
        let unauth = await host.handle(try request("/api/window-offer", wrong, "invalid"))
        XCTAssertEqual(unauth.status, 401)
        let unauthList = await host.handle(HostRequest(
            method: "GET", path: "/api/windows", body: Data(), local: false,
            direct: true, directToken: "invalid", clientIP: "203.0.113.5", hostHeader: "192.168.1.10:7444"
        ))
        XCTAssertEqual(unauthList.status, 401)
        let missingAddress = await host.handle(HostRequest(
            method: "GET", path: "/api/windows", body: Data(), local: false,
            direct: false, directToken: nil, clientIP: nil, hostHeader: "tailnet.example"
        ))
        XCTAssertEqual(missingAddress.status, 403)
        XCTAssertEqual(host.media.sessionCount, 0)
    }
}

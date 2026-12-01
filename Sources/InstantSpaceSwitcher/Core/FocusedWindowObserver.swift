import AppKit
import ApplicationServices
import ISS

/// Watches every regular app for focused/main window changes through
/// Accessibility. Per-window switchers such as BetterCommandTab raise a
/// specific window instead of just activating its app, and may switch between
/// two windows of the same app (no app activation at all). Following the
/// window that gets focus covers both, and tells us exactly which Space to go to.
@MainActor
final class FocusedWindowObserver {
  static let shared = FocusedWindowObserver()

  /// Called with the owning pid, the CGWindowID and the element of the newly focused window.
  var onWindowFocused: (@MainActor (pid_t, UInt32, AXUIElement) -> Void)?

  private var observers: [pid_t: AXObserver] = [:]
  private var launchObserver: Any?
  private var terminateObserver: Any?

  private init() {}

  func start() {
    guard launchObserver == nil else { return }

    for app in NSWorkspace.shared.runningApplications {
      observe(app)
    }

    let center = NSWorkspace.shared.notificationCenter
    launchObserver = center.addObserver(
      forName: NSWorkspace.didLaunchApplicationNotification, object: nil, queue: .main
    ) { notification in
      let app = notification.userInfo?[NSWorkspace.applicationUserInfoKey] as? NSRunningApplication
      MainActor.assumeIsolated {
        if let app { FocusedWindowObserver.shared.observe(app) }
      }
    }
    terminateObserver = center.addObserver(
      forName: NSWorkspace.didTerminateApplicationNotification, object: nil, queue: .main
    ) { notification in
      let app = notification.userInfo?[NSWorkspace.applicationUserInfoKey] as? NSRunningApplication
      MainActor.assumeIsolated {
        if let app { FocusedWindowObserver.shared.unobserve(app.processIdentifier) }
      }
    }
  }

  func stop() {
    let center = NSWorkspace.shared.notificationCenter
    if let launchObserver { center.removeObserver(launchObserver) }
    if let terminateObserver { center.removeObserver(terminateObserver) }
    launchObserver = nil
    terminateObserver = nil
    for pid in Array(observers.keys) {
      unobserve(pid)
    }
  }

  private func observe(_ app: NSRunningApplication) {
    let pid = app.processIdentifier
    guard app.activationPolicy == .regular,
      pid != ProcessInfo.processInfo.processIdentifier,
      observers[pid] == nil
    else { return }

    var observer: AXObserver?
    guard AXObserverCreate(pid, focusCallback, &observer) == .success, let observer else { return }

    let appElement = AXUIElementCreateApplication(pid)
    for name in [kAXFocusedWindowChangedNotification, kAXMainWindowChangedNotification] {
      AXObserverAddNotification(observer, appElement, name as CFString, nil)
    }
    CFRunLoopAddSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(observer), .defaultMode)
    observers[pid] = observer
  }

  private func unobserve(_ pid: pid_t) {
    guard let observer = observers.removeValue(forKey: pid) else { return }
    CFRunLoopRemoveSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(observer), .defaultMode)
  }

  fileprivate func windowFocused(_ element: AXUIElement) {
    var pid: pid_t = 0
    guard AXUIElementGetPid(element, &pid) == .success else { return }
    let windowID = iss_window_id_for_ax_element(element)
    guard windowID != 0 else { return }
    onWindowFocused?(pid, windowID, element)
  }
}

private let focusCallback: AXObserverCallback = { _, element, _, _ in
  MainActor.assumeIsolated {
    FocusedWindowObserver.shared.windowFocused(element)
  }
}

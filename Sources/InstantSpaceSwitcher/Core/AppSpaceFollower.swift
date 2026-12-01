import AppKit
import ApplicationServices
import ISS

/// Instantly follows an activated app (Cmd-Tab, Dock, Spotlight, AltTab...) to the
/// Space holding its window, instead of letting macOS play the sliding animation.
///
/// macOS's own "When switching to an application, switch to a Space with open
/// windows for the application" behavior (`com.apple.dock workspaces-auto-swoosh`)
/// must be off, otherwise the Dock starts its animated switch before we can act.
@MainActor
final class AppSpaceFollower {
  static let shared = AppSpaceFollower()

  static let enabledDefaultsKey = "followAppActivation"
  private static let savedSwooshDefaultsKey = "followAppActivationSavedSwoosh"

  private static let dockDomain = "com.apple.dock" as CFString
  private static let swooshKey = "workspaces-auto-swoosh" as CFString

  /// After a switch, activations caused by the switch itself are ignored for this long.
  private let settleInterval: TimeInterval = 0.7
  /// Activations this soon after a Space change come from that change, not from the user.
  private let spaceChangeGrace: TimeInterval = 0.35

  private var followTarget: pid_t?
  private var followUntil = Date.distantPast
  private var lastSpaceChange = Date.distantPast

  /// A window focused in an app that wasn't frontmost yet (the switcher may
  /// raise the window just before activating its app).
  private var pendingWindow: (pid: pid_t, windowID: UInt32, time: Date)?
  private let pendingWindowLifetime: TimeInterval = 0.5

  private init() {}

  var isEnabled: Bool {
    UserDefaults.standard.bool(forKey: Self.enabledDefaultsKey)
  }

  // MARK: - macOS auto-switch preference

  /// Whether macOS will itself switch Spaces when an app is activated.
  static var systemAutoSwitchEnabled: Bool {
    CFPreferencesAppSynchronize(dockDomain)
    guard let value = CFPreferencesCopyAppValue(swooshKey, dockDomain) else { return true }
    return (value as? Bool) ?? true
  }

  /// Turns the feature on or off, and with it macOS's own animated auto-switch.
  /// The Dock is restarted only when the system preference actually changes.
  func setEnabled(_ enabled: Bool) {
    let defaults = UserDefaults.standard
    defaults.set(enabled, forKey: Self.enabledDefaultsKey)
    updateWindowObserver()

    if enabled {
      let current = Self.systemAutoSwitchEnabled
      defaults.set(current, forKey: Self.savedSwooshDefaultsKey)
      if current {
        Self.writeSystemAutoSwitch(false)
      }
    } else {
      let restore = defaults.object(forKey: Self.savedSwooshDefaultsKey) as? Bool ?? true
      defaults.removeObject(forKey: Self.savedSwooshDefaultsKey)
      if restore != Self.systemAutoSwitchEnabled {
        Self.writeSystemAutoSwitch(restore)
      }
    }
  }

  /// Re-applies the system preference on launch in case something reset it.
  func applyOnLaunch() {
    FocusedWindowObserver.shared.onWindowFocused = { pid, windowID in
      AppSpaceFollower.shared.handleWindowFocused(pid: pid, windowID: windowID)
    }
    updateWindowObserver()
    guard isEnabled, Self.systemAutoSwitchEnabled else { return }
    Self.writeSystemAutoSwitch(false)
  }

  private func updateWindowObserver() {
    if isEnabled {
      FocusedWindowObserver.shared.start()
    } else {
      FocusedWindowObserver.shared.stop()
    }
  }

  private static func writeSystemAutoSwitch(_ enabled: Bool) {
    CFPreferencesSetValue(
      swooshKey, enabled ? kCFBooleanTrue : kCFBooleanFalse, dockDomain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost)
    CFPreferencesSynchronize(dockDomain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost)

    // The Dock reads this preference at startup only.
    let task = Process()
    task.executableURL = URL(fileURLWithPath: "/usr/bin/killall")
    task.arguments = ["Dock"]
    try? task.run()
  }

  // MARK: - Events

  func noteSpaceChanged() {
    NSLog("ISS follow: space changed")
    lastSpaceChange = Date()
  }

  /// Called from the event tap the moment Cmd is released in the Cmd-Tab
  /// switcher, before the Dock activates the picked app. Reading the selection
  /// from the Dock and switching right away removes the wait for the
  /// activation notification.
  func handleSwitcherCommit() {
    NSLog("ISS follow: Cmd released in switcher (enabled=%d)", isEnabled ? 1 : 0)
    guard isEnabled else { return }
    let started = DispatchTime.now()
    guard let app = DockAppSwitcher.selectedApplication() else {
      NSLog("ISS follow: Cmd-Tab selection not readable, waiting for activation")
      return
    }
    let pid = app.processIdentifier
    follow(app, via: "Cmd-Tab", started: started) {
      iss_switch_to_app_space(pid)
    }
  }

  func handleActivation(of app: NSRunningApplication) {
    NSLog("ISS follow: activated %@ (enabled=%d)", app.localizedName ?? "?", isEnabled ? 1 : 0)
    guard isEnabled else { return }
    let pid = app.processIdentifier
    if let pending = pendingWindow, pending.pid == pid,
      Date().timeIntervalSince(pending.time) < pendingWindowLifetime
    {
      pendingWindow = nil
      follow(app, via: "activation+window", started: DispatchTime.now()) {
        iss_switch_to_window_space(pending.windowID)
      }
      return
    }
    follow(app, via: "activation", started: DispatchTime.now()) {
      iss_switch_to_app_space(pid)
    }
  }

  /// A window gained focus or became main (per-window switchers such as
  /// BetterCommandTab, or switching between windows of the same app).
  func handleWindowFocused(pid: pid_t, windowID: UInt32) {
    guard isEnabled else { return }
    guard let app = NSRunningApplication(processIdentifier: pid) else { return }
    NSLog("ISS follow: window %u focused in %@", windowID, app.localizedName ?? "?")

    guard NSWorkspace.shared.frontmostApplication?.processIdentifier == pid else {
      pendingWindow = (pid, windowID, Date())
      return
    }
    pendingWindow = nil
    follow(app, via: "window", started: DispatchTime.now()) {
      iss_switch_to_window_space(windowID)
    }
  }

  private func follow(
    _ app: NSRunningApplication, via source: String, started: DispatchTime,
    perform switchToSpace: () -> ISSAppSpaceResult
  ) {
    let pid = app.processIdentifier
    guard pid != ProcessInfo.processInfo.processIdentifier else { return }

    let now = Date()

    // Right after our own switch, macOS focuses whatever is on top of the new
    // Space. Ignore that and hand focus back to the app the user picked.
    if let target = followTarget, now < followUntil {
      NSLog("ISS follow: settling after switch, skip %@", app.localizedName ?? "?")
      if pid != target {
        refocus(target)
      }
      return
    }
    followTarget = nil

    // Activations caused by a Space change (hotkey, swipe, Mission Control) are
    // not requests to move, and the window list may still be stale.
    if iss_is_switch_in_flight() || now.timeIntervalSince(lastSpaceChange) < spaceChangeGrace {
      NSLog("ISS follow: skip %@, Space just changed", app.localizedName ?? "?")
      return
    }
    if iss_is_mission_control_active() || iss_is_expose_active() {
      return
    }

    let result = switchToSpace()
    let elapsedMs = Double(DispatchTime.now().uptimeNanoseconds - started.uptimeNanoseconds) / 1_000_000
    NSLog("ISS follow (%@): %@ -> result %d in %.1f ms",
          source, app.localizedName ?? "?", Int(result.rawValue), elapsedMs)

    if result == ISSAppSpaceSwitched {
      followTarget = pid
      followUntil = now.addingTimeInterval(settleInterval)
      // The Dock applies our gestures asynchronously; make sure the picked
      // app ends up focused once the new Space is shown.
      DispatchQueue.main.asyncAfter(deadline: .now() + 0.12) { [weak self] in
        self?.refocusIfNeeded(pid)
      }
      DispatchQueue.main.asyncAfter(deadline: .now() + 0.35) { [weak self] in
        self?.refocusIfNeeded(pid)
      }
    }
  }

  private func refocusIfNeeded(_ pid: pid_t) {
    guard NSWorkspace.shared.frontmostApplication?.processIdentifier != pid else { return }
    refocus(pid)
  }

  private func refocus(_ pid: pid_t) {
    let appElement = AXUIElementCreateApplication(pid)
    AXUIElementSetAttributeValue(appElement, kAXFrontmostAttribute as CFString, kCFBooleanTrue)

    var window: CFTypeRef?
    if AXUIElementCopyAttributeValue(appElement, kAXFocusedWindowAttribute as CFString, &window)
      == .success, let window, CFGetTypeID(window) == AXUIElementGetTypeID()
    {
      AXUIElementPerformAction(window as! AXUIElement, kAXRaiseAction as CFString)
    }
  }
}

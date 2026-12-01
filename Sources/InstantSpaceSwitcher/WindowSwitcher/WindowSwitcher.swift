import AppKit
import ApplicationServices
import ISS

/// One window shown in the switcher.
struct SwitcherWindow {
  let windowID: UInt32
  let pid: pid_t
  let title: String
  let appName: String
  let icon: NSImage?
}

/// Built-in Windows-style window switcher. Hold the modifier and press Tab to
/// cycle through windows of every Space (most recently used first); releasing
/// the modifier switches instantly to the window's Space and focuses it.
@MainActor
final class WindowSwitcher {
  static let shared = WindowSwitcher()

  static let enabledDefaultsKey = "windowSwitcherEnabled"
  static let modifierDefaultsKey = "windowSwitcherModifier"

  /// A quick Modifier+Tab tap switches without flashing the panel.
  private let showDelay: TimeInterval = 0.12
  private let maxRecent = 200

  private var recentWindowIDs: [UInt32] = []
  private var titleCache: [UInt32: String] = [:]

  private var items: [SwitcherWindow] = []
  private var selectedIndex = 0
  private var isOpen = false
  private var showWorkItem: DispatchWorkItem?
  /// Presses and a commit that arrive before the window list is built.
  private var pendingDelta = 0
  private var commitRequested = false
  private lazy var panel = WindowSwitcherPanel()

  private init() {}

  // MARK: - Settings

  var isEnabled: Bool { UserDefaults.standard.bool(forKey: Self.enabledDefaultsKey) }

  var modifier: ISSSwitcherModifier {
    UserDefaults.standard.integer(forKey: Self.modifierDefaultsKey) == 1
      ? ISSSwitcherModifierOption : ISSSwitcherModifierCommand
  }

  /// Pushes the current settings to the event tap.
  func applySettings() {
    iss_set_window_switcher(isEnabled, modifier) { event in
      MainActor.assumeIsolated {
        WindowSwitcher.shared.handle(event)
      }
    }
    if !isEnabled { close() }
  }

  // MARK: - Recency

  /// Called whenever any window gains focus.
  func noteWindowFocused(_ windowID: UInt32, element: AXUIElement?) {
    recentWindowIDs.removeAll { $0 == windowID }
    recentWindowIDs.insert(windowID, at: 0)
    if recentWindowIDs.count > maxRecent {
      recentWindowIDs.removeLast(recentWindowIDs.count - maxRecent)
    }
    if let element, let title = Self.axTitle(element), !title.isEmpty {
      titleCache[windowID] = title
    }
  }

  // MARK: - Key events

  private func handle(_ event: ISSSwitcherEvent) {
    switch event {
    case ISSSwitcherEventNext:
      step(by: 1)
    case ISSSwitcherEventPrevious:
      step(by: -1)
    case ISSSwitcherEventCommit:
      commit()
    default:
      close()
    }
  }

  private func step(by delta: Int) {
    if !isOpen {
      // Build the list off the event tap callback so the tap stays fast.
      isOpen = true
      items = []
      pendingDelta = delta
      commitRequested = false
      DispatchQueue.main.async { WindowSwitcher.shared.finishOpening() }
      return
    }
    guard !items.isEmpty else {
      pendingDelta += delta
      return
    }
    selectedIndex = (selectedIndex + delta + items.count) % items.count
    showWorkItem?.cancel()
    showWorkItem = nil
    panel.show(items: items, selected: selectedIndex)
  }

  private func finishOpening() {
    guard isOpen, items.isEmpty else { return }
    items = collectWindows()
    guard !items.isEmpty else {
      close()
      return
    }

    // The first entry is the current window: the first press picks the next one.
    let first = pendingDelta > 0 ? min(1, items.count - 1) : items.count - 1
    let extra = pendingDelta > 0 ? pendingDelta - 1 : pendingDelta + 1
    selectedIndex = ((first + extra) % items.count + items.count) % items.count
    pendingDelta = 0

    if commitRequested {
      commit()
      return
    }

    let work = DispatchWorkItem {
      let switcher = WindowSwitcher.shared
      guard switcher.isOpen else { return }
      switcher.panel.show(items: switcher.items, selected: switcher.selectedIndex)
      switcher.fillMissingTitles()
    }
    showWorkItem = work
    DispatchQueue.main.asyncAfter(deadline: .now() + showDelay, execute: work)
  }

  private func commit() {
    guard isOpen else { return }
    guard items.indices.contains(selectedIndex) else {
      // Released before the list was ready: commit once it is.
      commitRequested = true
      return
    }
    let target = items[selectedIndex]
    close()
    focus(target)
  }

  /// Reads titles over Accessibility for windows that still show only the app
  /// name, once the panel is visible. Each app gets a short time budget.
  private func fillMissingTitles() {
    let missing = Set(items.filter { $0.title == $0.appName }.map(\.pid))
    guard !missing.isEmpty else { return }
    var axTitles: [UInt32: String] = [:]
    for pid in missing {
      axTitles.merge(Self.axWindowTitles(pid: pid)) { current, _ in current }
    }
    guard isOpen else { return }
    items = items.map { item in
      guard item.title == item.appName, let title = axTitles[item.windowID] else { return item }
      titleCache[item.windowID] = title
      return SwitcherWindow(
        windowID: item.windowID, pid: item.pid, title: title, appName: item.appName, icon: item.icon)
    }
    panel.show(items: items, selected: selectedIndex)
  }

  private func close() {
    showWorkItem?.cancel()
    showWorkItem = nil
    isOpen = false
    items = []
    pendingDelta = 0
    commitRequested = false
    panel.hide()
  }

  // MARK: - Window list

  private func collectWindows() -> [SwitcherWindow] {
    guard
      let list = CGWindowListCopyWindowInfo(
        [.optionAll, .excludeDesktopElements], kCGNullWindowID) as? [[String: Any]]
    else { return [] }

    let ownPid = ProcessInfo.processInfo.processIdentifier
    var appsByPid: [pid_t: NSRunningApplication] = [:]
    for app in NSWorkspace.shared.runningApplications where app.activationPolicy == .regular {
      appsByPid[app.processIdentifier] = app
    }

    var zOrder: [UInt32: Int] = [:]
    var windows: [SwitcherWindow] = []

    for info in list {
      guard
        let layer = info[kCGWindowLayer as String] as? Int, layer == 0,
        let pidValue = info[kCGWindowOwnerPID as String] as? Int,
        let windowNumber = info[kCGWindowNumber as String] as? Int
      else { continue }
      let pid = pid_t(pidValue)
      let windowID = UInt32(windowNumber)
      guard pid != ownPid, let app = appsByPid[pid] else { continue }
      if let alpha = info[kCGWindowAlpha as String] as? Double, alpha <= 0 { continue }
      if let boundsDict = info[kCGWindowBounds as String] as? NSDictionary,
        let bounds = CGRect(dictionaryRepresentation: boundsDict),
        bounds.width < 60 || bounds.height < 60
      {
        continue
      }
      // Skip minimized windows and odd helper windows that live on no Space.
      guard iss_window_space_count(windowID) > 0 else { continue }

      zOrder[windowID] = windows.count

      let cgTitle = info[kCGWindowName as String] as? String
      windows.append(
        SwitcherWindow(
          windowID: windowID,
          pid: pid,
          title: cgTitle ?? "",
          appName: app.localizedName ?? "",
          icon: app.icon))
    }

    let recentRank = Dictionary(
      recentWindowIDs.enumerated().map { ($1, $0) }, uniquingKeysWith: { first, _ in first })

    return windows
      .map { window -> SwitcherWindow in
        let title = [window.title, titleCache[window.windowID] ?? ""]
          .first { !$0.isEmpty } ?? window.appName
        return SwitcherWindow(
          windowID: window.windowID, pid: window.pid, title: title,
          appName: window.appName, icon: window.icon)
      }
      .sorted { lhs, rhs in
        let lRank = recentRank[lhs.windowID] ?? Int.max
        let rRank = recentRank[rhs.windowID] ?? Int.max
        if lRank != rRank { return lRank < rRank }
        return (zOrder[lhs.windowID] ?? 0) < (zOrder[rhs.windowID] ?? 0)
      }
  }

  // MARK: - Focusing

  private func focus(_ target: SwitcherWindow) {
    // 1. Jump to the window's Space first, instantly.
    let result = iss_switch_to_window_space(target.windowID)
    if result == ISSAppSpaceSwitched {
      AppSpaceFollower.shared.noteSwitched(to: target.pid)
    }

    // 2. Activate the app and raise the exact window. A window on another
    // Space only shows up over Accessibility once that Space is visible, so
    // retry briefly while the switch lands.
    activate(target)
    for delay in [0.05, 0.15, 0.3] {
      DispatchQueue.main.asyncAfter(deadline: .now() + delay) {
        WindowSwitcher.shared.raiseIfNeeded(target)
      }
    }
  }

  private func activate(_ target: SwitcherWindow) {
    let appElement = AXUIElementCreateApplication(target.pid)
    AXUIElementSetMessagingTimeout(appElement, 0.1)
    AXUIElementSetAttributeValue(appElement, kAXFrontmostAttribute as CFString, kCFBooleanTrue)
    raise(target, appElement: appElement)
  }

  private func raiseIfNeeded(_ target: SwitcherWindow) {
    if NSWorkspace.shared.frontmostApplication?.processIdentifier == target.pid,
      recentWindowIDs.first == target.windowID
    {
      return
    }
    activate(target)
  }

  @discardableResult
  private func raise(_ target: SwitcherWindow, appElement: AXUIElement) -> Bool {
    var value: CFTypeRef?
    guard AXUIElementCopyAttributeValue(appElement, kAXWindowsAttribute as CFString, &value) == .success,
      let windows = value as? [AXUIElement]
    else { return false }

    for window in windows where iss_window_id_for_ax_element(window) == target.windowID {
      AXUIElementSetAttributeValue(window, kAXMainAttribute as CFString, kCFBooleanTrue)
      AXUIElementPerformAction(window, kAXRaiseAction as CFString)
      return true
    }
    return false
  }

  // MARK: - Accessibility helpers

  private static func axTitle(_ element: AXUIElement) -> String? {
    var value: CFTypeRef?
    guard AXUIElementCopyAttributeValue(element, kAXTitleAttribute as CFString, &value) == .success
    else { return nil }
    return value as? String
  }

  private static func axWindowTitles(pid: pid_t) -> [UInt32: String] {
    let appElement = AXUIElementCreateApplication(pid)
    // Never let a busy app stall the switcher.
    AXUIElementSetMessagingTimeout(appElement, 0.05)
    var value: CFTypeRef?
    guard AXUIElementCopyAttributeValue(appElement, kAXWindowsAttribute as CFString, &value) == .success,
      let windows = value as? [AXUIElement]
    else { return [:] }

    var titles: [UInt32: String] = [:]
    for window in windows {
      let windowID = iss_window_id_for_ax_element(window)
      if windowID != 0, let title = axTitle(window), !title.isEmpty {
        titles[windowID] = title
      }
    }
    return titles
  }
}

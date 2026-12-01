import AppKit
import ApplicationServices

/// Reads the app currently selected in the system Cmd-Tab switcher, which the
/// Dock draws and exposes through Accessibility while it is on screen.
enum DockAppSwitcher {
  private static let switcherSubrole = "AXProcessSwitcherList"
  /// Keep the event tap responsive even if the Dock is slow to answer.
  private static let messagingTimeout: Float = 0.1

  static func selectedApplication() -> NSRunningApplication? {
    guard
      let dock = NSRunningApplication.runningApplications(withBundleIdentifier: "com.apple.dock").first
    else { return nil }

    let dockElement = AXUIElementCreateApplication(dock.processIdentifier)
    AXUIElementSetMessagingTimeout(dockElement, messagingTimeout)

    guard let list = findSwitcherList(in: dockElement, depth: 0),
      let item = selectedItem(in: list)
    else { return nil }

    return application(for: item)
  }

  // MARK: - Accessibility helpers

  private static func attribute<T>(_ element: AXUIElement, _ name: String) -> T? {
    var value: CFTypeRef?
    guard AXUIElementCopyAttributeValue(element, name as CFString, &value) == .success else {
      return nil
    }
    return value as? T
  }

  private static func children(of element: AXUIElement) -> [AXUIElement] {
    attribute(element, kAXChildrenAttribute) ?? []
  }

  /// The switcher is a list with subrole AXProcessSwitcherList near the top of
  /// the Dock's tree. Search a few levels deep in case the nesting changes.
  private static func findSwitcherList(in element: AXUIElement, depth: Int) -> AXUIElement? {
    guard depth < 4 else { return nil }
    for child in children(of: element) {
      let subrole: String? = attribute(child, kAXSubroleAttribute)
      if subrole == switcherSubrole {
        return child
      }
      if let found = findSwitcherList(in: child, depth: depth + 1) {
        return found
      }
    }
    return nil
  }

  private static func selectedItem(in list: AXUIElement) -> AXUIElement? {
    if let selected: [AXUIElement] = attribute(list, kAXSelectedChildrenAttribute),
      let first = selected.first
    {
      return first
    }
    return children(of: list).first { item in
      let isSelected: Bool? = attribute(item, kAXSelectedAttribute)
      return isSelected == true
    }
  }

  private static func application(for item: AXUIElement) -> NSRunningApplication? {
    let running = NSWorkspace.shared.runningApplications

    if let url: URL = attribute(item, kAXURLAttribute) {
      let path = url.standardizedFileURL.path
      if let app = running.first(where: { $0.bundleURL?.standardizedFileURL.path == path }) {
        return app
      }
    }

    if let title: String = attribute(item, kAXTitleAttribute) {
      return running.first { $0.activationPolicy == .regular && $0.localizedName == title }
    }
    return nil
  }
}

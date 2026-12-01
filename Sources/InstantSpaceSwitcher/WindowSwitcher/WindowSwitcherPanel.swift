import AppKit

/// The on-screen list of the window switcher: app icons with window titles,
/// laid out in rows, centered on the screen under the mouse. Never takes focus.
@MainActor
final class WindowSwitcherPanel {
  private let itemSize = NSSize(width: 128, height: 124)
  private let iconSize: CGFloat = 72
  private let spacing: CGFloat = 8
  private let padding: CGFloat = 16

  private let panel: NSPanel
  private let background = NSVisualEffectView()
  private var cells: [SwitcherCell] = []
  private var shownIDs: [UInt32] = []

  init() {
    panel = NSPanel(
      contentRect: .zero, styleMask: [.borderless, .nonactivatingPanel],
      backing: .buffered, defer: true)
    panel.level = .popUpMenu
    panel.isOpaque = false
    panel.backgroundColor = .clear
    panel.hasShadow = true
    panel.hidesOnDeactivate = false
    panel.ignoresMouseEvents = true
    panel.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .transient, .ignoresCycle]

    background.material = .hudWindow
    background.blendingMode = .behindWindow
    background.state = .active
    background.wantsLayer = true
    background.layer?.cornerRadius = 18
    background.layer?.masksToBounds = true
    panel.contentView = background
  }

  func show(items: [SwitcherWindow], selected: Int) {
    let screen = Self.screenUnderMouse()
    let visible = screen?.visibleFrame ?? NSRect(x: 0, y: 0, width: 1440, height: 900)

    let maxColumns = max(1, Int((visible.width * 0.9 - padding * 2 + spacing) / (itemSize.width + spacing)))
    let columns = min(items.count, maxColumns)
    let rows = Int(ceil(Double(items.count) / Double(max(columns, 1))))

    let ids = items.map(\.windowID)
    if ids != shownIDs || cells.count != items.count || cells.contains(where: { $0.needsUpdate(from: items) }) {
      rebuild(items: items, columns: columns, rows: rows)
      shownIDs = ids
    }

    for (index, cell) in cells.enumerated() {
      cell.isSelected = index == selected
    }

    let width = padding * 2 + CGFloat(columns) * itemSize.width + CGFloat(columns - 1) * spacing
    let height = padding * 2 + CGFloat(rows) * itemSize.height + CGFloat(rows - 1) * spacing
    let origin = NSPoint(x: visible.midX - width / 2, y: visible.midY - height / 2)
    panel.setFrame(NSRect(origin: origin, size: NSSize(width: width, height: height)), display: true)
    panel.orderFrontRegardless()
  }

  func hide() {
    panel.orderOut(nil)
  }

  private func rebuild(items: [SwitcherWindow], columns: Int, rows: Int) {
    cells.forEach { $0.removeFromSuperview() }
    cells = []
    let totalHeight = padding * 2 + CGFloat(rows) * itemSize.height + CGFloat(rows - 1) * spacing
    for (index, item) in items.enumerated() {
      let column = index % columns
      let row = index / columns
      let x = padding + CGFloat(column) * (itemSize.width + spacing)
      // AppKit's origin is bottom-left; fill rows from the top.
      let y = totalHeight - padding - CGFloat(row + 1) * itemSize.height - CGFloat(row) * spacing
      let cell = SwitcherCell(item: item, iconSize: iconSize)
      cell.frame = NSRect(origin: NSPoint(x: x, y: y), size: itemSize)
      background.addSubview(cell)
      cells.append(cell)
    }
  }

  private static func screenUnderMouse() -> NSScreen? {
    let mouse = NSEvent.mouseLocation
    return NSScreen.screens.first { NSMouseInRect(mouse, $0.frame, false) } ?? NSScreen.main
  }
}

private final class SwitcherCell: NSView {
  private let item: SwitcherWindow
  private let iconView = NSImageView()
  private let titleLabel = NSTextField(labelWithString: "")

  var isSelected = false {
    didSet { needsDisplay = true }
  }

  init(item: SwitcherWindow, iconSize: CGFloat) {
    self.item = item
    super.init(frame: .zero)
    wantsLayer = true

    iconView.image = item.icon
    iconView.imageScaling = .scaleProportionallyUpOrDown
    iconView.translatesAutoresizingMaskIntoConstraints = false

    titleLabel.stringValue = item.title
    titleLabel.toolTip = item.title
    titleLabel.font = .systemFont(ofSize: 11)
    titleLabel.textColor = .labelColor
    titleLabel.alignment = .center
    titleLabel.lineBreakMode = .byTruncatingTail
    titleLabel.maximumNumberOfLines = 2
    titleLabel.cell?.truncatesLastVisibleLine = true
    titleLabel.translatesAutoresizingMaskIntoConstraints = false

    addSubview(iconView)
    addSubview(titleLabel)
    NSLayoutConstraint.activate([
      iconView.topAnchor.constraint(equalTo: topAnchor, constant: 8),
      iconView.centerXAnchor.constraint(equalTo: centerXAnchor),
      iconView.widthAnchor.constraint(equalToConstant: iconSize),
      iconView.heightAnchor.constraint(equalToConstant: iconSize),
      titleLabel.topAnchor.constraint(equalTo: iconView.bottomAnchor, constant: 4),
      titleLabel.leadingAnchor.constraint(equalTo: leadingAnchor, constant: 6),
      titleLabel.trailingAnchor.constraint(equalTo: trailingAnchor, constant: -6),
    ])
  }

  @available(*, unavailable)
  required init?(coder: NSCoder) {
    fatalError("init(coder:) has not been implemented")
  }

  func needsUpdate(from items: [SwitcherWindow]) -> Bool {
    guard let current = items.first(where: { $0.windowID == item.windowID }) else { return true }
    return current.title != item.title
  }

  override func draw(_ dirtyRect: NSRect) {
    guard isSelected else { return }
    let path = NSBezierPath(roundedRect: bounds.insetBy(dx: 1, dy: 1), xRadius: 12, yRadius: 12)
    NSColor.selectedContentBackgroundColor.withAlphaComponent(0.55).setFill()
    path.fill()
  }
}

import AppKit
import CoreGraphics
import Darwin
import Foundation

final class OverlayWindow: NSWindow {
    override var canBecomeKey: Bool { false }
    override var canBecomeMain: Bool { false }
}

final class MaskView: NSView {
    var radius: CGFloat = defaultRadius {
        didSet { needsDisplay = true }
    }

    override func draw(_ dirtyRect: NSRect) {
        guard let ctx = NSGraphicsContext.current?.cgContext else { return }
        ctx.setFillColor(CGColor(red: 0, green: 0, blue: 0, alpha: 1))
        ctx.addPath(maskPath(in: bounds.size, radius: radius))
        ctx.fillPath(using: .evenOdd)
    }
}

final class Controller: NSObject, NSApplicationDelegate {
    private let defaults = UserDefaults.standard
    private var statusItem: NSStatusItem?
    private var windows: [OverlayWindow] = []
    private var lockFD: Int32 = -1

    private var enabled: Bool {
        get { defaults.object(forKey: "enabled") as? Bool ?? true }
        set { defaults.set(newValue, forKey: "enabled") }
    }

    private var radius: CGFloat {
        get { CGFloat(defaults.object(forKey: "radius") as? Double ?? Double(defaultRadius)) }
        set { defaults.set(Double(newValue), forKey: "radius") }
    }

    // MARK: - Lifecycle

    func applicationDidFinishLaunching(_ notification: Notification) {
        guard acquireSingleInstanceLock() else { exit(0) }
        NSApp.setActivationPolicy(.accessory)

        statusItem = NSStatusBar.system.statusItem(withLength: NSStatusItem.squareLength)
        statusItem?.button?.image = makeIcon()
        statusItem?.button?.toolTip = "圆角屏幕"

        rebuildMenu()
        applyOverlay()

        NotificationCenter.default.addObserver(
            self,
            selector: #selector(screensChanged),
            name: NSApplication.didChangeScreenParametersNotification,
            object: nil
        )
    }

    func applicationWillTerminate(_ notification: Notification) {
        removeOverlays()
        if lockFD >= 0 {
            close(lockFD)
            lockFD = -1
        }
    }

    private func acquireSingleInstanceLock() -> Bool {
        let path = (NSTemporaryDirectory() as NSString)
            .appendingPathComponent("com.x1e.roundedcorners.lock")
        let fd = open(path, O_CREAT | O_RDWR, 0o600)
        guard fd >= 0 else { return true }
        if flock(fd, LOCK_EX | LOCK_NB) != 0 {
            close(fd)
            return false
        }
        lockFD = fd
        return true
    }

    // MARK: - Overlay

    private func applyOverlay() {
        if enabled {
            rebuildOverlays()
        } else {
            removeOverlays()
        }
        statusItem?.button?.appearsDisabled = !enabled
    }

    private func removeOverlays() {
        for window in windows {
            window.orderOut(nil)
        }
        windows.removeAll()
    }

    private func rebuildOverlays() {
        removeOverlays()
        let r = radius
        for screen in NSScreen.screens {
            let frame = screen.frame
            let window = OverlayWindow(
                contentRect: frame,
                styleMask: .borderless,
                backing: .buffered,
                defer: false,
                screen: screen
            )
            window.isOpaque = false
            window.backgroundColor = .clear
            window.hasShadow = false
            window.ignoresMouseEvents = true
            window.isMovable = false
            window.level = .screenSaver
            window.sharingType = .none
            window.animationBehavior = .none
            window.collectionBehavior = [.canJoinAllSpaces, .stationary, .fullScreenAuxiliary, .ignoresCycle]

            let view = MaskView(frame: NSRect(origin: .zero, size: frame.size))
            view.radius = r
            window.contentView = view
            window.orderFrontRegardless()
            windows.append(window)
        }
    }

    /// Screen parameters can change during Dock minimize/restore animations (visibleFrame
    /// changes). Rebuilding the windows then makes the masks fade/scale with the Dock
    /// animation and leaves the corners square for a moment. Keep existing overlay windows
    /// and only move/resize them in place; create or drop windows only when the set of
    /// screens actually changes.
    @objc private func screensChanged() {
        guard enabled else { return }
        let screens = NSScreen.screens
        // No structural change (same screen count): just update frames in place.
        if windows.count == screens.count {
            for (i, screen) in screens.enumerated() {
                let w = windows[i]
                if w.frame != screen.frame {
                    w.setFrame(screen.frame, display: true)
                    if let v = w.contentView as? MaskView {
                        v.frame = NSRect(origin: .zero, size: screen.frame.size)
                        v.radius = radius
                    }
                }
            }
            return
        }
        rebuildOverlays()
    }

    // MARK: - Menu

    private func makeIcon() -> NSImage {
        let size = NSSize(width: 18, height: 18)
        let image = NSImage(size: size)
        image.lockFocus()
        let path = NSBezierPath(roundedRect: NSRect(x: 2.5, y: 3.5, width: 13, height: 11), xRadius: 3.5, yRadius: 3.5)
        path.lineWidth = 1.5
        NSColor.black.setStroke()
        path.stroke()
        image.unlockFocus()
        image.isTemplate = true
        return image
    }

    private func rebuildMenu() {
        let menu = NSMenu()

        let toggle = NSMenuItem(title: "开启圆角屏幕", action: #selector(toggleEnabled), keyEquivalent: "")
        toggle.target = self
        toggle.state = enabled ? .on : .off
        menu.addItem(toggle)

        let sizeItem = NSMenuItem(title: "圆角大小", action: nil, keyEquivalent: "")
        let submenu = NSMenu()
        for preset in radiusPresets {
            let label: String
            switch preset {
            case 12: label = "小（12 pt）"
            case 16: label = "中（16 pt，默认）"
            case 20: label = "大（20 pt）"
            default: label = "\(Int(preset)) pt"
            }
            let item = NSMenuItem(title: label, action: #selector(selectRadius(_:)), keyEquivalent: "")
            item.target = self
            item.tag = Int(preset)
            item.state = (radius == preset) ? .on : .off
            submenu.addItem(item)
        }
        sizeItem.submenu = submenu
        menu.addItem(sizeItem)

        let autostart = NSMenuItem(title: "开机自动启动", action: #selector(toggleAutostart), keyEquivalent: "")
        autostart.target = self
        autostart.state = isAutostartEnabled() ? .on : .off
        menu.addItem(autostart)

        menu.addItem(.separator())
        let quit = NSMenuItem(title: "退出", action: #selector(quit), keyEquivalent: "q")
        quit.target = self
        menu.addItem(quit)

        statusItem?.menu = menu
    }

    @objc private func toggleEnabled() {
        enabled = !enabled
        applyOverlay()
        rebuildMenu()
    }

    @objc private func selectRadius(_ sender: NSMenuItem) {
        radius = CGFloat(sender.tag)
        applyOverlay()
        rebuildMenu()
    }

    @objc private func toggleAutostart() {
        if isAutostartEnabled() {
            removeAutostart()
        } else {
            installAutostart()
        }
        rebuildMenu()
    }

    @objc private func quit() {
        NSApp.terminate(nil)
    }

    // MARK: - LaunchAgent

    private var launchAgentPath: String {
        let dir = (FileManager.default.homeDirectoryForCurrentUser.path as NSString)
            .appendingPathComponent("Library/LaunchAgents")
        return (dir as NSString).appendingPathComponent("com.x1e.roundedcorners.plist")
    }

    private func isAutostartEnabled() -> Bool {
        FileManager.default.fileExists(atPath: launchAgentPath)
    }

    private func installAutostart() {
        let exe = Bundle.main.executablePath ?? CommandLine.arguments[0]
        let plist: [String: Any] = [
            "Label": "com.x1e.roundedcorners",
            "ProgramArguments": [exe],
            "RunAtLoad": true,
            "KeepAlive": false,
            "ProcessType": "Interactive",
        ]
        let dir = (launchAgentPath as NSString).deletingLastPathComponent
        try? FileManager.default.createDirectory(atPath: dir, withIntermediateDirectories: true)
        if let data = try? PropertyListSerialization.data(fromPropertyList: plist, format: .xml, options: 0) {
            try? data.write(to: URL(fileURLWithPath: launchAgentPath), options: .atomic)
        }
        let uid = getuid()
        runLaunchctl(["bootout", "gui/\(uid)/com.x1e.roundedcorners"])
        runLaunchctl(["bootstrap", "gui/\(uid)", launchAgentPath])
    }

    private func removeAutostart() {
        let uid = getuid()
        runLaunchctl(["bootout", "gui/\(uid)/com.x1e.roundedcorners"])
        try? FileManager.default.removeItem(atPath: launchAgentPath)
    }

    private func runLaunchctl(_ args: [String]) {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/bin/launchctl")
        process.arguments = args
        process.standardOutput = FileHandle.nullDevice
        process.standardError = FileHandle.nullDevice
        try? process.run()
        process.waitUntilExit()
    }
}

let app = NSApplication.shared
let controller = Controller()
app.delegate = controller
app.run()

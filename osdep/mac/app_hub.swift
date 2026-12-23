/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * mpv is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with mpv.  If not, see <http://www.gnu.org/licenses/>.
 */

import Cocoa

class AppHub: NSObject {
    @objc static let shared = AppHub()

    var mpv: OpaquePointer?
    var input: InputHelper
    var log: LogHelper
    var option: OptionHelper?
    var event: EventHelper?
    var menu: MenuBar?
#if HAVE_MACOS_MEDIA_PLAYER
    var remote: RemoteCommandCenter?
    var remoteStarted = false
#endif
#if HAVE_MACOS_TOUCHBAR
    var touchBar: TouchBar?
#endif
#if HAVE_MACOS_COCOA_CB
    var cocoaCb: CocoaCB?
#endif

    var isApplication: Bool { return NSApp is Application }
    var isBundle: Bool { return ProcessInfo.processInfo.environment["MPVBUNDLE"] == "true" }
    var openEvents: Int = 0
    private var isQuitting: Bool = false
    private let stateLock = NSLock()
    private var optionsDetached: Bool = false
    private var lastAppliedIconId: Int32?
    private var cachedIcons: [Int32: NSImage] = [:]

    private override init() {
        input = InputHelper()
        log = LogHelper()
        super.init()
        log.verbose("AppHub initialised")
    }

    @objc func initMpv(_ mpv: OpaquePointer) {
        event = EventHelper(self, mpv)
        if let mpv = event?.mpv {
            self.mpv = mpv
            log.setLog(mp_log_new(nil, mp_client_get_log(mpv), "app"))
            let optHelper = OptionHelper(UnsafeMutablePointer(mpv), mp_client_get_global(mpv))
            stateLock.withLock {
                option = optHelper
                optionsDetached = false
            }
            input.option = optHelper
            optHelper.setMacOptionCallback(appMacOptsWakeupCallback, context: self)
            DispatchQueue.main.sync {
                menu = MenuBar(self)
                applyAppIcon()
            }
        }
        if let bundlePath = option?.mac.macos_bundle_path, isBundle {
            let path = TypeHelper.toStringArray(bundlePath).joined(separator: ":") + ":" +
                (ProcessInfo.processInfo.environment["PATH"] ?? "")
            log.verbose("Setting Bundle PATH to: \(path)")
            _ = path.withCString { setenv("PATH", $0, 1) }
        }

#if HAVE_MACOS_MEDIA_PLAYER
        // RemoteCommandCenter publishes Now Playing info and requests QuickLook
        // thumbnails of every played file, so only create it when enabled
        if option?.root.media_controls ?? true {
            remote = remote ?? RemoteCommandCenter(self)
            remote?.registerEvents()
            // startRemote() can be called before initMpv(), when the input
            // options are loaded, so start it here if that already happened
            if remoteStarted { remote?.start() }
        } else {
            log.verbose("Media controls disabled, not using RemoteCommandCenter")
        }
#endif
#if HAVE_MACOS_TOUCHBAR
        touchBar = TouchBar(self)
#endif
        log.verbose("AppHub functionality initialised")
    }

    func detachOptionsOnMain() {
        // Perform callback detachment & nil-out atomically under stateLock so
        // initInput(nil) on the core thread can never race past mpv_destroy().
        stateLock.withLock {
            guard !optionsDetached else { return }
            optionsDetached = true
            option?.setMacOptionCallback(nil, context: self)
            option = nil
        }
    }

    @objc func initInput(_ input: OpaquePointer?) {
        if input == nil {
            stateLock.withLock {
                if !optionsDetached {
                    optionsDetached = true
                    option?.setMacOptionCallback(nil, context: self)
                    option = nil
                }
            }
            self.input.signal(input: nil)
            self.log.detach()
            return
        }
        log.verbose("Initialising Input")
        self.input.signal(input: input)
    }

    @objc func initCocoaCb() {
#if HAVE_MACOS_COCOA_CB
        if !isApplication { return }
        log.verbose("Initialising CocoaCB")
        DispatchQueue.main.sync {
            self.cocoaCb = self.cocoaCb ?? CocoaCB(mpv_create_client(mpv, "cocoacb"))
        }
#endif
    }

    @objc func startRemote() {
#if HAVE_MACOS_MEDIA_PLAYER
        log.verbose("Starting RemoteCommandCenter")
        remoteStarted = true
        remote?.start()
#endif
    }

    @objc func stopRemote() {
#if HAVE_MACOS_MEDIA_PLAYER
        log.verbose("Stopping RemoteCommandCenter")
        remoteStarted = false
        remote?.stop()
#endif
    }

    @objc func prepareForQuit() {
        guard NSApp != nil else { return }
        let work = {
            guard let app = NSApp, !self.isQuitting else { return }
            self.isQuitting = true
            if app.isActive {
                NSCursor.setHiddenUntilMouseMoves(false)
            }
            for w in app.windows {
                if let win = w as? Window {
                    win.common.prepareForQuit()
                } else {
                    w.orderOut(nil)
                }
            }
            if self.isApplication && (app.isActive || !app.windows.isEmpty) {
                app.hide(nil)
            }
            CATransaction.flush()
        }
        if Thread.isMainThread {
            work()
        } else {
            DispatchQueue.main.async(execute: work)
        }
    }

    private func activeMpvWindows() -> [Window] {
        return NSApp.windows.compactMap { $0 as? Window }.filter {
            $0.common != nil && !$0.common.isQuitting
        }
    }

    private func restoreOrOpenWindow(fromReopen: Bool, hasVisibleWindows: Bool) -> Bool {
        guard isApplication, !isQuitting else { return false }

        let (detached, opt) = stateLock.withLock { (optionsDetached, option) }
        if !fromReopen && (detached || opt == nil) { return false }

        if NSApp.isHidden {
            NSApp.unhide(nil)
        }

        let mpvWindows = activeMpvWindows()
        if mpvWindows.isEmpty {
            if fromReopen && NSApp.modalWindow != nil {
                NSApp.activate(ignoringOtherApps: true)
                return true
            }
            if !detached, let option = opt {
                if NSApp.activationPolicy() != .regular && option.mac.macos_app_activation_policy == 0 {
                    NSApp.setActivationPolicy(.regular)
                    applyAppIcon(force: true)
                }
                option.updateVoOptions()
                if option.vo.window_minimized {
                    _ = input.command("no-osd set window-minimized no")
                }
                if option.vo.focus_on == 0 {
                    _ = input.command("no-osd set focus-on open")
                }
            } else if NSApp.activationPolicy() != .regular {
                NSApp.setActivationPolicy(.regular)
                applyAppIcon(force: true)
            }
            if fromReopen {
                log.verbose("Reopen requested with no window; forcing window open")
            }
            _ = input.command("no-osd set force-window immediate")
            input.wakeup()
            NSApp.activate(ignoringOtherApps: true)
            return false
        }

        var restoredAny = false
        for win in mpvWindows {
            if win.isMiniaturized {
                win.deminiaturize(nil)
                restoredAny = true
            }
            if !win.isVisible {
                win.makeKeyAndOrderFront(nil)
                restoredAny = true
            }
        }

        if restoredAny || (fromReopen && !hasVisibleWindows) {
            if NSApp.modalWindow == nil {
                mpvWindows.first?.makeKeyAndOrderFront(nil)
            }
            NSApp.activate(ignoringOtherApps: true)
            return false
        }

        return true
    }

    private func prepareWindowForExternalOpen() {
        _ = restoreOrOpenWindow(fromReopen: false, hasVisibleWindows: true)
    }

    func handleReopen(hasVisibleWindows: Bool) -> Bool {
        return restoreOrOpenWindow(fromReopen: true, hasVisibleWindows: hasVisibleWindows)
    }

    func open(urls: [URL]) {
        let files = urls.map {
            if $0.isFileURL { return $0.path }
            let path = $0.absoluteString
            return path.removingPercentEncoding ?? path
        }.sorted { (strL: String, strR: String) -> Bool in
            return strL.localizedStandardCompare(strR) == .orderedAscending
        }
        log.verbose("\(openEvents > 0 ? "Appending" : "Opening") dropped files: \(files)")
        prepareWindowForExternalOpen()
        input.handleDnd(files: files, append: openEvents > 0)
        openEvents += 1
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.1) { self.openEvents -= 1 }
    }

    private let appMacOptsWakeupCallback: OptionHelper.WakeupCallback = { ctx in
        guard let ctx = ctx else { return }
        let hub = unsafeBitCast(ctx, to: AppHub.self)
        DispatchQueue.main.async {
            hub.handleMacOptsUpdate()
        }
    }

    private func handleMacOptsUpdate() {
        let optHelper: OptionHelper? = stateLock.withLock { optionsDetached ? nil : option }
        guard !isQuitting, let option = optHelper else { return }
        var opt: UnsafeMutableRawPointer?
        while option.nextChangedMacOption(property: &opt) {
            if opt == TypeHelper.toPointer(&option.macPtr.pointee.macos_app_icon) {
                applyAppIcon(option.mac.macos_app_icon)
            }
        }
    }

    private func iconResourceName(for iconId: Int32) -> String {
        switch iconId {
        case Int32(MAC_ICON_OLED):
            return "icon-oled"
        case Int32(MAC_ICON_DICHROIC):
            return "icon-dichroic"
        default:
            return "icon"
        }
    }

    private func loadBundledIcon(named name: String) -> NSImage? {
        if let url = Bundle.main.url(forResource: name, withExtension: "icns"),
           let img = NSImage(contentsOf: url)
        {
            return img
        }
        if let exeUrl = Bundle.main.executableURL?.resolvingSymlinksInPath() {
            let candidates = [
                exeUrl.deletingLastPathComponent()
                    .deletingLastPathComponent()
                    .appendingPathComponent("Resources/\(name).icns"),
                exeUrl.deletingLastPathComponent()
                    .appendingPathComponent("MPV.app/Contents/Resources/\(name).icns"),
                exeUrl.deletingLastPathComponent()
                    .appendingPathComponent("mpv.app/Contents/Resources/\(name).icns")
            ]
            for url in candidates {
                if FileManager.default.fileExists(atPath: url.path),
                   let img = NSImage(contentsOf: url)
                {
                    return img
                }
            }
        }
        return nil
    }

    func getIcon(for iconId: Int32? = nil) -> NSImage {
        let id: Int32 = iconId ?? stateLock.withLock {
            optionsDetached ? Int32(MAC_ICON_PLATINUM) : (option?.mac.macos_app_icon ?? Int32(MAC_ICON_PLATINUM))
        }
        if let cached = stateLock.withLock({ cachedIcons[id] }) {
            return cached
        }
        let resourceName = iconResourceName(for: id)
        let resolved: NSImage
        if let icon = loadBundledIcon(named: resourceName) {
            resolved = icon
        } else if let iconData = app_bridge_icon(), let icon = NSImage(data: iconData) {
            resolved = icon
        } else {
            return NSImage(size: NSSize(width: 1, height: 1))
        }
        stateLock.withLock { cachedIcons[id] = resolved }
        return resolved
    }

    func applyAppIcon(_ iconId: Int32? = nil, force: Bool = false) {
        let id: Int32 = iconId ?? stateLock.withLock {
            optionsDetached ? Int32(MAC_ICON_PLATINUM) : (option?.mac.macos_app_icon ?? Int32(MAC_ICON_PLATINUM))
        }
        let apply = {
            if self.isQuitting { return }
            if !force && self.lastAppliedIconId == id {
                return
            }
            let icon = self.getIcon(for: id)
            self.menu?.appIcon = icon
            self.lastAppliedIconId = id
            if self.isBundle && id == Int32(MAC_ICON_PLATINUM) {
                NSApp.applicationIconImage = nil
            } else {
                NSApp.applicationIconImage = icon
            }
        }
        if Thread.isMainThread {
            apply()
        } else {
            DispatchQueue.main.async(execute: apply)
        }
    }

    func getMacConf() -> UnsafePointer<m_sub_options>? {
        return app_bridge_mac_conf()
    }

    func getVoConf() -> UnsafePointer<m_sub_options>? {
        return app_bridge_vo_conf()
    }

    func getRootConf() -> UnsafePointer<m_sub_options>? {
        return app_bridge_root_conf()
    }
}

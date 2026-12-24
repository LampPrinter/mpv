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
import IOKit.pwr_mgt

class Common: NSObject {
    var option: OptionHelper
    var input: InputHelper?
    var log: LogHelper
    let queue: DispatchQueue = DispatchQueue(label: "io.mpv.queue")

    @objc let isEmbedded: Bool
    @objc var window: Window?
    weak var hostView: NSView?
    var effectiveWindow: NSWindow? { return window ?? hostView?.window }
    var view: View?
    var titleBar: TitleBar?
    lazy var menuContext = MenuContext(common: self)

    var link: CVDisplayLink?

    let eventsLock = NSLock()
    var vo: UnsafeMutablePointer<vo>?
    var events: Int = 0
    var aspectTransitionTargetPx: (Int32, Int32) = (0, 0)

    var lightSensor: io_connect_t = 0
    var lightSensorNotification: io_object_t = IO_OBJECT_NULL
    var lastLmu: Double = 0
    var lightSensorIOPort: IONotificationPortRef?

    var displaySleepAssertion: IOPMAssertionID = IOPMAssertionID(0)

    var appNotificationObservers: [NSObjectProtocol] = []
    var hostObservers: [NSObjectProtocol] = []
    private weak var observedHostWindow: NSWindow?
    private var lastObservedScreenID: CGDirectDisplayID = 0
    private var lastObservedWinVisible: Bool = false
    private var lastReportedHostPixelSize: CGSize = .zero
    private var lastReportedHostScale: CGFloat = 0

    var cursorVisibilityWanted: Bool = true
    var needsInitialDraw: Bool = true
    var isQuitting: Bool = false

    let geometryLock = NSLock()
    var cachedFramePixelSize: CGSize = .zero
    var cachedUnfsPointSize: NSSize = NSSize(width: 1280, height: 720)
    var cachedUnfsPixelSize: NSSize = NSSize(width: 1280, height: 720)
    var cachedBackingScale: CGFloat = 2.0
    var cachedDisplayPixelSize: CGSize = .zero
    var cachedDisplayName: String = "Unknown"
    var cachedDisplayID: CGDirectDisplayID = 0
    var cachedFocused: Bool = false
    var cachedWindowID: Int64 = 0
    var cachedEmbeddedVisible: Bool = false
    var cachedHostHidden: Bool = false
    var cachedAmbientLux: Double? = nil
    var cachedScreenICCData: Data? = nil
    var nominalDisplayFps: Double = 120.0

    let edrLock = NSLock()
    var cachedMaxEDR: Float = 1.0
    var lastNotifiedMaxEDR: Float = 1.0
    var cachedMaxPotentialEDR: Float = 1.0
    var cachedMaxRefEDR: Float = 0.0
    var cachedCanRepresentP3: Bool = true
    var edrDebounceWorkItem: DispatchWorkItem?

    var title: String = "mpv" {
        didSet { if !isEmbedded, let window = window { window.title = title } }
    }

    init(_ option: OptionHelper, _ log: LogHelper, embedded: Bool = false) {
        self.option = option
        self.log = log
        self.isEmbedded = embedded
    }

    func initMisc(_ vo: UnsafeMutablePointer<vo>) {
        startDisplayLink(vo)
        initLightSensor()
        addDisplayReconfigureObserver()
        addAppNotifications()
        updateCachedWindowGeometry()
        option.setMacOptionCallback(macOptsWakeupCallback, context: self)
    }

    func updateCachedWindowGeometry() {
        guard Thread.isMainThread else { return }
        let targetWin = effectiveWindow
        let screen = targetWin?.screen ?? window?.currentScreen ??
                     getTargetScreen(forFullscreen: false) ?? NSScreen.main
        let scale = max(targetWin?.backingScaleFactor ?? screen?.backingScaleFactor ?? 2.0, 1.0)
        let displayPx = screen.map { $0.convertRectToBacking($0.frame).size } ?? .zero
        let displayName = screen?.uniqueName ?? "Unknown"
        let displayID = screen?.displayID ?? 0
        let iccData = screen?.colorSpace?.iccProfileData
        let active = NSApp.isActive && (targetWin?.isKeyWindow ?? true)
        var screenMaxFps: Double = 0
        if #available(macOS 12.0, *), let maxFps = screen?.maximumFramesPerSecond, maxFps > 0 {
            screenMaxFps = Double(maxFps)
        }

        if isEmbedded {
            if let host = self.hostView {
                let bounds = host.bounds
                let framePx: CGSize
                if host.window != nil {
                    framePx = host.convertToBacking(bounds).size
                } else {
                    framePx = CGSize(width: bounds.size.width * scale, height: bounds.size.height * scale)
                }
                let wid = Int64(Int(bitPattern: Unmanaged.passUnretained(host).toOpaque()))
                let winVisible = host.window?.occlusionState.contains(.visible) ?? false
                lastObservedWinVisible = winVisible
                let viewHidden = host.isHiddenOrHasHiddenAncestor
                let vis = winVisible && !viewHidden && framePx.width >= 1 && framePx.height >= 1
                lastReportedHostPixelSize = CGSize(width: framePx.width.rounded(), height: framePx.height.rounded())
                lastReportedHostScale = scale
                geometryLock.withLock {
                    cachedFramePixelSize = framePx
                    cachedUnfsPointSize = bounds.size
                    cachedUnfsPixelSize = framePx
                    cachedBackingScale = scale
                    cachedDisplayPixelSize = displayPx
                    cachedDisplayName = displayName
                    cachedDisplayID = displayID
                    cachedFocused = active
                    cachedWindowID = wid
                    cachedEmbeddedVisible = vis && !cachedHostHidden
                    cachedScreenICCData = iccData
                    if screenMaxFps > 0 {
                        nominalDisplayFps = screenMaxFps
                    }
                }
            } else {
                geometryLock.withLock {
                    cachedFramePixelSize = .zero
                    cachedEmbeddedVisible = false
                    cachedBackingScale = scale
                    cachedDisplayPixelSize = displayPx
                    cachedDisplayName = displayName
                    cachedDisplayID = displayID
                    cachedFocused = false
                    cachedWindowID = 0
                    cachedScreenICCData = iccData
                }
            }
        } else if let window = self.window {
            let framePx = window.convertToBacking(window.frame).size
            let unfsPt = window.unfsContentFrame.size
            let unfsPx = window.convertToBacking(window.unfsContentFrame).size
            let wid = unsafeBitCast(window, to: Int64.self)
            geometryLock.withLock {
                cachedFramePixelSize = framePx
                cachedUnfsPointSize = unfsPt
                cachedUnfsPixelSize = unfsPx
                cachedBackingScale = scale
                cachedDisplayPixelSize = displayPx
                cachedDisplayName = displayName
                cachedDisplayID = displayID
                cachedFocused = active
                cachedWindowID = wid
                cachedScreenICCData = iccData
                if screenMaxFps > 0 {
                    nominalDisplayFps = screenMaxFps
                }
            }
        } else {
            geometryLock.withLock {
                cachedBackingScale = scale
                cachedDisplayPixelSize = displayPx
                cachedDisplayName = displayName
                cachedDisplayID = displayID
                cachedFocused = active
                cachedWindowID = 0
                cachedScreenICCData = iccData
                if screenMaxFps > 0 {
                    nominalDisplayFps = screenMaxFps
                }
            }
        }
    }

    func refreshNominalDisplayFps() {
        var fps: Double = 0
        if #available(macOS 12.0, *), Thread.isMainThread,
           let sFps = effectiveWindow?.screen?.maximumFramesPerSecond, sFps > 0
        {
            fps = Double(sFps)
        } else if let link = self.link {
            let nominalData = CVDisplayLinkGetNominalOutputVideoRefreshPeriod(link)
            if (nominalData.flags & Int32(CVTimeFlags.isIndefinite.rawValue)) < 1 && nominalData.timeValue > 0 {
                fps = Double(nominalData.timeScale) / Double(nominalData.timeValue)
            }
        }
        if fps > 0 {
            geometryLock.withLock { nominalDisplayFps = fps }
        }
    }

    func initApp() {
        if isEmbedded { return }
        var policy: NSApplication.ActivationPolicy = .regular
        switch option.mac.macos_app_activation_policy {
        case 0: policy = .regular
        case 1: policy = .accessory
        case 2: policy = .prohibited
        default: break
        }

        NSApp.setActivationPolicy(policy)
        setAppIcon()
    }

    func initWindow(_ vo: UnsafeMutablePointer<vo>, _ previousActiveApp: NSRunningApplication?) {
        let (targetScreen, wr, _) = getInitProperties(vo)

        guard let view = self.view else {
            log.error("Something went wrong, no View was initialized")
            exit(1)
        }

        window = Window(contentRect: wr, screen: targetScreen, view: view, common: self)
        guard let window = self.window else {
            log.error("Something went wrong, no Window was initialized")
            exit(1)
        }

        window.setOnTop(Bool(option.vo.ontop), Int(option.vo.ontop_level))
        window.setOnAllWorkspaces(Bool(option.vo.all_workspaces))
        window.keepAspect = Bool(option.vo.keepaspect_window)
        window.title = title
        window.border = Bool(option.vo.border)

        titleBar = TitleBar(frame: wr, window: window, common: self)

        let maximized = Bool(option.vo.window_maximized)
        let minimized = Bool(option.vo.window_minimized)
        window.isRestorable = false
        window.isReleasedWhenClosed = false
        window.setMaximized((minimized || !maximized) ? window.isZoomed : maximized)
        window.setMinimized(minimized)
        window.makeMain()
        window.makeKey()

        view.layer?.contentsScale = window.backingScaleFactor

        if !minimized {
            window.orderFront(nil)
        }

        NSApp.activate(ignoringOtherApps: option.vo.focus_on >= 1)

        if option.vo.focus_on == 0 {
            previousActiveApp?.activate()
        }
        updateCachedWindowGeometry()
        _ = updateEDRState()
    }

    func initView(_ vo: UnsafeMutablePointer<vo>, _ layer: CALayer) {
        let (_, wr, _) = getInitProperties(vo)

        view = View(frame: wr, common: self)
        guard let view = self.view else {
            log.error("Something went wrong, no View was initialized")
            exit(1)
        }

        view.layer = layer
        view.wantsLayer = true
        view.layerContentsPlacement = .scaleProportionallyToFit
        layer.delegate = view
    }

    func initWindowState() {
        if option.vo.fullscreen {
            DispatchQueue.main.async {
                self.window?.toggleFullScreen(nil)
            }
        }
    }

    func removeHostObservers() {
        hostObservers.forEach { NotificationCenter.default.removeObserver($0) }
        hostObservers.removeAll()
        observedHostWindow = nil
        lastObservedScreenID = 0
    }

    /// Lightweight O(1) geometry refresh for high-frequency host frame changes (fullscreen animation,
    /// live edge drag, pinch-to-resize). Avoids ColorSync ICC profile copy, regex display-name parsing,
    /// and WindowServer occlusion IPC on every animation frame, and deduplicates back-to-back
    /// frameDidChange + boundsDidChange notifications when pixel dimensions have not changed.
    private func updateCachedHostGeometryFast(for host: NSView) -> Bool {
        guard Thread.isMainThread else { return false }
        let win = host.window
        let scale = max(win?.backingScaleFactor ?? geometryLock.withLock { cachedBackingScale }, 1.0)
        let bounds = host.bounds
        let framePx: CGSize
        if win != nil {
            framePx = host.convertToBacking(bounds).size
        } else {
            framePx = CGSize(width: bounds.size.width * scale, height: bounds.size.height * scale)
        }
        let roundedPx = CGSize(width: framePx.width.rounded(), height: framePx.height.rounded())
        let sizeChanged = roundedPx != lastReportedHostPixelSize || abs(scale - lastReportedHostScale) > 0.001
        if !sizeChanged {
            return false
        }
        lastReportedHostPixelSize = roundedPx
        lastReportedHostScale = scale

        if !lastObservedWinVisible, let win = win {
            lastObservedWinVisible = win.occlusionState.contains(.visible)
        }
        let wid = Int64(Int(bitPattern: Unmanaged.passUnretained(host).toOpaque()))
        let viewHidden = host.isHiddenOrHasHiddenAncestor
        let vis = lastObservedWinVisible && !viewHidden && framePx.width >= 1 && framePx.height >= 1
        geometryLock.withLock {
            cachedFramePixelSize = framePx
            cachedUnfsPointSize = bounds.size
            cachedUnfsPixelSize = framePx
            cachedBackingScale = scale
            cachedWindowID = wid
            cachedEmbeddedVisible = vis && !cachedHostHidden
        }
        return true
    }

    func bindHostObservers(for host: NSView, layer: CALayer) {
        guard Thread.isMainThread else { return }
        let win = host.window
        if !hostObservers.isEmpty && observedHostWindow === win {
            return
        }
        removeHostObservers()
        observedHostWindow = win
        lastObservedScreenID = win?.screen?.displayID ?? 0
        lastObservedWinVisible = win?.occlusionState.contains(.visible) ?? false
        host.postsFrameChangedNotifications = true
        host.postsBoundsChangedNotifications = true

        let nc = NotificationCenter.default
        let onViewGeometryChange: (Notification) -> Void = { [weak self, weak host, weak layer] _ in
            guard let self = self, !self.isQuitting, let host = host else { return }
            let run = {
                if host.window !== self.observedHostWindow, let layer = layer {
                    self.bindHostObservers(for: host, layer: layer)
                }
                let scale = max(host.window?.backingScaleFactor ?? NSScreen.main?.backingScaleFactor ?? 2.0, 1.0)
                if let layer = layer, abs(layer.contentsScale - scale) > 0.001 {
                    CATransaction.begin()
                    CATransaction.setDisableActions(true)
                    layer.contentsScale = scale
                    CATransaction.commit()
                }
                if self.updateCachedHostGeometryFast(for: host) {
                    self.windowDidResize()
                }
            }
            if Thread.isMainThread { run() } else { DispatchQueue.main.async(execute: run) }
        }
        // queue: nil ensures synchronous execution inside the current CATransaction (zero 1-frame resize lag).
        hostObservers.append(nc.addObserver(forName: NSView.frameDidChangeNotification, object: host, queue: nil, using: onViewGeometryChange))
        hostObservers.append(nc.addObserver(forName: NSView.boundsDidChangeNotification, object: host, queue: nil, using: onViewGeometryChange))

        if let win = win {
            let syncMain: (@escaping () -> Void) -> Void = { block in
                if Thread.isMainThread { block() } else { DispatchQueue.main.async(execute: block) }
            }
            hostObservers.append(nc.addObserver(forName: NSWindow.willStartLiveResizeNotification, object: win, queue: nil) { [weak self] _ in
                syncMain { self?.windowWillStartLiveResize() }
            })
            hostObservers.append(nc.addObserver(forName: NSWindow.didEndLiveResizeNotification, object: win, queue: nil) { [weak self] _ in
                syncMain { self?.windowDidEndLiveResize() }
            })
            hostObservers.append(nc.addObserver(forName: NSWindow.didChangeScreenNotification, object: win, queue: nil) { [weak self, weak win, weak layer] _ in
                syncMain {
                    guard let self = self, !self.isQuitting, let win = win, let screen = win.screen else { return }
                    let newID = screen.displayID
                    guard newID != 0 && newID != self.lastObservedScreenID else { return }
                    self.lastObservedScreenID = newID
                    let scale = max(win.backingScaleFactor, 1.0)
                    if let layer = layer, abs(layer.contentsScale - scale) > 0.001 {
                        CATransaction.begin()
                        CATransaction.setDisableActions(true)
                        layer.contentsScale = scale
                        CATransaction.commit()
                    }
                    self.updateCachedWindowGeometry()
                    self.updateDisplaylink()
                    self.windowDidChangeScreen()
                }
            })
            hostObservers.append(nc.addObserver(forName: NSWindow.didChangeScreenProfileNotification, object: win, queue: nil) { [weak self] _ in
                syncMain {
                    self?.updateCachedWindowGeometry()
                    self?.windowDidChangeScreenProfile()
                }
            })
            hostObservers.append(nc.addObserver(forName: NSWindow.didChangeBackingPropertiesNotification, object: win, queue: nil) { [weak self] _ in
                syncMain {
                    self?.windowDidChangeBackingProperties()
                }
            })
            hostObservers.append(nc.addObserver(forName: NSWindow.didChangeOcclusionStateNotification, object: win, queue: nil) { [weak self] _ in
                syncMain {
                    self?.updateCachedWindowGeometry()
                    self?.windowDidChangeOcclusionState()
                }
            })
            hostObservers.append(nc.addObserver(forName: NSWindow.didBecomeMainNotification, object: win, queue: nil) { [weak self] _ in
                syncMain { self?.windowDidBecomeMain() }
            })
            hostObservers.append(nc.addObserver(forName: NSWindow.didMiniaturizeNotification, object: win, queue: nil) { [weak self] _ in
                syncMain {
                    self?.windowDidMiniaturize()
                    self?.updateCachedWindowGeometry()
                }
            })
            hostObservers.append(nc.addObserver(forName: NSWindow.didBecomeKeyNotification, object: win, queue: nil) { [weak self] _ in
                syncMain {
                    self?.geometryLock.withLock { self?.cachedFocused = true }
                    self?.flagEvents(VO_EVENT_FOCUS)
                }
            })
            hostObservers.append(nc.addObserver(forName: NSWindow.didResignKeyNotification, object: win, queue: nil) { [weak self] _ in
                syncMain {
                    self?.geometryLock.withLock { self?.cachedFocused = false }
                    self?.flagEvents(VO_EVENT_FOCUS)
                }
            })
            hostObservers.append(nc.addObserver(forName: NSWindow.didEnterFullScreenNotification, object: win, queue: nil) { [weak self] _ in
                syncMain {
                    self?.updateCachedWindowGeometry()
                    self?.windowDidResize()
                }
            })
            hostObservers.append(nc.addObserver(forName: NSWindow.didExitFullScreenNotification, object: win, queue: nil) { [weak self] _ in
                syncMain {
                    self?.updateCachedWindowGeometry()
                    self?.windowDidResize()
                }
            })
        }
    }

    func detachThreadSafeResources() {
        option.setMacOptionCallback(nil, context: self)
        eventsLock.withLock { self.vo = nil }
        geometryLock.withLock {
            cachedWindowID = 0
            cachedEmbeddedVisible = false
        }
        cancelEDRDebounce()
        stopDisplaylink()
        uninitLightSensor()
        removeDisplayReconfigureObserver()
        enableDisplaySleep()
    }

    func detachMainThreadResources() {
        guard Thread.isMainThread else { return }
        if !isEmbedded {
            setCursorVisibility(true)
        }
        removeAppNotifications()
        removeHostObservers()
        if !isEmbedded {
            window?.orderOut(nil)
            titleBar?.removeFromSuperview()
            view?.removeFromSuperview()
        }
    }

    func uninitCommon() {
        detachThreadSafeResources()
        if Thread.isMainThread {
            detachMainThreadResources()
        } else {
            DispatchQueue.main.async { [weak self] in
                self?.detachMainThreadResources()
            }
        }
    }

    func displayLinkCallback(_ displayLink: CVDisplayLink,
                             _ inNow: UnsafePointer<CVTimeStamp>,
                             _ inOutputTime: UnsafePointer<CVTimeStamp>,
                             _ flagsIn: CVOptionFlags,
                             _ flagsOut: UnsafeMutablePointer<CVOptionFlags>) -> CVReturn {
        return kCVReturnSuccess
    }

    func startDisplayLink(_ vo: UnsafeMutablePointer<vo>) {
        CVDisplayLinkCreateWithActiveCGDisplays(&link)

        guard let screen = effectiveWindow?.screen ?? getTargetScreen(forFullscreen: false) ?? NSScreen.main,
              let link = self.link else {
            log.warning("Couldn't start DisplayLink, no Screen or DisplayLink available")
            return
        }

        CVDisplayLinkSetCurrentCGDisplay(link, screen.displayID)
        CVDisplayLinkSetOutputHandler(link) { link, now, out, inFlags, outFlags -> CVReturn in
            return self.displayLinkCallback(link, now, out, inFlags, outFlags)
        }
        CVDisplayLinkStart(link)
        refreshNominalDisplayFps()
    }

    func stopDisplaylink() {
        if let link = self.link, CVDisplayLinkIsRunning(link) {
            CVDisplayLinkStop(link)
        }
    }

    func updateDisplaylink() {
        guard let screen = effectiveWindow?.screen ?? NSScreen.main, let link = self.link else {
            log.warning("Couldn't update DisplayLink, no Screen or DisplayLink available")
            return
        }

        CVDisplayLinkSetCurrentCGDisplay(link, screen.displayID)
        refreshNominalDisplayFps()
        queue.asyncAfter(deadline: DispatchTime.now() + 0.1) { [weak self] in
            self?.flagEvents(VO_EVENT_WIN_STATE)
        }
    }

    func currentFps() -> Double {
        if let link = self.link {
            var actualFps = CVDisplayLinkGetActualOutputVideoRefreshPeriod(link)
            let nominalData = CVDisplayLinkGetNominalOutputVideoRefreshPeriod(link)

            if (nominalData.flags & Int32(CVTimeFlags.isIndefinite.rawValue)) < 1 {
                let nominalFps = Double(nominalData.timeScale) / Double(nominalData.timeValue)

                if actualFps > 0 {
                    actualFps = 1/actualFps
                }

                if fabs(actualFps - nominalFps) > 0.1 {
                    log.verbose("Falling back to nominal display refresh rate: \(nominalFps)")
                    return nominalFps
                } else {
                    return actualFps
                }
            }
        } else {
            log.warning("No DisplayLink available")
        }

        log.warning("Falling back to standard display refresh rate: 60Hz")
        return 60.0
    }

    func enableDisplaySleep() {
        if displaySleepAssertion != IOPMAssertionID(0) {
            IOPMAssertionRelease(displaySleepAssertion)
            displaySleepAssertion = IOPMAssertionID(0)
        }
    }

    func disableDisplaySleep() {
        if displaySleepAssertion != IOPMAssertionID(0) { return }
        IOPMAssertionCreateWithName(
            kIOPMAssertionTypePreventUserIdleDisplaySleep as CFString,
            IOPMAssertionLevel(kIOPMAssertionLevelOn),
            "io.mpv.video_playing_back" as CFString,
            &displaySleepAssertion)
    }

    func lmuToLux(_ lmu: Double) -> Double {
        let power_c4: Double = 1 / pow(10, 27)
        let power_c3: Double = 1 / pow(10, 19)
        let power_c2: Double = 1 / pow(10, 12)
        let power_c1: Double = 1 / pow(10, 5)

        let term4: Double = -3.0 * power_c4 * pow(lmu, 4.0)
        let term3: Double = 2.6 * power_c3 * pow(lmu, 3.0)
        let term2: Double = -3.4 * power_c2 * pow(lmu, 2.0)
        let term1: Double = 3.9 * power_c1 * lmu

        let lux = ceil(term4 + term3 + term2 + term1 - 0.19)
        return lux > 0 ? lux : 0
    }

    var lightSensorCallback: IOServiceInterestCallback = { (ctx, _ service, _ messageType, _ messageArgument) in
        let com = unsafeBitCast(ctx, to: Common.self)
        if com.isQuitting || com.lightSensor == 0 { return }

        var outputs: UInt32 = 2
        var values: [UInt64] = [0, 0]

        let kr = IOConnectCallMethod(com.lightSensor, 0, nil, 0, nil, 0, &values, &outputs, nil, nil)
        if kr == KERN_SUCCESS {
            let mean: Double = (Double(values[0]) + Double(values[1])) / 2
            let lux = com.lmuToLux(mean)
            let changed = com.lastLmu != mean
            com.lastLmu = mean
            com.geometryLock.withLock { com.cachedAmbientLux = lux }
            if changed {
                com.lightSensorUpdate()
            }
        }
    }

    func lightSensorUpdate() {
        flagEvents(VO_EVENT_AMBIENT_LIGHTING_CHANGED)
    }

    func initLightSensor() {
        let mainPort: mach_port_t
        if #available(macOS 12.0, *) { mainPort = kIOMainPortDefault } else { mainPort = kIOMasterPortDefault }

        let srv = IOServiceGetMatchingService(mainPort, IOServiceMatching("AppleLMUController"))
        if srv == IO_OBJECT_NULL {
            log.verbose("Can't find an ambient light sensor")
            return
        }

        lightSensorIOPort = IONotificationPortCreate(mainPort)
        IONotificationPortSetDispatchQueue(lightSensorIOPort, queue)
        var n = io_object_t(IO_OBJECT_NULL)
        IOServiceAddInterestNotification(lightSensorIOPort, srv, kIOGeneralInterest, lightSensorCallback,
                                         TypeHelper.bridge(obj: self), &n)
        lightSensorNotification = n
        let kr = IOServiceOpen(srv, mach_task_self_, 0, &lightSensor)
        IOObjectRelease(srv)

        if kr != KERN_SUCCESS {
            log.verbose("Can't start ambient light sensor connection")
            return
        }
        lightSensorCallback(TypeHelper.bridge(obj: self), 0, 0, nil)
    }

    func uninitLightSensor() {
        geometryLock.withLock { cachedAmbientLux = nil }
        if lightSensorNotification != IO_OBJECT_NULL {
            IOObjectRelease(lightSensorNotification)
            lightSensorNotification = IO_OBJECT_NULL
        }
        if let port = lightSensorIOPort {
            IONotificationPortDestroy(port)
            lightSensorIOPort = nil
        }
        if lightSensor != 0 {
            IOServiceClose(lightSensor)
            lightSensor = 0
        }
    }

    var reconfigureCallback: CGDisplayReconfigurationCallBack = { (display, flags, userInfo) in
        if flags.contains(.setModeFlag) {
            let com = unsafeBitCast(userInfo, to: Common.self)
            let cachedID = com.geometryLock.withLock { com.cachedDisplayID }
            let displayID = cachedID != 0 ? cachedID : display

            if displayID == display {
                com.log.verbose("Detected display mode change, updating screen refresh rate")
                DispatchQueue.main.async { [weak com] in
                    guard let com = com, !com.isQuitting else { return }
                    com.updateCachedWindowGeometry()
                    com.flagEvents(VO_EVENT_WIN_STATE)
                }
            }
        }
    }

    func addDisplayReconfigureObserver() {
        CGDisplayRegisterReconfigurationCallback(reconfigureCallback, TypeHelper.bridge(obj: self))
    }

    func removeDisplayReconfigureObserver() {
        CGDisplayRemoveReconfigurationCallback(reconfigureCallback, TypeHelper.bridge(obj: self))
    }

    func addAppNotifications() {
        let nc = NotificationCenter.default
        let syncMain: (@escaping () -> Void) -> Void = { block in
            if Thread.isMainThread { block() } else { DispatchQueue.main.async(execute: block) }
        }
        appNotificationObservers.append(nc.addObserver(
            forName: NSApplication.didBecomeActiveNotification,
            object: nil,
            queue: nil,
            using: { [weak self] _ in syncMain { self?.appDidBecomeActive() } }
        ))
        appNotificationObservers.append(nc.addObserver(
            forName: NSApplication.didResignActiveNotification,
            object: nil,
            queue: nil,
            using: { [weak self] _ in syncMain { self?.appDidResignActive() } }
        ))
        appNotificationObservers.append(nc.addObserver(
            forName: NSApplication.didChangeScreenParametersNotification,
            object: nil,
            queue: nil,
            using: { [weak self] _ in syncMain { self?.handleScreenParametersChanged() } }
        ))
    }

    func cancelEDRDebounce() {
        let pending = edrLock.withLock { () -> DispatchWorkItem? in
            let item = edrDebounceWorkItem
            edrDebounceWorkItem = nil
            return item
        }
        pending?.cancel()
    }

    func handleScreenParametersChanged() {
        if isQuitting { return }
        updateCachedWindowGeometry()
        refreshNominalDisplayFps()
        let screen = effectiveWindow?.screen ?? getTargetScreen(forFullscreen: false) ?? NSScreen.main
        let maxEDR = Float(screen?.maximumExtendedDynamicRangeColorComponentValue ?? 1.0)
        let maxPotEDR = Float(screen?.maximumPotentialExtendedDynamicRangeColorComponentValue ?? 1.0)
        let maxRefEDR = Float(screen?.maximumReferenceExtendedDynamicRangeColorComponentValue ?? 0.0)
        let canP3 = screen?.canRepresent(.p3) ?? true
        let capsChanged: Bool = edrLock.withLock {
            let changed = abs(cachedMaxPotentialEDR - maxPotEDR) > 0.01 ||
                          abs(cachedMaxRefEDR - maxRefEDR) > 0.01 ||
                          cachedCanRepresentP3 != canP3
            cachedMaxEDR = maxEDR
            cachedMaxPotentialEDR = maxPotEDR
            cachedMaxRefEDR = maxRefEDR
            cachedCanRepresentP3 = canP3
            if changed {
                lastNotifiedMaxEDR = maxEDR
            }
            return changed
        }
        if capsChanged {
            cancelEDRDebounce()
            log.verbose("EDR state updated: current=\(maxEDR) potential=\(maxPotEDR) ref=\(maxRefEDR)")
            flagEvents(VO_EVENT_WIN_STATE | VO_EVENT_EXPOSE)
            return
        }

        let item = DispatchWorkItem { [weak self] in
            guard let self = self, !self.isQuitting else { return }
            self.edrLock.withLock {
                self.edrDebounceWorkItem = nil
            }
            let ev = self.updateEDRState()
            if ev != 0 {
                self.flagEvents(ev)
            }
        }
        let prev = edrLock.withLock { () -> DispatchWorkItem? in
            let old = edrDebounceWorkItem
            edrDebounceWorkItem = item
            return old
        }
        prev?.cancel()
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.18, execute: item)
    }

    func updateEDRState() -> Int {
        if isQuitting { return 0 }
        let screen = effectiveWindow?.screen ?? getTargetScreen(forFullscreen: false) ?? NSScreen.main
        let maxEDR = Float(screen?.maximumExtendedDynamicRangeColorComponentValue ?? 1.0)
        let maxPotEDR = Float(screen?.maximumPotentialExtendedDynamicRangeColorComponentValue ?? 1.0)
        let maxRefEDR = Float(screen?.maximumReferenceExtendedDynamicRangeColorComponentValue ?? 0.0)
        let canP3 = screen?.canRepresent(.p3) ?? true
        let ev: Int = edrLock.withLock {
            let capsChanged = abs(cachedMaxPotentialEDR - maxPotEDR) > 0.01 ||
                              abs(cachedMaxRefEDR - maxRefEDR) > 0.01 ||
                              cachedCanRepresentP3 != canP3
            let headroomChanged = abs(lastNotifiedMaxEDR - maxEDR) > 0.15
            cachedMaxEDR = maxEDR
            cachedMaxPotentialEDR = maxPotEDR
            cachedMaxRefEDR = maxRefEDR
            cachedCanRepresentP3 = canP3
            if capsChanged || headroomChanged {
                lastNotifiedMaxEDR = maxEDR
            }
            if capsChanged {
                return VO_EVENT_WIN_STATE | VO_EVENT_EXPOSE
            } else if headroomChanged {
                return VO_EVENT_EXPOSE
            }
            return 0
        }
        if ev != 0 {
            log.verbose("EDR state updated: current=\(maxEDR) potential=\(maxPotEDR) ref=\(maxRefEDR)")
        }
        return ev
    }

    func removeAppNotifications() {
        appNotificationObservers.forEach { NotificationCenter.default.removeObserver($0) }
        appNotificationObservers.removeAll()
    }

    func appDidBecomeActive() {
        geometryLock.withLock { cachedFocused = true }
        flagEvents(VO_EVENT_FOCUS)
    }

    func appDidResignActive() {
        input?.cancelScrollPhase()
        geometryLock.withLock { cachedFocused = false }
        flagEvents(VO_EVENT_FOCUS)
    }

    func setAppIcon() {
        if isEmbedded { return }
        if !AppHub.shared.isBundle {
            NSApp.applicationIconImage = AppHub.shared.getIcon()
        }
    }

    func updateCursorVisibility() {
        setCursorVisibility(cursorVisibilityWanted)
    }

    func setCursorVisibility(_ visible: Bool) {
        if isEmbedded { return }
        NSCursor.setHiddenUntilMouseMoves(!visible && (view?.canHideCursor() ?? false))
    }

    func updateICCProfile() {
        log.warning("updateICCProfile not implemented")
    }

    func getScreenBy(id screenID: Int) -> NSScreen? {
        if screenID >= NSScreen.screens.count || screenID < 0 {
            return nil
        }
        return NSScreen.screens[screenID]
    }

    func getScreenBy(name screenName: String?) -> NSScreen? {
        for screen in NSScreen.screens
            where [screen.localizedName, screen.name, screen.uniqueName, screen.serialNumber].contains(screenName) {
            return screen
        }
        return nil
    }

    func getTargetScreen(forFullscreen fs: Bool) -> NSScreen? {
        let screenID = fs ? option.vo.fsscreen_id : option.vo.screen_id
        var name: String?
        if let screenName = fs ? option.vo.fsscreen_name : option.vo.screen_name {
            name = String(cString: screenName)
        }
        return getScreenBy(id: Int(screenID)) ?? getScreenBy(name: name)
    }

    func getCurrentScreen() -> NSScreen? {
        return effectiveWindow?.screen ??
               getTargetScreen(forFullscreen: false) ??
               NSScreen.main
    }

    func getWindowGeometry(forScreen screen: NSScreen,
                           videoOut vo: UnsafeMutablePointer<vo>) -> (NSRect, Bool) {
        let r = screen.convertRectToBacking(screen.frame)
        let targetFrame = option.mac.macos_geometry_calculation == FRAME_VISIBLE
            ? screen.visibleFrame : screen.frame
        let rv = screen.convertRectToBacking(targetFrame)

        var originY = rv.origin.y - r.origin.y
        let originX = rv.origin.x - r.origin.x
        originY = -(originY + rv.size.height)
        var screenRC: mp_rect = mp_rect(x0: Int32(originX),
                                        y0: Int32(originY),
                                        x1: Int32(originX + rv.size.width),
                                        y1: Int32(originY + rv.size.height))

        var geo: vo_win_geometry = vo_win_geometry()
        vo_calc_window_geometry(vo, vo.pointee.opts, &screenRC, &screenRC, Double(screen.backingScaleFactor), false, &geo, nil)
        vo_apply_window_geometry(vo, &geo)

        let height = CGFloat(geo.win.y1 - geo.win.y0)
        let width = CGFloat(geo.win.x1 - geo.win.x0)
        let y = CGFloat(-geo.win.y1)
        let x = CGFloat(geo.win.x0)
        let wr = screen.convertRectFromBacking(NSRect(x: x, y: y, width: width, height: height))
        return (wr, Bool(geo.flags & Int32(VO_WIN_FORCE_POS)))
    }

    func getInitProperties(_ vo: UnsafeMutablePointer<vo>) -> (NSScreen, NSRect, Bool) {
        guard let targetScreen = getTargetScreen(forFullscreen: false) ?? NSScreen.main else {
            log.error("Something went wrong, no Screen was found")
            exit(1)
        }
        let (wr, forcePosition) = getWindowGeometry(forScreen: targetScreen, videoOut: vo)
        return (targetScreen, wr, forcePosition)
    }

    func getActiveApp() -> NSRunningApplication? {
        return NSWorkspace.shared.runningApplications.first(where: { $0.isActive })
    }

    func flagEvents(_ ev: Int) {
        eventsLock.withLock {
            events |= ev
            guard let vo = vo else { return }
            vo_wakeup(vo)
        }
    }

    func checkEvents() -> Int {
        eventsLock.withLock {
            let ev = events
            events = 0
            return ev
        }
    }

    func setAspectTransitionTarget(_ sizePx: NSSize, notifyResize: Bool = false) {
        let w = sizePx.width >= 1 ? Int32(sizePx.width.rounded()) : 0
        let h = sizePx.height >= 1 ? Int32(sizePx.height.rounded()) : 0
        var changed = false
        var voPtr: UnsafeMutablePointer<vo>?
        eventsLock.withLock {
            voPtr = self.vo
            if aspectTransitionTargetPx.0 != w || aspectTransitionTargetPx.1 != h {
                aspectTransitionTargetPx = (w, h)
                changed = true
            }
        }
        guard let vo = voPtr else { return }
        if changed {
            vo_set_aspect_transition_size(vo, w, h)
            if notifyResize {
                flagEvents(VO_EVENT_RESIZE | VO_EVENT_EXPOSE)
            }
        }
    }

    func setFullscreenAnimating(_ animating: Bool) {
        guard let vo = eventsLock.withLock({ self.vo }) else { return }
        vo_set_fs_animating(vo, animating)
        if !animating {
            flagEvents(VO_EVENT_EXPOSE)
        }
    }

    func windowDidMiniaturize() {
        needsInitialDraw = false
    }

    func windowDidBecomeMain() {
        needsInitialDraw = false
    }

    func windowDidEndAnimation() {}
    func windowSetToFullScreen() {}
    func windowSetToWindow() {}
    func windowDidUpdateFrame() {}
    func windowDidChangeScreen() {}
    func windowDidChangeScreenProfile() {}
    func windowDidChangeBackingProperties() {}
    func windowWillStartLiveResize() {}
    func windowDidEndLiveResize() {}
    func windowDidResize() {}
    func windowDidChangeOcclusionState() {}

    @objc func controlTS(_ vo: UnsafeMutablePointer<vo>,
                         request: UInt32,
                         data: UnsafeMutableRawPointer?,
                         result: UnsafeMutablePointer<Int32>) -> Bool {
        switch mp_voctrl(request) {
        case VOCTRL_GET_WINDOW_ID:
            guard let data = data else {
                result.pointee = VO_ERROR
                return true
            }
            let wid = geometryLock.withLock { cachedWindowID }
            if wid == 0 {
                result.pointee = VO_NOTAVAIL
                return true
            }
            data.assumingMemoryBound(to: Int64.self).pointee = wid
            result.pointee = VO_TRUE
            return true
        case VOCTRL_GET_HIDPI_SCALE:
            guard let data = data else {
                result.pointee = VO_ERROR
                return true
            }
            let factor = geometryLock.withLock { cachedBackingScale }
            data.assumingMemoryBound(to: CDouble.self).pointee = Double(factor)
            result.pointee = VO_TRUE
            return true
        case VOCTRL_GET_AMBIENT_LUX:
            guard let data = data else {
                result.pointee = VO_ERROR
                return true
            }
            if let luxVal = geometryLock.withLock({ cachedAmbientLux }) {
                data.assumingMemoryBound(to: CDouble.self).pointee = luxVal
                result.pointee = VO_TRUE
            } else {
                result.pointee = VO_NOTIMPL
            }
            return true
        case VOCTRL_GET_UNFS_WINDOW_SIZE:
            guard let data = data else {
                result.pointee = VO_ERROR
                return true
            }
            let sizeData = data.assumingMemoryBound(to: Int32.self)
            let size = UnsafeMutableBufferPointer(start: sizeData, count: 2)
            let hidpi = vo_is_hidpi_window_scale(vo)
            let sz = geometryLock.withLock {
                hidpi ? cachedUnfsPointSize : cachedUnfsPixelSize
            }
            size[0] = Int32(sz.width.rounded())
            size[1] = Int32(sz.height.rounded())
            result.pointee = VO_TRUE
            return true
        case VOCTRL_GET_DISPLAY_NAMES:
            guard let data = data else {
                result.pointee = VO_ERROR
                return true
            }
            let dnames = data.assumingMemoryBound(to: UnsafeMutablePointer<UnsafeMutablePointer<Int8>?>?.self)
            var array: UnsafeMutablePointer<UnsafeMutablePointer<Int8>?>?
            var count: Int32 = 0
            let displayName = geometryLock.withLock { cachedDisplayName }
            app_bridge_tarray_append(nil, &array, &count, ta_xstrdup(nil, displayName))
            app_bridge_tarray_append(nil, &array, &count, nil)
            dnames.pointee = array
            result.pointee = VO_TRUE
            return true
        case VOCTRL_GET_DISPLAY_RES:
            guard let data = data else {
                result.pointee = VO_ERROR
                return true
            }
            let res = geometryLock.withLock { cachedDisplayPixelSize }
            guard res.width >= 1 && res.height >= 1 else {
                result.pointee = VO_NOTAVAIL
                return true
            }
            let sizeData = data.assumingMemoryBound(to: Int32.self)
            let size = UnsafeMutableBufferPointer(start: sizeData, count: 2)
            size[0] = Int32(res.width.rounded())
            size[1] = Int32(res.height.rounded())
            result.pointee = VO_TRUE
            return true
        case VOCTRL_GET_FOCUSED:
            guard let data = data else {
                result.pointee = VO_ERROR
                return true
            }
            let focused = geometryLock.withLock { cachedFocused }
            data.assumingMemoryBound(to: CBool.self).pointee = focused
            result.pointee = VO_TRUE
            return true
        default:
            return false
        }
    }

    @objc func control(_ vo: UnsafeMutablePointer<vo>,
                       events: UnsafeMutablePointer<Int32>,
                       request: UInt32,
                       data: UnsafeMutableRawPointer?) -> Int32 {
        var tsResult: Int32 = VO_NOTIMPL
        if controlTS(vo, request: request, data: data, result: &tsResult) {
            return tsResult
        }
        switch mp_voctrl(request) {
        case VOCTRL_CHECK_EVENTS:
            events.pointee |= Int32(checkEvents())
            return VO_TRUE
        case VOCTRL_VO_OPTS_CHANGED:
            var opt: UnsafeMutableRawPointer?
            while option.nextChangedOption(property: &opt) {
                if isEmbedded { continue }
                switch opt {
                case TypeHelper.toPointer(&option.voPtr.pointee.border):
                    DispatchQueue.main.async {
                        self.window?.border = Bool(self.option.vo.border)
                    }
                case TypeHelper.toPointer(&option.voPtr.pointee.fullscreen):
                    DispatchQueue.main.async {
                        self.window?.toggleFullScreen(nil)
                    }
                case TypeHelper.toPointer(&option.voPtr.pointee.ontop),
                     TypeHelper.toPointer(&option.voPtr.pointee.ontop_level):
                    DispatchQueue.main.async {
                        self.window?.setOnTop(Bool(self.option.vo.ontop), Int(self.option.vo.ontop_level))
                    }
                case TypeHelper.toPointer(&option.voPtr.pointee.all_workspaces):
                    DispatchQueue.main.async {
                        self.window?.setOnAllWorkspaces(Bool(self.option.vo.all_workspaces))
                    }
                case TypeHelper.toPointer(&option.voPtr.pointee.keepaspect_window):
                    DispatchQueue.main.async {
                        self.window?.keepAspect = Bool(self.option.vo.keepaspect_window)
                    }
                case TypeHelper.toPointer(&option.voPtr.pointee.window_minimized):
                    DispatchQueue.main.async {
                        self.window?.setMinimized(Bool(self.option.vo.window_minimized))
                    }
                case TypeHelper.toPointer(&option.voPtr.pointee.window_maximized):
                    DispatchQueue.main.async {
                        self.window?.setMaximized(Bool(self.option.vo.window_maximized))
                    }
                case TypeHelper.toPointer(&option.voPtr.pointee.cursor_passthrough):
                    DispatchQueue.main.async {
                        self.window?.ignoresMouseEvents = self.option.vo.cursor_passthrough
                    }
                case TypeHelper.toPointer(&option.voPtr.pointee.geometry),
                     TypeHelper.toPointer(&option.voPtr.pointee.autofit),
                     TypeHelper.toPointer(&option.voPtr.pointee.autofit_smaller),
                     TypeHelper.toPointer(&option.voPtr.pointee.autofit_larger):
                    DispatchQueue.main.async {
                        let (_, wr, forcePosition) = self.getInitProperties(vo)
                        forcePosition ? self.window?.updateFrame(wr) : self.window?.updateSize(wr.size)
                    }
                default:
                    break
                }
            }
            return VO_TRUE
        case VOCTRL_GET_DISPLAY_FPS:
            let fps = data!.assumingMemoryBound(to: CDouble.self)
            fps.pointee = currentFps()
            return VO_TRUE
        case VOCTRL_RESTORE_SCREENSAVER:
            enableDisplaySleep()
            return VO_TRUE
        case VOCTRL_KILL_SCREENSAVER:
            disableDisplaySleep()
            return VO_TRUE
        case VOCTRL_SET_CURSOR_VISIBILITY:
            if isEmbedded { return VO_TRUE }
            let cursorVisibility = data!.assumingMemoryBound(to: CBool.self)
            cursorVisibilityWanted = cursorVisibility.pointee
            DispatchQueue.main.async {
                self.setCursorVisibility(self.cursorVisibilityWanted)
            }
            return VO_TRUE
        case VOCTRL_GET_ICC_PROFILE:
            guard var iccData = geometryLock.withLock({ cachedScreenICCData }) else {
                return VO_TRUE
            }
            let icc = data!.assumingMemoryBound(to: bstr.self)
            iccData.withUnsafeMutableBytes { (ptr: UnsafeMutableRawBufferPointer) in
                guard let baseAddress = ptr.baseAddress, ptr.count > 0 else { return }
                let u8Ptr = baseAddress.assumingMemoryBound(to: UInt8.self)
                icc.pointee = bstrdup(nil, bstr(start: u8Ptr, len: ptr.count))
            }
            return VO_TRUE
        case VOCTRL_SET_UNFS_WINDOW_SIZE:
            if isEmbedded { return VO_TRUE }
            let sizeData = data!.assumingMemoryBound(to: Int32.self)
            let size = UnsafeBufferPointer(start: sizeData, count: 2)
            var rect = NSRect(x: 0, y: 0, width: CGFloat(size[0]), height: CGFloat(size[1]))
            DispatchQueue.main.async {
                if let screen = self.window?.currentScreen, !Bool(self.option.vo.hidpi_window_scale) {
                    rect = screen.convertRectFromBacking(rect)
                }
                self.window?.updateSize(rect.size)
            }
            return VO_TRUE
        case VOCTRL_UPDATE_WINDOW_TITLE:
            if isEmbedded { return VO_TRUE }
            let title = String(cString: data!.assumingMemoryBound(to: CChar.self))
            DispatchQueue.main.async {
                self.title = title
            }
            return VO_TRUE
        case VOCTRL_BEGIN_DRAGGING:
            if isEmbedded { return VO_TRUE }
            self.window?.startDragging()
            return VO_TRUE
        case VOCTRL_SHOW_MENU:
            if isEmbedded { return VO_TRUE }
            menuContext.show()
            return VO_TRUE
        case VOCTRL_UPDATE_MENU:
            if isEmbedded { return VO_TRUE }
            menuContext.update(TypeHelper.nodeToArray(TypeHelper.toNode(data!)))
            return VO_TRUE
        default:
            return VO_NOTIMPL
        }
    }

    let macOptsWakeupCallback: OptionHelper.WakeupCallback = { ( ctx ) in
        let com = unsafeBitCast(ctx, to: Common.self)
        DispatchQueue.main.async { [weak com] in
            com?.macOptsUpdate()
        }
    }

    func macOptsUpdate() {
        guard !isQuitting, eventsLock.withLock({ self.vo != nil }) else { return }
        var opt: UnsafeMutableRawPointer?
        while option.nextChangedMacOption(property: &opt) {
            if isEmbedded {
                if opt == TypeHelper.toPointer(&option.macPtr.pointee.cocoa_cb_output_csp) {
                    updateICCProfile()
                }
                continue
            }
            switch opt {
            case TypeHelper.toPointer(&option.macPtr.pointee.macos_title_bar_appearance):
                titleBar?.set(appearance: option.mac.macos_title_bar_appearance)
            case TypeHelper.toPointer(&option.macPtr.pointee.macos_title_bar_material):
                titleBar?.set(material: option.mac.macos_title_bar_material)
            case TypeHelper.toPointer(&option.macPtr.pointee.macos_title_bar_color):
                titleBar?.set(color: option.mac.macos_title_bar_color)
            case TypeHelper.toPointer(&option.macPtr.pointee.cocoa_cb_output_csp):
                updateICCProfile()
            default:
                break
            }
        }
    }
}

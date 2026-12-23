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

    @objc var window: Window?
    var view: View?
    var titleBar: TitleBar?
    lazy var menuContext = MenuContext(common: self)

    var link: CVDisplayLink?

    let eventsLock = NSLock()
    var vo: UnsafeMutablePointer<vo>?
    var events: Int = 0
    var pendingGeometryOnLoad: Bool = false
    var aspectTransitionTargetPx: (Int32, Int32) = (0, 0)

    var lightSensor: io_connect_t = 0
    var lastLmu: Double = 0
    var lightSensorIOPort: IONotificationPortRef?

    var displaySleepAssertion: IOPMAssertionID = IOPMAssertionID(0)

    var appNotificationObservers: [NSObjectProtocol] = []

    var cursorVisibilityWanted: Bool = true
    var cursorHiddenBySelf: Bool = false
    var cursorWatchdogTimer: Timer?
    var needsInitialDraw: Bool = true

    // window size requested via VOCTRL_SET_UNFS_WINDOW_SIZE that wasn't applied on the main thread
    // yet. returned by VOCTRL_GET_UNFS_WINDOW_SIZE, so relative changes (eg 'add
    // current-window-scale' of the pinch gesture) in quick succession don't build on a stale size
    // and get lost. this happens when the core and VO are busy during playback.
    let pendingUnfsSizeLock = NSLock()
    var pendingUnfsSize: (Int32, Int32)?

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
    var cachedAmbientLux: Double? = nil
    var videoDisplayPixelSize: NSSize = .zero
    var isForceWindow: Bool = false
    var nominalDisplayFps: Double = 120.0

    func clearPendingUnfsSize() {
        pendingUnfsSizeLock.withLock { pendingUnfsSize = nil }
    }

    @discardableResult
    func updateVideoDisplaySize(_ vo: UnsafeMutablePointer<vo>) -> (wasForceWindow: Bool, isForceWindow: Bool) {
        var vidW: Int32 = 0
        var vidH: Int32 = 0
        var newForceWindow = false
        pthread_mutex_lock(&vo.pointee.params_mutex)
        if let paramsPtr = vo.pointee.params {
            newForceWindow = paramsPtr.pointee.force_window
            if !newForceWindow {
                mp_image_params_get_dsize(paramsPtr, &vidW, &vidH)
                if paramsPtr.pointee.rotate % 180 == 90,
                   let drv = vo.pointee.driver,
                   (drv.pointee.caps & Int32(VO_CAP_ROTATE90)) != 0
                {
                    swap(&vidW, &vidH)
                }
            }
        }
        pthread_mutex_unlock(&vo.pointee.params_mutex)

        if newForceWindow {
            let prev = geometryLock.withLock { () -> Bool in
                let old = isForceWindow
                isForceWindow = true
                videoDisplayPixelSize = .zero
                return old
            }
            return (prev, true)
        }

        if vidW < 1 || vidH < 1 {
            vidW = vo.pointee.dwidth
            vidH = vo.pointee.dheight
        }
        guard vidW > 0, vidH > 0 else {
            let prev = geometryLock.withLock { () -> Bool in
                let old = isForceWindow
                isForceWindow = false
                return old
            }
            return (prev, false)
        }

        var w = Double(vidW)
        var h = Double(vidH)
        let mpar = Double(vo.pointee.monitor_par)
        if mpar > 0 {
            if mpar < 1 {
                h = min(max(h / mpar, 1), 16000)
            } else {
                w = min(max(w * mpar, 1), 16000)
            }
        }
        let prev = geometryLock.withLock { () -> Bool in
            let old = isForceWindow
            isForceWindow = false
            videoDisplayPixelSize = NSSize(width: w, height: h)
            return old
        }
        return (prev, false)
    }

    func updateCachedWindowGeometry() {
        guard Thread.isMainThread else { return }
        let screen = window?.screen ?? window?.currentScreen ??
                     getTargetScreen(forFullscreen: false) ?? NSScreen.main
        let scale = max(window?.backingScaleFactor ?? screen?.backingScaleFactor ?? 1.0, 1.0)
        let displayPx = screen.map { $0.convertRectToBacking($0.frame).size } ?? .zero
        let displayName = screen?.uniqueName ?? "Unknown"
        let displayID = screen?.displayID ?? 0
        let active = NSApp.isActive
        var screenMaxFps: Double = 0
        if #available(macOS 12.0, *), let maxFps = screen?.maximumFramesPerSecond, maxFps > 0 {
            screenMaxFps = Double(maxFps)
        }
        if let window = self.window {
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
                if screenMaxFps > 0 {
                    nominalDisplayFps = screenMaxFps
                }
            }
        }
    }

    func refreshNominalDisplayFps() {
        var fps: Double = 0
        if #available(macOS 12.0, *), Thread.isMainThread,
           let sFps = window?.screen?.maximumFramesPerSecond, sFps > 0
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

    func videoDisplaySizePoints(fallback: NSSize) -> NSSize {
        let (vidPx, scale) = geometryLock.withLock { (videoDisplayPixelSize, cachedBackingScale) }
        guard vidPx.width > 0, vidPx.height > 0 else { return fallback }
        let divisor: CGFloat = Bool(option.vo.hidpi_window_scale) ? 1.0 : max(scale, 1.0)
        return NSSize(width: vidPx.width / divisor, height: vidPx.height / divisor)
    }

    let edrLock = NSLock()
    var cachedMaxEDR: Float = 1.0
    var lastNotifiedMaxEDR: Float = 1.0
    var cachedMaxPotentialEDR: Float = 1.0
    var cachedMaxRefEDR: Float = 0.0
    var cachedCanRepresentP3: Bool = true
    var edrDebounceWorkItem: DispatchWorkItem?
    var isQuitting: Bool = false

    var title: String = "MPV" {
        didSet { if let window = window { window.title = title } }
    }

    init(_ option: OptionHelper, _ log: LogHelper) {
        self.option = option
        self.log = log
    }

    func initMisc(_ vo: UnsafeMutablePointer<vo>) {
        startDisplayLink(vo)
        initLightSensor()
        addDisplayReconfigureObserver()
        addAppNotifications()
        updateCachedWindowGeometry()
        option.setMacOptionCallback(macOptsWakeupCallback, context: self)
    }

    func initApp() {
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
            if option.vo.focus_on >= 1 {
                window.makeKeyAndOrderFront(nil)
            } else {
                window.orderFront(nil)
            }
        }

        NSApp.activate(ignoringOtherApps: option.vo.focus_on >= 1)

        // workaround for macOS 10.15 to refocus the previous App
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

    func prepareForQuit() {
        if isQuitting { return }
        isQuitting = true
        stopCursorWatchdog()
        cancelEDRDebounce()
        setCursorVisibility(true)
        enableDisplaySleep()
        if let win = window {
            if win.isAnimating {
                win.endAnimation()
            }
            if !win.styleMask.contains(.fullScreen) {
                NSApp.presentationOptions = []
                win.orderOut(nil)
            }
        }
    }

    func uninitCommon() {
        eventsLock.withLock { self.vo = nil }
        geometryLock.withLock { cachedWindowID = 0 }
        stopCursorWatchdog()
        cancelEDRDebounce()
        setCursorVisibility(true)
        stopDisplaylink()
        uninitLightSensor()
        removeDisplayReconfigureObserver()
        removeAppNotifications()
        enableDisplaySleep()
        window?.orderOut(nil)

        titleBar?.removeFromSuperview()
        view?.removeFromSuperview()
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

        guard let screen = getTargetScreen(forFullscreen: false) ?? NSScreen.main,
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
        guard let screen = window?.screen, let link = self.link else {
            log.warning("Couldn't update DisplayLink, no Screen or DisplayLink available")
            return
        }

        CVDisplayLinkSetCurrentCGDisplay(link, screen.displayID)
        refreshNominalDisplayFps()
        queue.asyncAfter(deadline: DispatchTime.now() + 0.1) {
            self.flagEvents(VO_EVENT_WIN_STATE)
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
        IOPMAssertionRelease(displaySleepAssertion)
        displaySleepAssertion = IOPMAssertionID(0)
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
        // the polynomial approximation for apple lmu value -> lux was empirically
        // derived by firefox developers (Apple provides no documentation).
        // https://bugzilla.mozilla.org/show_bug.cgi?id=793728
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

        var outputs: UInt32 = 2
        var values: [UInt64] = [0, 0]

        var kr = IOConnectCallMethod(com.lightSensor, 0, nil, 0, nil, 0, &values, &outputs, nil, nil)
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
        var n = io_object_t()
        IOServiceAddInterestNotification(lightSensorIOPort, srv, kIOGeneralInterest, lightSensorCallback,
                                         TypeHelper.bridge(obj: self), &n)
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
        if lightSensorIOPort != nil {
            IONotificationPortDestroy(lightSensorIOPort)
            IOObjectRelease(lightSensor)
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
        appNotificationObservers.append(NotificationCenter.default.addObserver(
            forName: NSApplication.didBecomeActiveNotification,
            object: nil,
            queue: .main,
            using: { [weak self] (_) in self?.appDidBecomeActive() }
        ))
        appNotificationObservers.append(NotificationCenter.default.addObserver(
            forName: NSApplication.didResignActiveNotification,
            object: nil,
            queue: .main,
            using: { [weak self] (_) in self?.appDidResignActive() }
        ))
        appNotificationObservers.append(NotificationCenter.default.addObserver(
            forName: NSApplication.didChangeScreenParametersNotification,
            object: nil,
            queue: .main,
            using: { [weak self] (_) in
                self?.handleScreenParametersChanged()
            }
        ))
        appNotificationObservers.append(NotificationCenter.default.addObserver(
            forName: NSMenu.didEndTrackingNotification,
            object: nil,
            queue: .main,
            using: { [weak self] (_) in
                guard let self = self, !self.isQuitting, NSApp.isActive else { return }
                self.updateCursorVisibility()
            }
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
        let screen = window?.screen ?? getTargetScreen(forFullscreen: false) ?? NSScreen.main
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
        let screen = window?.screen ?? getTargetScreen(forFullscreen: false) ?? NSScreen.main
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
        view?.syncMousePositionSilent()
        updateCursorVisibility()
    }

    func appDidResignActive() {
        input?.cancelScrollPhase()
        geometryLock.withLock { cachedFocused = false }
        flagEvents(VO_EVENT_FOCUS)
        stopCursorWatchdog()
        setCursorVisibility(true)
    }

    func setAppIcon() {
        AppHub.shared.applyAppIcon(option.mac.macos_app_icon, force: true)
    }

    func stopCursorWatchdog() {
        cursorWatchdogTimer?.invalidate()
        cursorWatchdogTimer = nil
    }

    private func updateCursorWatchdog() {
        if isQuitting || cursorVisibilityWanted || !NSApp.isActive {
            stopCursorWatchdog()
            return
        }
        guard cursorWatchdogTimer == nil else { return }
        let timer = Timer(timeInterval: 1.0, repeats: true) { [weak self] _ in
            guard let self = self else { return }
            if self.isQuitting || self.cursorVisibilityWanted || !NSApp.isActive {
                self.stopCursorWatchdog()
                return
            }
            guard let view = self.view else { return }
            if CACurrentMediaTime() - view.lastMouseActivityTime < 0.65 {
                return
            }
            if view.canHideCursor() {
                NSCursor.setHiddenUntilMouseMoves(true)
                self.cursorHiddenBySelf = true
            }
        }
        timer.tolerance = 0.25
        RunLoop.main.add(timer, forMode: .common)
        cursorWatchdogTimer = timer
    }

    func updateCursorVisibility() {
        setCursorVisibility(cursorVisibilityWanted)
    }

    func setCursorVisibility(_ visible: Bool) {
        let shouldHide = !isQuitting && !visible && (view?.canHideCursor() ?? false)
        if shouldHide {
            NSCursor.setHiddenUntilMouseMoves(true)
            cursorHiddenBySelf = true
        } else if cursorHiddenBySelf {
            NSCursor.setHiddenUntilMouseMoves(false)
            cursorHiddenBySelf = false
        }
        updateCursorWatchdog()
    }

    func updateICCProfile() {
        log.warning("updateICCProfile not implemented")
    }

    func getScreenBy(id screenID: Int) -> NSScreen? {
        if screenID >= NSScreen.screens.count {
            log.info("Screen ID \(screenID) does not exist, falling back to current device")
            return nil
        } else if screenID < 0 {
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
         return window != nil ? window?.screen :
                                    getTargetScreen(forFullscreen: false) ??
                                    NSScreen.main
    }

    func getWindowGeometry(forScreen screen: NSScreen,
                           videoOut vo: UnsafeMutablePointer<vo>,
                           applyToVO: Bool = true) -> (NSRect, Bool) {
        let r = screen.convertRectToBacking(screen.frame)
        let targetFrame = option.mac.macos_geometry_calculation == FRAME_VISIBLE
            ? screen.visibleFrame : screen.frame
        let rv = screen.convertRectToBacking(targetFrame)

        // convert origin to be relative to target screen
        var originY = rv.origin.y - r.origin.y
        let originX = rv.origin.x - r.origin.x
        // flip the y origin, mp_rect expects the origin at the top-left
        // macOS' windowing system operates from the bottom-left
        originY = -(originY + rv.size.height)
        var screenRC: mp_rect = mp_rect(x0: Int32(originX),
                                        y0: Int32(originY),
                                        x1: Int32(originX + rv.size.width),
                                        y1: Int32(originY + rv.size.height))

        var geo: vo_win_geometry = vo_win_geometry()
        vo_calc_window_geometry(vo, vo.pointee.opts, &screenRC, &screenRC, Double(screen.backingScaleFactor), false, &geo, nil)
        if applyToVO {
            vo_apply_window_geometry(vo, &geo)
        } else {
            vo.pointee.monitor_par = Float(geo.monitor_par)
        }

        let height = CGFloat(geo.win.y1 - geo.win.y0)
        let width = CGFloat(geo.win.x1 - geo.win.x0)
        // flip the y origin again
        let y = CGFloat(-geo.win.y1)
        let x = CGFloat(geo.win.x0)
        let wr = screen.convertRectFromBacking(NSRect(x: x, y: y, width: width, height: height))
        return (wr, Bool(geo.flags & Int32(VO_WIN_FORCE_POS)))
    }

    func getInitProperties(_ vo: UnsafeMutablePointer<vo>, applyToVO: Bool = true) -> (NSScreen, NSRect, Bool) {
        guard let targetScreen = getTargetScreen(forFullscreen: false) ?? NSScreen.main else {
            log.error("Something went wrong, no Screen was found")
            exit(1)
        }

        let (wr, forcePosition) = getWindowGeometry(forScreen: targetScreen, videoOut: vo, applyToVO: applyToVO)

        return (targetScreen, wr, forcePosition)
    }

    func markPendingGeometryOnLoad() {
        eventsLock.withLock { pendingGeometryOnLoad = true }
    }

    func takePendingGeometryOnLoad() -> Bool {
        return eventsLock.withLock {
            let was = pendingGeometryOnLoad
            pendingGeometryOnLoad = false
            return was
        }
    }

    func hasPendingGeometryOnLoad() -> Bool {
        return eventsLock.withLock { pendingGeometryOnLoad }
    }

    // call before initApp, because on macOS +10.15 it changes the active App
    func getActiveApp() -> NSRunningApplication? {
        return NSWorkspace.shared.runningApplications.first(where: {$0.isActive})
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
    var hasMainThreadLiveResizeDisplayLink: Bool { return false }
    func setLiveResizeContentsGravity(_ gravity: CALayerContentsGravity) {}
    func setWaitingForTransitionFrame(_ waiting: Bool) {}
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
    func setSuppressExternalOSD(_ suppress: Bool) {
        guard let vo = eventsLock.withLock({ self.vo }) else { return }
        vo_set_suppress_external_osd(vo, suppress)
    }
    func setFullscreenAnimating(_ animating: Bool) {
        guard let vo = eventsLock.withLock({ self.vo }) else { return }
        vo_set_fs_animating(vo, animating)
    }
    func hasVisibleExternalOSD() -> Bool {
        guard let vo = eventsLock.withLock({ self.vo }) else { return false }
        return vo_has_visible_external_osd(vo)
    }
    func flushCleanFrameBeforeResize(_ action: @escaping () -> Void) {
        action()
    }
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
            if let pending = pendingUnfsSizeLock.withLock({ pendingUnfsSize }) {
                size[0] = pending.0
                size[1] = pending.1
                result.pointee = VO_TRUE
                return true
            }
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
                log.warning("No Screen available to retrieve frame")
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
            if hasPendingGeometryOnLoad() && !vo_is_file_loading(vo) {
                if takePendingGeometryOnLoad() {
                    DispatchQueue.main.sync {
                        guard !self.isQuitting,
                              let window = self.window else { return }
                        let (screen, wr, forcePosition) = self.getInitProperties(vo, applyToVO: false)
                        let inIdle = self.geometryLock.withLock { self.isForceWindow }
                        if !inIdle && Bool(self.option.vo.keepaspect) && !window.isInFullscreen {
                            window.setGeometryReferenceBox(wr.size)
                            let forcedCenter: NSPoint? = forcePosition ? {
                                let absWr = window.absolutePosition(for: wr, screen: screen)
                                return NSPoint(x: absWr.midX, y: absWr.midY)
                            }() : nil
                            window.startAutoAspectTransition(
                                fromIdle: false,
                                suggestedSize: wr.size,
                                forcedCenter: forcedCenter,
                                screen: screen,
                                waitForFirstFrame: false
                            )
                        } else {
                            window.startAutoGeometryTransition(
                                rect: wr,
                                screen: screen,
                                forcePosition: forcePosition,
                                updateReferenceBox: !inIdle,
                                leadIn: 0.0,
                                notifyUI: !inIdle,
                                waitForFirstFrame: false
                            )
                        }
                    }
                }
            }
            return VO_TRUE
        case VOCTRL_VO_OPTS_CHANGED:
            var opt: UnsafeMutableRawPointer?
            var geometryChanged = false
            while option.nextChangedOption(property: &opt) {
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
                    geometryChanged = true
                default:
                    break
                }
            }
            if geometryChanged {
                if vo_is_file_loading(vo) {
                    markPendingGeometryOnLoad()
                } else {
                    DispatchQueue.main.sync {
                        guard !self.isQuitting,
                              let window = self.window else { return }
                        let (screen, wr, forcePosition) = self.getInitProperties(vo, applyToVO: false)
                        window.startAutoGeometryTransition(
                            rect: wr,
                            screen: screen,
                            forcePosition: forcePosition,
                            updateReferenceBox: true,
                            leadIn: 0.0,
                            notifyUI: true,
                            waitForFirstFrame: false
                        )
                    }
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
            let visible = data!.assumingMemoryBound(to: CBool.self).pointee
            DispatchQueue.main.async {
                guard !self.isQuitting else { return }
                self.cursorVisibilityWanted = visible
                self.setCursorVisibility(visible)
            }
            return VO_TRUE
        case VOCTRL_GET_ICC_PROFILE:
            let screen = getCurrentScreen()
            guard var iccData = screen?.colorSpace?.iccProfileData else {
                log.warning("No Screen available to retrieve ICC profile")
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
            let sizeData = data!.assumingMemoryBound(to: Int32.self)
            let size = UnsafeBufferPointer(start: sizeData, count: 2)
            let requested = (size[0], size[1])

            pendingUnfsSizeLock.withLock { pendingUnfsSize = requested }
            var rect = NSRect(x: 0, y: 0, width: CGFloat(requested.0), height: CGFloat(requested.1))
            DispatchQueue.main.async { [weak self] in
                guard let self = self else { return }
                guard let win = self.window else {
                    self.pendingUnfsSizeLock.withLock {
                        if let pending = self.pendingUnfsSize, pending == requested {
                            self.pendingUnfsSize = nil
                        }
                    }
                    return
                }
                if !win.pinchGestureActive {
                    win.cancelPinchSession()
                    win.resetVideoReferenceBox()
                }
                if let screen = win.currentScreen, !Bool(self.option.vo.hidpi_window_scale) {
                    rect = screen.convertRectFromBacking(rect)
                }
                let targetSize = rect.size
                if !win.pinchGestureActive {
                    win.beginResizeSuppression(reason: "external")
                    self.flushCleanFrameBeforeResize { [weak self, weak win] in
                        guard let self = self, let win = win else { return }
                        if !self.isQuitting {
                            win.updateSize(targetSize)
                            win.noteExternalResizeActivity()
                        } else {
                            win.endResizeSuppression(reason: "external")
                        }
                        self.pendingUnfsSizeLock.withLock {
                            if let pending = self.pendingUnfsSize, pending == requested {
                                self.pendingUnfsSize = nil
                            }
                        }
                    }
                } else {
                    win.updateSize(targetSize)
                    // clear only if no newer size was requested in the meantime
                    self.pendingUnfsSizeLock.withLock {
                        if let pending = self.pendingUnfsSize, pending == requested {
                            self.pendingUnfsSize = nil
                        }
                    }
                }
            }
            return VO_TRUE
        case VOCTRL_UPDATE_WINDOW_TITLE:
            let title = String(cString: data!.assumingMemoryBound(to: CChar.self))
            DispatchQueue.main.async {
                self.title = title
            }
            return VO_TRUE
        case VOCTRL_BEGIN_DRAGGING:
            self.window?.startDragging()
            return VO_TRUE
        case VOCTRL_SHOW_MENU:
            menuContext.show()
            return VO_TRUE
        case VOCTRL_UPDATE_MENU:
            menuContext.update(TypeHelper.nodeToArray(TypeHelper.toNode(data!)))
            return VO_TRUE
        default:
            return VO_NOTIMPL
        }
    }

    let macOptsWakeupCallback: OptionHelper.WakeupCallback = { ( ctx ) in
        let com = unsafeBitCast(ctx, to: Common.self)
        DispatchQueue.main.async {
            com.macOptsUpdate()
        }
    }

    func macOptsUpdate() {
        var opt: UnsafeMutableRawPointer?
        while option.nextChangedMacOption(property: &opt) {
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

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
import QuartzCore

private final class LiveResizeLinkTarget: NSObject {
    weak var common: MacCommon?
    @objc func tick(_ sender: AnyObject) {
        common?.liveResizeDisplayLinkTick()
    }
}

private final class MacEmbedSlot {
    weak var macCommon: MacCommon?
    var onLiveResizeTick: mpv_mac_embed_cb?
    var onTransitionFirstFrame: mpv_mac_embed_cb?
    var onVideoReconfig: mpv_mac_embed_cb?
    var callbackCtx: UnsafeMutableRawPointer?
    var initialHidden: Bool = false
}

@objc final class MacEmbedRegistry: NSObject {
    private static let lock = NSLock()
    private static var slots: [UInt: MacEmbedSlot] = [:]

    private static func slotLocked(for hostKey: UInt) -> MacEmbedSlot {
        if let existing = slots[hostKey] { return existing }
        let created = MacEmbedSlot()
        slots[hostKey] = created
        return created
    }

    fileprivate static func register(_ common: MacCommon, for hostKey: UInt) -> (hidden: Bool, onTick: mpv_mac_embed_cb?, onFirstFrame: mpv_mac_embed_cb?, onReconfig: mpv_mac_embed_cb?, ctx: UnsafeMutableRawPointer?) {
        return lock.withLock {
            let s = slotLocked(for: hostKey)
            s.macCommon = common
            return (s.initialHidden, s.onLiveResizeTick, s.onTransitionFirstFrame, s.onVideoReconfig, s.callbackCtx)
        }
    }

    fileprivate static func unregister(_ common: MacCommon, for hostKey: UInt) {
        lock.withLock {
            if let s = slots[hostKey], s.macCommon === common {
                s.macCommon = nil
                if s.onLiveResizeTick == nil && s.onTransitionFirstFrame == nil && s.onVideoReconfig == nil {
                    slots.removeValue(forKey: hostKey)
                }
            }
        }
    }

    fileprivate static func lookup(_ hostKey: UInt) -> MacCommon? {
        return lock.withLock { slots[hostKey]?.macCommon }
    }

    private static func gravityFromInt(_ g: Int32) -> CALayerContentsGravity {
        switch g {
        case Int32(MPV_MAC_GRAVITY_ASPECT_FILL.rawValue): return .resizeAspectFill
        case Int32(MPV_MAC_GRAVITY_CENTER.rawValue): return .center
        default: return .resizeAspect
        }
    }

    @objc static func beginLiveResize(host: UInt, gravity: Int32) {
        guard let mac = lookup(host) else { return }
        let grav = gravityFromInt(gravity)
        let block = {
            mac.layer?.liveResizeGravity = grav
            mac.windowWillStartLiveResize()
        }
        if Thread.isMainThread { block() } else { DispatchQueue.main.async(execute: block) }
    }

    @objc static func endLiveResize(host: UInt) {
        guard let mac = lookup(host) else { return }
        let block = { mac.windowDidEndLiveResize() }
        if Thread.isMainThread { block() } else { DispatchQueue.main.async(execute: block) }
    }

    @objc static func setLiveResizeGravity(host: UInt, gravity: Int32) {
        guard let mac = lookup(host) else { return }
        let grav = gravityFromInt(gravity)
        let block: () -> Void = { mac.layer?.liveResizeGravity = grav }
        if Thread.isMainThread { block() } else { DispatchQueue.main.async(execute: block) }
    }

    @objc static func setAspectTransitionSize(host: UInt, width: Int32, height: Int32, notifyResize: Bool) {
        guard let mac = lookup(host) else { return }
        mac.setAspectTransitionTarget(NSSize(width: CGFloat(width), height: CGFloat(height)),
                                      notifyResize: notifyResize)
    }

    @objc static func setWaitingForTransitionFrame(host: UInt, waiting: Bool) {
        guard let mac = lookup(host) else { return }
        mac.setWaitingForTransitionFrame(waiting)
    }

    @objc static func setFsAnimating(host: UInt, animating: Bool) {
        guard let mac = lookup(host) else { return }
        mac.setFullscreenAnimating(animating)
    }

    @objc static func setVisibility(host: UInt, visible: Bool) {
        let mac: MacCommon? = lock.withLock {
            let s = slotLocked(for: host)
            s.initialHidden = !visible
            return s.macCommon
        }
        guard let mac = mac else { return }
        let block = { mac.setEmbeddedHostVisible(visible) }
        if Thread.isMainThread { block() } else { DispatchQueue.main.async(execute: block) }
    }

    @objc static func hostWindowChanged(host: UInt) {
        guard let mac = lookup(host) else { return }
        let block = { mac.handleEmbeddedHostWindowChanged() }
        if Thread.isMainThread { block() } else { DispatchQueue.main.async(execute: block) }
    }

    @objc static func prepareDetach(host: UInt) {
        let mac: MacCommon? = lock.withLock {
            let m = slots[host]?.macCommon
            slots.removeValue(forKey: host)
            return m
        }
        guard let mac = mac else { return }
        let block = { mac.prepareEmbeddedDetachOnMain() }
        if Thread.isMainThread { block() } else { DispatchQueue.main.sync(execute: block) }
    }

    @objc static func setCallbacks(host: UInt,
                                   onLiveResizeTick: mpv_mac_embed_cb?,
                                   onTransitionFirstFrame: mpv_mac_embed_cb?,
                                   onVideoReconfig: mpv_mac_embed_cb?,
                                   ctx: UnsafeMutableRawPointer?) {
        let mac: MacCommon? = lock.withLock {
            let s = slotLocked(for: host)
            s.onLiveResizeTick = onLiveResizeTick
            s.onTransitionFirstFrame = onTransitionFirstFrame
            s.onVideoReconfig = onVideoReconfig
            s.callbackCtx = ctx
            return s.macCommon
        }
        mac?.updateEmbedCallbacks(onLiveResizeTick: onLiveResizeTick,
                                  onTransitionFirstFrame: onTransitionFirstFrame,
                                  onVideoReconfig: onVideoReconfig,
                                  ctx: ctx)
    }

    @objc static func processWheel(host: UInt, event: NSEvent) {
        guard let mac = lookup(host) else { return }
        mac.input?.processWheel(event: event)
    }

    @objc static func cancelScrollPhase(host: UInt) {
        guard let mac = lookup(host) else { return }
        mac.input?.cancelScrollPhase()
    }
}

class MacCommon: Common {
    @objc var layer: MetalLayer?

    var presentation: Presentation?
    var timer: PreciseTimer?
    var swapTime: UInt64 = 0
    var swapQuitting: Bool = false
    let swapLock: NSCondition = NSCondition()
    private static let activeTimerWindowNs: Int64 = 250_000_000
    private var swapWaiters: Int = 0
    private var lastSwapNs: Int64 = 0
    private var hasLiveResizeLink: Bool = false
    private let liveResizeLinkTarget = LiveResizeLinkTarget()
    private var liveResizeDisplayLink: AnyObject?
    private var isLiveResizeActive: Bool = false
    private var lastLiveResizeSignalNs: Int64 = 0
    private var waitingForTransitionFrame: Bool = false

    private let hostKey: UInt
    private let callbackLock = NSLock()
    private var onLiveResizeTick: mpv_mac_embed_cb?
    private var onTransitionFirstFrame: mpv_mac_embed_cb?
    private var onVideoReconfig: mpv_mac_embed_cb?
    private var callbackCtx: UnsafeMutableRawPointer?
    private var embeddedDetached: Bool = false

    @objc init(_ vo: UnsafeMutablePointer<vo>) {
        let wid = vo.pointee.opts.pointee.WinID
        let embedded = (wid != 0)
        self.hostKey = embedded ? UInt(bitPattern: Int(wid)) : 0
        let log = LogHelper(mp_log_new(vo, vo.pointee.log, "mac"))
        let option = OptionHelper(vo, vo.pointee.global)
        super.init(option, log, embedded: embedded)
        liveResizeLinkTarget.common = self
        eventsLock.withLock { self.vo = vo }
        input = InputHelper(vo.pointee.input_ctx, option)
        presentation = Presentation(common: self)
        timer = PreciseTimer(common: self)

        if embedded {
            let pre = MacEmbedRegistry.register(self, for: hostKey)
            geometryLock.withLock { cachedHostHidden = pre.hidden }
            callbackLock.withLock {
                onLiveResizeTick = pre.onTick
                onTransitionFirstFrame = pre.onFirstFrame
                onVideoReconfig = pre.onReconfig
                callbackCtx = pre.ctx
            }
        }

        let initBlock = {
            let metalLayer = MetalLayer(common: self)
            self.layer = metalLayer
            if embedded, let rawPtr = UnsafeRawPointer(bitPattern: self.hostKey) {
                let host = Unmanaged<NSView>.fromOpaque(rawPtr).takeUnretainedValue()
                self.hostView = host
                let scale = max(host.window?.backingScaleFactor ?? NSScreen.main?.backingScaleFactor ?? 2.0, 1.0)
                CATransaction.begin()
                CATransaction.setDisableActions(true)
                metalLayer.contentsScale = scale
                metalLayer.contentsGravity = .resizeAspect
                // Proper AppKit layer-hosting sequence: reset wantsLayer=false before assigning root layer.
                // Never assign metalLayer.frame = host.bounds (root layer frame lives in superview coords).
                host.wantsLayer = false
                host.layer = metalLayer
                host.wantsLayer = true
                host.layerContentsPlacement = .scaleProportionallyToFit
                CATransaction.commit()
                self.bindHostObservers(for: host, layer: metalLayer)
            }
            self.initMisc(vo)
            if embedded {
                _ = self.updateEDRState()
            }
        }
        if Thread.isMainThread { initBlock() } else { DispatchQueue.main.sync(execute: initBlock) }
    }

    func updateEmbedCallbacks(onLiveResizeTick: mpv_mac_embed_cb?,
                              onTransitionFirstFrame: mpv_mac_embed_cb?,
                              onVideoReconfig: mpv_mac_embed_cb?,
                              ctx: UnsafeMutableRawPointer?) {
        callbackLock.withLock {
            self.onLiveResizeTick = onLiveResizeTick
            self.onTransitionFirstFrame = onTransitionFirstFrame
            self.onVideoReconfig = onVideoReconfig
            self.callbackCtx = ctx
        }
    }

    func setWaitingForTransitionFrame(_ waiting: Bool) {
        swapLock.lock()
        waitingForTransitionFrame = waiting
        swapLock.unlock()
    }

    func setEmbeddedHostVisible(_ visible: Bool) {
        guard isEmbedded, !isQuitting else { return }
        let wasHidden: Bool = geometryLock.withLock {
            let prev = cachedHostHidden
            cachedHostHidden = !visible
            return prev
        }
        if let host = hostView, let metalLayer = layer {
            let scale = max(host.window?.backingScaleFactor ?? NSScreen.main?.backingScaleFactor ?? 2.0, 1.0)
            if abs(metalLayer.contentsScale - scale) > 0.001 {
                CATransaction.begin()
                CATransaction.setDisableActions(true)
                metalLayer.contentsScale = scale
                CATransaction.commit()
            }
            bindHostObservers(for: host, layer: metalLayer)
        }
        updateCachedWindowGeometry()
        if visible && wasHidden {
            _ = updateEDRState()
            layer?.retriggerEDRSyncIfActive()
            flagEvents(VO_EVENT_RESIZE | VO_EVENT_EXPOSE)
        } else if !visible {
            input?.cancelScrollPhase()
        }
    }

    func handleEmbeddedHostWindowChanged() {
        guard isEmbedded, !isQuitting else { return }
        if let host = hostView, let metalLayer = layer {
            let scale = max(host.window?.backingScaleFactor ?? NSScreen.main?.backingScaleFactor ?? 2.0, 1.0)
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            metalLayer.contentsScale = scale
            CATransaction.commit()
            bindHostObservers(for: host, layer: metalLayer)
        }
        updateCachedWindowGeometry()
        updateDisplaylink()
        _ = updateEDRState()
        flagEvents(VO_EVENT_RESIZE | VO_EVENT_DPI | VO_EVENT_EXPOSE)
    }

    func prepareEmbeddedDetachOnMain() {
        guard isEmbedded, Thread.isMainThread else { return }
        if embeddedDetached { return }
        embeddedDetached = true
        isQuitting = true
        callbackLock.withLock {
            onLiveResizeTick = nil
            onTransitionFirstFrame = nil
            onVideoReconfig = nil
            callbackCtx = nil
        }
        stopLiveResizeDisplayLink(invalidate: true)
        layer?.disableDisplaySyncForQuit()
        resetSwapStateForQuit()
        detachMainThreadResources()
        if let host = hostView {
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            if host.layer === layer {
                host.wantsLayer = false
                host.layer = nil
            }
            CATransaction.commit()
        }
        hostView = nil
        CATransaction.flush()
    }

    @objc func config(_ vo: UnsafeMutablePointer<vo>) -> Bool {
        eventsLock.withLock { self.vo = vo }

        if isEmbedded {
            let (curPx, cb, ctx): (CGSize, mpv_mac_embed_cb?, UnsafeMutableRawPointer?) = {
                if !embeddedDetached {
                    let syncBlock = {
                        if let host = self.hostView, let metalLayer = self.layer {
                            let scale = max(host.window?.backingScaleFactor ?? NSScreen.main?.backingScaleFactor ?? 2.0, 1.0)
                            CATransaction.begin()
                            CATransaction.setDisableActions(true)
                            metalLayer.contentsScale = scale
                            if host.layer !== metalLayer {
                                host.wantsLayer = false
                                host.layer = metalLayer
                                host.wantsLayer = true
                            }
                            CATransaction.commit()
                            self.bindHostObservers(for: host, layer: metalLayer)
                        }
                        self.updateCachedWindowGeometry()
                        self.updateICCProfile()
                        _ = self.updateEDRState()
                    }
                    if Thread.isMainThread { syncBlock() } else { DispatchQueue.main.sync(execute: syncBlock) }
                }
                let px = self.geometryLock.withLock { self.cachedFramePixelSize }
                let pair = self.callbackLock.withLock { (self.onVideoReconfig, self.callbackCtx) }
                return (px, pair.0, pair.1)
            }()

            if curPx.width >= 1 && curPx.height >= 1 {
                vo.pointee.dwidth = Int32(curPx.width.rounded())
                vo.pointee.dheight = Int32(curPx.height.rounded())
            }
            windowDidResize()
            if let cb = cb {
                DispatchQueue.main.async { cb(ctx) }
            }
            return true
        }

        DispatchQueue.main.sync {
            let previousActiveApp = getActiveApp()
            initApp()

            let (screen, wr, forcePosition) = getInitProperties(vo)
            guard let layer = self.layer else {
                log.error("Something went wrong, no MetalLayer was initialized")
                exit(1)
            }

            if window == nil {
                initView(vo, layer)
                initWindow(vo, previousActiveApp)
                initWindowState()
            }

            if forcePosition {
                window?.updateFrame(wr, screen)
            } else if option.vo.auto_window_resize {
                window?.updateSize(wr.size)
            }

            if option.vo.focus_on == 2 {
                NSApp.activate(ignoringOtherApps: true)
            }

            updateCachedWindowGeometry()
            windowDidResize()
            updateICCProfile()
            _ = updateEDRState()
        }

        return true
    }

    private func resetSwapStateForQuit() {
        setAspectTransitionTarget(.zero, notifyResize: false)
        layer?.invalidateEDRSync()
        swapLock.lock()
        pacedLiveResize = false
        hasLiveResizeLink = false
        waitingForTransitionFrame = false
        swapQuitting = true
        swapTime += 1
        swapLock.broadcast()
        swapLock.unlock()
    }

    @objc func prepareUninit() {
        isQuitting = true
        layer?.disableDisplaySyncForQuit()
        resetSwapStateForQuit()
        if isEmbedded {
            // Never call DispatchQueue.main.sync here — prevents AB-BA deadlock if main joins vo_thread.
            DispatchQueue.main.async { [weak self] in
                self?.prepareEmbeddedDetachOnMain()
            }
            return
        }
        if Thread.isMainThread {
            stopLiveResizeDisplayLink(invalidate: true)
            CATransaction.flush()
        } else {
            DispatchQueue.main.sync {
                self.stopLiveResizeDisplayLink(invalidate: true)
                CATransaction.flush()
            }
        }
        window?.waitForAnimation()
    }

    @objc func uninit(_ vo: UnsafeMutablePointer<vo>) {
        if isEmbedded {
            MacEmbedRegistry.unregister(self, for: hostKey)
            detachThreadSafeResources()
            timer?.terminate()
            DispatchQueue.main.async { [weak self] in
                self?.prepareEmbeddedDetachOnMain()
            }
            return
        }

        window?.waitForAnimation()
        stopDisplaylink()
        timer?.terminate()

        DispatchQueue.main.sync {
            stopLiveResizeDisplayLink(invalidate: true)
            layer?.invalidateEDRSync()
            window?.delegate = nil
            window?.close()
            uninitCommon()
        }
    }

    var pacedLiveResize: Bool = false

    private func startLiveResizeDisplayLink() {
        guard #available(macOS 14.0, *), let win = effectiveWindow else { return }
        let link: CADisplayLink
        if let existing = liveResizeDisplayLink as? CADisplayLink {
            link = existing
        } else {
            let created = win.displayLink(target: liveResizeLinkTarget,
                                          selector: #selector(LiveResizeLinkTarget.tick(_:)))
            created.add(to: .main, forMode: .common)
            liveResizeDisplayLink = created
            link = created
        }
        let maxFps = Float(max(win.screen?.maximumFramesPerSecond ?? 120, 24))
        let minFps: Float = maxFps >= 120 ? 80 : min(60, maxFps)
        link.preferredFrameRateRange = CAFrameRateRange(minimum: minFps,
                                                        maximum: maxFps,
                                                        preferred: maxFps)
        link.isPaused = false
    }

    private func stopLiveResizeDisplayLink(invalidate: Bool) {
        guard #available(macOS 14.0, *) else { return }
        let stopBlock = {
            if let link = self.liveResizeDisplayLink as? CADisplayLink {
                link.isPaused = true
                if invalidate {
                    link.invalidate()
                    self.liveResizeDisplayLink = nil
                }
            }
        }
        if Thread.isMainThread { stopBlock() } else { DispatchQueue.main.async(execute: stopBlock) }
    }

    private var hasMainThreadLiveResizeDisplayLink: Bool {
        if #available(macOS 14.0, *) {
            return isLiveResizeActive && liveResizeDisplayLink != nil
        }
        return false
    }

    func liveResizeDisplayLinkTick() {
        // Step Vela's C1 aspect / pinch border animation first, then wake swapBuffer for the exact same vsync.
        let (cb, ctx) = callbackLock.withLock { (onLiveResizeTick, callbackCtx) }
        cb?(ctx)
        signalLiveResizeSwap()
    }

    @objc func isLiveResizing() -> Bool {
        swapLock.lock()
        let active = pacedLiveResize
        swapLock.unlock()
        return active
    }

    @objc func pixelSize() -> CGSize {
        return geometryLock.withLock { cachedFramePixelSize }
    }

    func signalLiveResizeSwap() {
        let fps = max(geometryLock.withLock { nominalDisplayFps }, 60.0)
        let minIntervalNs = Int64(0.65 * 1_000_000_000.0 / fps)
        let now = mp_time_ns()
        swapLock.lock()
        if pacedLiveResize {
            if now - lastLiveResizeSignalNs >= minIntervalNs {
                lastLiveResizeSignalNs = now
                swapTime = 1
                swapLock.signal()
            }
        }
        swapLock.unlock()
    }

    @objc func swapBuffer() {
        if needsInitialDraw {
            needsInitialDraw = false
        }

        swapLock.lock()
        let checkWait = waitingForTransitionFrame
        swapLock.unlock()
        if checkWait,
           let vo = eventsLock.withLock({ self.vo }),
           vo_has_frame_since_reconfig(vo)
        {
            var shouldNotify = false
            swapLock.lock()
            if waitingForTransitionFrame {
                waitingForTransitionFrame = false
                shouldNotify = true
            }
            swapLock.unlock()
            if shouldNotify {
                let (cb, ctx) = callbackLock.withLock { (onTransitionFirstFrame, callbackCtx) }
                if let cb = cb {
                    DispatchQueue.main.async { cb(ctx) }
                }
            }
        }

        let fps = max(geometryLock.withLock { nominalDisplayFps }, 60.0)
        let resizeMaxWait = 1.25 / fps
        let renderMaxWait = max(2.5 / fps, 0.1)
        let now = mp_time_ns()

        swapLock.lock()
        let prevSwapNs = lastSwapNs
        lastSwapNs = now
        let coldStart = prevSwapNs == 0 || (now - prevSwapNs >= MacCommon.activeTimerWindowNs)
        if coldStart {
            swapTime = 0
        }
        if pacedLiveResize {
            if swapTime < 1 && !swapQuitting {
                _ = swapLock.wait(until: Date(timeIntervalSinceNow: resizeMaxWait))
            }
            swapTime = 0
        } else if !coldStart && option.mac.macos_render_timer > RENDER_TIMER_SYSTEM {
            swapWaiters += 1
            let deadline = Date(timeIntervalSinceNow: renderMaxWait)
            while swapTime < 1 && !swapQuitting && !pacedLiveResize &&
                  option.mac.macos_render_timer > RENDER_TIMER_SYSTEM {
                if !swapLock.wait(until: deadline) {
                    break
                }
            }
            swapWaiters -= 1
            swapTime = 0
        }
        swapLock.unlock()
    }

    @objc func fillVsync(info: UnsafeMutablePointer<vo_vsync_info>) {
        if option.mac.macos_render_timer != RENDER_TIMER_PRESENTATION_FEEDBACK { return }
        if isLiveResizing() { return }

        let next = presentation?.next()
        info.pointee.vsync_duration = next?.duration ?? -1
        info.pointee.skipped_vsyncs = next?.skipped ?? -1
        info.pointee.displayed_time = next?.time ?? 0
        info.pointee.displayed_estimated = true
    }

    @objc func isVisible() -> Bool {
        swapLock.lock()
        let quitting = swapQuitting
        swapLock.unlock()
        if quitting { return false }
        if isEmbedded {
            let (vis, hidden, px) = geometryLock.withLock {
                (cachedEmbeddedVisible, cachedHostHidden, cachedFramePixelSize)
            }
            guard !hidden, px.width >= 1, px.height >= 1 else { return false }
            return vis || option.vo.force_render || needsInitialDraw
        }
        return window?.occlusionState.contains(.visible) ?? false ||
               option.vo.force_render ||
               needsInitialDraw
    }

    @objc func update(alpha: Bool) {
        layer?.wantsAlpha = alpha
        if isEmbedded { return }
        DispatchQueue.main.sync {
            window?.isOpaque = !alpha
            window?.backgroundColor = alpha ? NSColor.clear : NSColor.black
        }
    }

    @objc(maxPotentialEDR)
    func maxPotentialEDR() -> Float {
        return edrLock.withLock { cachedMaxPotentialEDR }
    }

    @objc(currentMaxEDR)
    func currentMaxEDR() -> Float {
        return edrLock.withLock { cachedMaxEDR }
    }

    @objc(maxReferenceEDR)
    func maxReferenceEDR() -> Float {
        return edrLock.withLock { cachedMaxRefEDR }
    }

    @objc(canRepresentP3)
    func canRepresentP3() -> Bool {
        return edrLock.withLock { cachedCanRepresentP3 }
    }

    @objc(isHDRActive)
    func isHDRActive() -> Bool {
        return layer?.isHDRActive() ?? false
    }

    @objc(updateHDRStateWithActive:isHLG:minLuma:maxLuma:)
    func updateHDRState(active: Bool, isHLG: Bool, minLuma: Float, maxLuma: Float) {
        layer?.updateHDRState(active: active, isHLG: isHLG, minLuma: minLuma, maxLuma: maxLuma)
    }

    func signalSwap() {
        let now = mp_time_ns()
        swapLock.lock()
        if !pacedLiveResize &&
           (swapWaiters > 0 || (lastSwapNs > 0 && now - lastSwapNs < MacCommon.activeTimerWindowNs)) {
            swapTime = 1
            swapLock.signal()
        }
        swapLock.unlock()
    }

    override func displayLinkCallback(_ displayLink: CVDisplayLink,
                                      _ inNow: UnsafePointer<CVTimeStamp>,
                                      _ inOutputTime: UnsafePointer<CVTimeStamp>,
                                      _ flagsIn: CVOptionFlags,
                                      _ flagsOut: UnsafeMutablePointer<CVOptionFlags>) -> CVReturn {
        let now = mp_time_ns()
        swapLock.lock()
        let isPaced = pacedLiveResize
        let mainLink = hasLiveResizeLink
        let timerActive = !swapQuitting &&
            (swapWaiters > 0 || (lastSwapNs > 0 && now - lastSwapNs < MacCommon.activeTimerWindowNs))
        swapLock.unlock()

        if isPaced {
            if !mainLink {
                signalLiveResizeSwap()
            }
            return kCVReturnSuccess
        }

        if option.mac.macos_render_timer > RENDER_TIMER_SYSTEM {
            guard timerActive else {
                return kCVReturnSuccess
            }
            if let timer = self.timer, option.mac.macos_render_timer == RENDER_TIMER_PRECISE {
                timer.scheduleAt(time: inOutputTime.pointee.hostTime, closure: { self.signalSwap() })
                return kCVReturnSuccess
            }

            signalSwap()
            return kCVReturnSuccess
        }

        if option.mac.macos_render_timer == RENDER_TIMER_PRESENTATION_FEEDBACK {
            presentation?.add(time: inOutputTime.pointee)
        }

        return kCVReturnSuccess
    }

    override func startDisplayLink(_ vo: UnsafeMutablePointer<vo>) {
        super.startDisplayLink(vo)
        timer?.updatePolicy(periodSeconds: 1 / currentFps())
    }

    override func updateDisplaylink() {
        super.updateDisplaylink()
        timer?.clearEvents()
        timer?.updatePolicy(periodSeconds: 1 / currentFps())
        swapLock.lock()
        swapTime = 1
        swapLock.broadcast()
        swapLock.unlock()
    }

    override func updateICCProfile() {
        flagEvents(VO_EVENT_ICC_PROFILE_CHANGED)
    }

    override func windowWillStartLiveResize() {
        guard !isLiveResizeActive else { return }
        isLiveResizeActive = true
        startLiveResizeDisplayLink()
        let mainLink = hasMainThreadLiveResizeDisplayLink
        presentation?.reset()
        timer?.clearEvents()
        swapLock.lock()
        lastLiveResizeSignalNs = 0
        swapTime = 0
        hasLiveResizeLink = mainLink
        pacedLiveResize = true
        swapLock.broadcast()
        swapLock.unlock()
        layer?.inLiveResize = true
        // Wake vo_thread immediately so vo->live_resize flips true before frame 1 even when paused.
        flagEvents(0)
    }

    override func windowDidEndLiveResize() {
        guard isLiveResizeActive else { return }
        isLiveResizeActive = false
        stopLiveResizeDisplayLink(invalidate: false)
        presentation?.reset()
        layer?.inLiveResize = false
        swapLock.lock()
        hasLiveResizeLink = false
        if pacedLiveResize {
            pacedLiveResize = false
            swapTime = 1
            swapLock.broadcast()
        }
        swapLock.unlock()
        updateCachedWindowGeometry()
        windowDidResize()
    }

    override func windowDidResize() {
        flagEvents(VO_EVENT_RESIZE | VO_EVENT_EXPOSE)
    }

    override func windowDidChangeScreen() {
        stopLiveResizeDisplayLink(invalidate: true)
        if isLiveResizeActive {
            startLiveResizeDisplayLink()
        }
        refreshNominalDisplayFps()
        _ = updateEDRState()
        flagEvents(VO_EVENT_WIN_STATE | VO_EVENT_ICC_PROFILE_CHANGED | VO_EVENT_EXPOSE)
    }

    override func windowDidChangeScreenProfile() {
        let ev = updateEDRState()
        if ev != 0 {
            flagEvents(ev)
        }
        updateICCProfile()
    }

    override func windowDidChangeBackingProperties() {
        let scale = max(effectiveWindow?.backingScaleFactor ?? 1.0, 1.0)
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        layer?.contentsScale = scale
        CATransaction.commit()
        updateCachedWindowGeometry()
        flagEvents(VO_EVENT_DPI | VO_EVENT_RESIZE | VO_EVENT_EXPOSE)
    }

    override func windowDidChangeOcclusionState() {
        flagEvents(VO_EVENT_EXPOSE)
    }
}

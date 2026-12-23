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

class Window: NSWindow, NSWindowDelegate {
    weak var common: Common! = nil
    var option: OptionHelper { return common.option }
    var input: InputHelper? { return common.input }

    var targetScreen: NSScreen?
    var previousScreen: NSScreen?
    var currentScreen: NSScreen?
    var unfScreen: NSScreen?

    private static let defaultMinSize = NSSize(width: 224, height: 126)
    private static let pinchMinHeightFraction: CGFloat = 0.35

    var unfsContentFrame: NSRect = NSRect(origin: .zero, size: Window.defaultMinSize)
    var isInFullscreen: Bool = false
    var isMoving: Bool = false
    var previousStyleMask: NSWindow.StyleMask = [.titled, .closable, .miniaturizable, .resizable]

    var isAnimating: Bool = false
    let animationLock: NSCondition = NSCondition()

    var unfsContentFramePixel: NSRect { return convertToBacking(unfsContentFrame) }
    @objc var framePixel: NSRect { return convertToBacking(frame) }

    var keepAspect: Bool = true {
        didSet {
            if let contentViewFrame = contentView?.frame, !isInFullscreen {
                unfsContentFrame = convertToScreen(contentViewFrame)
            }

            if keepAspect {
                contentAspectRatio = unfsContentFrame.size
            } else {
                resizeIncrements = NSSize(width: 1.0, height: 1.0)
            }
        }
    }

    var border: Bool = true {
        didSet { if !border { common.titleBar?.hide() } }
    }

    override var canBecomeKey: Bool { return true }
    override var canBecomeMain: Bool { return true }

    override var styleMask: NSWindow.StyleMask {
        get { return super.styleMask }
        set {
            let responder = firstResponder
            let windowTitle = title
            previousStyleMask = super.styleMask
            super.styleMask = newValue
            makeFirstResponder(responder)
            title = windowTitle
        }
    }

    convenience init(contentRect: NSRect, screen: NSScreen?, view: NSView, common com: Common) {
        self.init(contentRect: contentRect,
                  styleMask: [.titled, .closable, .miniaturizable, .resizable],
                  backing: .buffered, defer: false, screen: screen)

        // workaround for an AppKit bug where the NSWindow can't be placed on a
        // none Main screen NSScreen outside the Main screen's frame bounds
        if screen != NSScreen.main {
            let absolutePos = absolutePosition(for: contentRect, screen: screen)

            if absolutePos.origin != self.frame.origin {
                self.setFrameOrigin(absolutePos.origin)
            }
        }

        common = com
        title = com.title
        minSize = Window.defaultMinSize
        backgroundColor = .black
        collectionBehavior = .fullScreenPrimary
        ignoresMouseEvents = option.vo.cursor_passthrough
        delegate = self
        unfsContentFrame = contentRect

        if let cView = contentView {
            cView.addSubview(view)
            view.frame = cView.frame
            unfsContentFrame = convertToScreen(cView.frame)
            lastObservedContentSize = cView.frame.size
        }

        targetScreen = screen
        currentScreen = screen
        unfScreen = screen

        AppHub.shared.menu?.register(#selector(setHalfWindowSize), key: .itemHalfSize)
        AppHub.shared.menu?.register(#selector(setNormalWindowSize), key: .itemNormalSize)
        AppHub.shared.menu?.register(#selector(setDoubleWindowSize), key: .itemDoubleSize)
        AppHub.shared.menu?.register(#selector(performMiniaturize(_:)), key: .itemMinimize)
        AppHub.shared.menu?.register(#selector(performZoom(_:)), key: .itemZoom)
    }

    private func performSuperToggleFullScreen(_ sender: Any?) {
        super.toggleFullScreen(sender)
    }

    private func performSuperZoom(_ sender: Any?) {
        super.zoom(sender)
    }

    override func toggleFullScreen(_ sender: Any?) {
        if (pinchSessionActive || autoTransitionActive) && !pinchGestureActive {
            cancelPinchSession()
        }
        if isAnimating || pendingToggleFullScreen {
            return
        }

        pendingToggleFullScreen = true
        beginResizeSuppression(reason: "fullscreen")
        common.flushCleanFrameBeforeResize { [weak self] in
            guard let self = self else { return }
            self.pendingToggleFullScreen = false
            guard !self.common.isQuitting, !self.isAnimating else {
                self.endResizeSuppression(reason: "fullscreen")
                return
            }

            self.animationLock.lock()
            self.isAnimating = true
            self.animationLock.unlock()

            self.targetScreen = self.common.getTargetScreen(forFullscreen: !self.isInFullscreen)
            if self.targetScreen == nil && self.previousScreen == nil {
                self.targetScreen = self.screen
            } else if self.targetScreen == nil {
                self.targetScreen = self.previousScreen
                self.previousScreen = nil
            } else {
                self.previousScreen = self.screen
            }

            if let contentViewFrame = self.contentView?.frame, !self.isInFullscreen {
                self.unfsContentFrame = self.convertToScreen(contentViewFrame)
                self.unfScreen = self.screen
            }
            // move window to target screen when going to fullscreen
            if let tScreen = self.targetScreen, !self.isInFullscreen && (tScreen != self.screen) {
                let frame = self.calculateWindowPosition(for: tScreen, withoutBounds: false)
                self.setFrame(frame, display: true)
            }

            if Bool(self.option.vo.native_fs) {
                self.performSuperToggleFullScreen(sender)
            } else {
                if !self.isInFullscreen {
                    self.setToFullScreen()
                } else {
                    self.setToWindow()
                }
            }
        }
    }

    func customWindowsToEnterFullScreen(for window: NSWindow) -> [NSWindow]? {
        return [window]
    }

    func customWindowsToExitFullScreen(for window: NSWindow) -> [NSWindow]? {
        return [window]
    }

    func window(_ window: NSWindow, startCustomAnimationToEnterFullScreenWithDuration duration: TimeInterval) {
        guard let tScreen = targetScreen else { return }
        common.view?.layerContentsPlacement = .scaleProportionallyToFit
        common.titleBar?.hide()
        NSAnimationContext.runAnimationGroup({ (context) in
            context.duration = getFsAnimationDuration(duration - 0.05)
            window.animator().setFrame(tScreen.frame, display: true)
        }, completionHandler: nil)
    }

    func window(_ window: NSWindow, startCustomAnimationToExitFullScreenWithDuration duration: TimeInterval) {
        guard let tScreen = targetScreen else { return }
        let newFrame = calculateWindowPosition(for: tScreen, withoutBounds: tScreen == screen)
        common.titleBar?.hide(0.0)
        common.view?.layerContentsPlacement = .scaleProportionallyToFit

        NSAnimationContext.runAnimationGroup({ (context) in
            context.duration = self.getFsAnimationDuration(duration - 0.05)
            self.styleMask.remove(.fullScreen)
            self.titlebarAppearsTransparent = true
            self.common.titleBar?.hide(0.0)
            window.animator().setFrame(newFrame, display: true)
        }, completionHandler: nil)
    }

    func windowWillEnterFullScreen(_ notification: Notification) {
        beginResizeSuppression(reason: "fullscreen")
    }

    func windowWillExitFullScreen(_ notification: Notification) {
        beginResizeSuppression(reason: "fullscreen")
    }

    func windowDidEnterFullScreen(_ notification: Notification) {
        isInFullscreen = true
        option.setOption(fullscreen: isInFullscreen)
        endAnimation(frame)
        common.updateCachedWindowGeometry()
        common.titleBar?.show()
    }

    func windowDidExitFullScreen(_ notification: Notification) {
        isInFullscreen = false
        option.setOption(fullscreen: isInFullscreen)
        if let tScreen = targetScreen {
            endAnimation(calculateWindowPosition(for: tScreen, withoutBounds: targetScreen == screen))
        } else {
            endAnimation()
        }
        common.updateCachedWindowGeometry()
        common.view?.layerContentsPlacement = .scaleProportionallyToFit
    }

    func windowDidFailToEnterFullScreen(_ window: NSWindow) {
        if let tScreen = targetScreen {
            let newFrame = calculateWindowPosition(for: tScreen, withoutBounds: targetScreen == screen)
            setFrame(newFrame, display: true)
        }
        endAnimation()
    }

    func windowDidFailToExitFullScreen(_ window: NSWindow) {
        if let targetFrame = targetScreen?.frame {
            setFrame(targetFrame, display: true)
        }
        endAnimation()
        common.view?.layerContentsPlacement = .scaleProportionallyToFit
    }

    func endAnimation(_ newFrame: NSRect = NSRect.zero) {
        if pinchSessionActive {
            finishPinchSession(callEndLiveResize: false)
        } else if autoTransitionActive {
            cancelPinchSession()
        }
        if newFrame != NSRect.zero && isAnimating {
            NSAnimationContext.runAnimationGroup({ (context) in
                context.duration = 0.01
                self.animator().setFrame(newFrame, display: true)
            }, completionHandler: { [weak self] in
                self?.endResizeSuppression(reason: "fullscreen")
            })
        } else {
            DispatchQueue.main.async { [weak self] in
                self?.endResizeSuppression(reason: "fullscreen")
            }
        }

        animationLock.lock()
        isAnimating = false
        animationLock.signal()
        animationLock.unlock()
        common.windowDidEndAnimation()
    }

    func setToFullScreen() {
        guard let targetFrame = targetScreen?.frame else { return }

        if #available(macOS 11.0, *) {
            styleMask = .borderless
            hasShadow = false
            common.titleBar?.hide(0.0)
        } else {
            styleMask.insert(.fullScreen)
        }

        NSApp.presentationOptions = [.autoHideMenuBar, .autoHideDock]
        setFrame(targetFrame, display: true)
        endAnimation()
        isInFullscreen = true
        option.setOption(fullscreen: isInFullscreen)
        common.updateCachedWindowGeometry()
        common.windowSetToFullScreen()
    }

    func setToWindow() {
        guard let tScreen = targetScreen else { return }

        if #available(macOS 11.0, *) {
            styleMask = previousStyleMask
            hasShadow = true
            common.titleBar?.hide(0.0)
        } else {
            styleMask.remove(.fullScreen)
        }

        let newFrame = calculateWindowPosition(for: tScreen, withoutBounds: targetScreen == screen)
        NSApp.presentationOptions = []
        setFrame(newFrame, display: true)
        endAnimation()
        isInFullscreen = false
        option.setOption(fullscreen: isInFullscreen)
        common.updateCachedWindowGeometry()
        common.windowSetToWindow()
    }

    func waitForAnimation() {
        animationLock.lock()
        while isAnimating {
            animationLock.wait()
        }
        animationLock.unlock()
    }

    func getFsAnimationDuration(_ def: Double) -> Double {
        let duration = option.mac.macos_fs_animation_duration
        if duration < 0 {
            return def
        } else {
            return Double(duration)/1000
        }
    }

    func setOnTop(_ state: Bool, _ ontopLevel: Int) {
        if state {
            let targetLevel: NSWindow.Level
            switch ontopLevel {
            case -1:
                targetLevel = .floating
            case -2:
                targetLevel = .statusBar + 1
            case -3:
                targetLevel = NSWindow.Level(Int(CGWindowLevelForKey(.desktopWindow)))
            default:
                targetLevel = NSWindow.Level(ontopLevel)
            }
            if level != targetLevel {
                level = targetLevel
            }
            if collectionBehavior.contains(.transient) || !collectionBehavior.contains(.managed) {
                var behavior = collectionBehavior
                behavior.remove(.transient)
                behavior.insert(.managed)
                collectionBehavior = behavior
            }
        } else if level != .normal {
            level = .normal
        }
    }

    func setOnAllWorkspaces(_ state: Bool) {
        if state {
            collectionBehavior.insert(.canJoinAllSpaces)
        } else {
            collectionBehavior.remove(.canJoinAllSpaces)
        }
    }

    func setMinimized(_ stateWanted: Bool) {
        if isMiniaturized == stateWanted { return }

        if stateWanted {
            performMiniaturize(self)
        } else {
            deminiaturize(self)
        }
    }

    func setMaximized(_ stateWanted: Bool) {
        if isZoomed == stateWanted { return }

        zoom(self)
    }

    override func zoom(_ sender: Any?) {
        if pendingZoomFlush {
            return
        }
        if !isInFullscreen && !isMiniaturized {
            pendingZoomFlush = true
            beginResizeSuppression(reason: "zoom")
            common.flushCleanFrameBeforeResize { [weak self] in
                guard let self = self else { return }
                self.pendingZoomFlush = false
                guard !self.common.isQuitting else {
                    self.endResizeSuppression(reason: "zoom")
                    return
                }
                self.performSuperZoom(sender)
                self.noteExternalResizeActivity()
                self.endResizeSuppression(reason: "zoom")
            }
            return
        }
        super.zoom(sender)
    }

    func startDragging() {
        guard let view = common.view, let event = view.lastMouseDownEvent else { return }
        var pos = view.convert(event.locationInWindow, from: nil)
        pos = convertPointToBacking(pos)

        if input?.draggable(at: pos) ?? true {
            performDrag(with: event)
            isMoving = false
            view.hasMouseDown = false
            view.lastMouseActivityTime = CACurrentMediaTime()
            if view.containsMouseInBounds() {
                var pt = view.convert(mouseLocationOutsideOfEventStream, from: nil)
                pt = view.convertToBacking(pt)
                pt.y = -pt.y
                input?.setMouse(position: pt)
            } else {
                view.syncMousePositionSilent()
            }
        }
    }

    func updateFrame(_ rect: NSRect, _ screen: NSScreen? = nil) {
        if rect != frame {
            unfsContentFrame = rect
            if !isInFullscreen {
                let cRect = absolutePosition(for: frameRect(forContentRect: rect), screen: screen)
                setFrame(cRect, display: true)
                common.windowDidUpdateFrame()
            }
        }
    }

    func updateSize(_ size: NSSize) {
        if let currentSize = contentView?.frame.size,
           abs(size.width - currentSize.width) >= 0.5 ||
           abs(size.height - currentSize.height) >= 0.5
        {
            let newContentFrame = centeredContentSize(for: frame, size: size)
            updateFrame(newContentFrame)
        }
    }

    // moves a content rect so the whole window stays within the usable screen area
    func keepOnScreen(contentRect cRect: NSRect, on targetScreen: NSScreen? = nil) -> NSRect {
        guard let screen = targetScreen ?? currentScreen ?? self.screen ?? NSScreen.main else { return cRect }
        let vf = screen.visibleFrame
        let wf = frameRect(forContentRect: cRect)
        var dx: CGFloat = 0
        var dy: CGFloat = 0
        if wf.width <= vf.width {
            if wf.minX < vf.minX { dx = vf.minX - wf.minX }
            if wf.maxX > vf.maxX { dx = vf.maxX - wf.maxX }
        }
        if wf.height <= vf.height {
            if wf.minY < vf.minY { dy = vf.minY - wf.minY }
            if wf.maxY > vf.maxY { dy = vf.maxY - wf.maxY }
        }
        return cRect.offsetBy(dx: dx, dy: dy)
    }

    override func setFrame(_ frameRect: NSRect, display flag: Bool) {
        if frameRect.width < minSize.width || frameRect.height < minSize.height {
            common.log.verbose("tried to set too small window size: \(frameRect.size)")
            return
        }

        if (abs(frameRect.width - frame.width) >= 1.0 || abs(frameRect.height - frame.height) >= 1.0) &&
           (activeResizeReasons.isEmpty || activeResizeReasons.contains("external"))
        {
            noteExternalResizeActivity()
        }

        super.setFrame(frameRect, display: flag)

        if keepAspect && !pinchSessionActive { contentAspectRatio = unfsContentFrame.size }
        common.updateCachedWindowGeometry()
    }

    func absolutePosition(for rect: NSRect, screen: NSScreen?) -> NSRect {
        guard let tScreen = screen else { return rect }
        var absolutePosition = rect
        absolutePosition.origin.x += tScreen.frame.origin.x
        absolutePosition.origin.y += tScreen.frame.origin.y
        return absolutePosition
    }

    func centeredContentSize(for rect: NSRect, size sz: NSSize) -> NSRect {
        let cRect = contentRect(forFrameRect: rect)
        let dx = (cRect.size.width  - sz.width)  / 2
        let dy = (cRect.size.height - sz.height) / 2
        return cRect.insetBy(dx: dx, dy: dy)
    }

    func aspectFit(rect r: NSRect, in rTarget: NSRect) -> NSRect {
        var s = rTarget.width / r.width
        if r.height*s > rTarget.height {
            s = rTarget.height / r.height
        }
        let w = r.width * s
        let h = r.height * s
        return NSRect(x: rTarget.midX - w/2, y: rTarget.midY - h/2, width: w, height: h)
    }

    func calculateWindowPosition(for tScreen: NSScreen, withoutBounds: Bool) -> NSRect {
        guard let screen = unfScreen else { return frame }

        var newFrame = frameRect(forContentRect: unfsContentFrame)
        let targetFrame = tScreen.frame
        let targetVisibleFrame = tScreen.visibleFrame
        let unfsScreenFrame = screen.frame
        let visibleWindow = unfsScreenFrame.intersection(newFrame)

        // calculate visible area of every side
        let left = newFrame.origin.x - unfsScreenFrame.origin.x
        let right = unfsScreenFrame.size.width -
            (newFrame.origin.x - unfsScreenFrame.origin.x + newFrame.size.width)
        let bottom = newFrame.origin.y - unfsScreenFrame.origin.y
        let top = unfsScreenFrame.size.height -
            (newFrame.origin.y - unfsScreenFrame.origin.y + newFrame.size.height)

        // normalize visible areas, decide which one to take horizontal/vertical
        var xPer = (unfsScreenFrame.size.width - visibleWindow.size.width)
        var yPer = (unfsScreenFrame.size.height - visibleWindow.size.height)
        if xPer != 0 { xPer = (left >= 0 || right < 0 ? left : right) / xPer }
        if yPer != 0 { yPer = (bottom >= 0 || top < 0 ? bottom : top) / yPer }

        // calculate visible area for every side for target screen
        let xNewLeft = targetFrame.origin.x +
            (targetFrame.size.width - visibleWindow.size.width) * xPer
        let xNewRight = targetFrame.origin.x + targetFrame.size.width -
            (targetFrame.size.width - visibleWindow.size.width) * xPer - newFrame.size.width
        let yNewBottom = targetFrame.origin.y +
            (targetFrame.size.height - visibleWindow.size.height) * yPer
        let yNewTop = targetFrame.origin.y + targetFrame.size.height -
            (targetFrame.size.height - visibleWindow.size.height) * yPer - newFrame.size.height

        // calculate new coordinates, decide which one to take horizontal/vertical
        newFrame.origin.x = left >= 0 || right < 0 ? xNewLeft : xNewRight
        newFrame.origin.y = bottom >= 0 || top < 0 ? yNewBottom : yNewTop

        // don't place new window on top of a visible menubar
        let topMar = targetFrame.size.height -
            (newFrame.origin.y - targetFrame.origin.y + newFrame.size.height)
        let menuBarHeight = targetFrame.size.height -
            (targetVisibleFrame.size.height + targetVisibleFrame.origin.y)
        if topMar < menuBarHeight {
            newFrame.origin.y -= top - menuBarHeight
        }

        if withoutBounds {
            return newFrame
        }

        // screen bounds right and left
        if newFrame.origin.x + newFrame.size.width > targetFrame.origin.x + targetFrame.size.width {
            newFrame.origin.x = targetFrame.origin.x + targetFrame.size.width - newFrame.size.width
        }
        if newFrame.origin.x < targetFrame.origin.x {
            newFrame.origin.x = targetFrame.origin.x
        }

        // screen bounds top and bottom
        if newFrame.origin.y + newFrame.size.height > targetFrame.origin.y + targetFrame.size.height {
            newFrame.origin.y = targetFrame.origin.y + targetFrame.size.height - newFrame.size.height
        }
        if newFrame.origin.y < targetFrame.origin.y {
            newFrame.origin.y = targetFrame.origin.y
        }
        return newFrame
    }

    override func constrainFrameRect(_ frameRect: NSRect, to tScreen: NSScreen?) -> NSRect {
        if (isAnimating && !isInFullscreen) || (!isAnimating && isInFullscreen ||
            level == NSWindow.Level(Int(CGWindowLevelForKey(.desktopWindow)))) {
            return frameRect
        }

        guard let ts: NSScreen = tScreen ?? screen ?? NSScreen.main else {
            return frameRect
        }
        var nf: NSRect = frameRect
        let of: NSRect = frame
        let vf: NSRect = (isAnimating ? (targetScreen ?? ts) : ts).visibleFrame
        let ncf: NSRect = contentRect(forFrameRect: nf)

        // screen bounds top and bottom
        if nf.maxY > vf.maxY {
            nf.origin.y = vf.maxY - nf.height
        }
        if ncf.maxY < vf.minY {
            nf.origin.y = vf.minY + ncf.minY - ncf.maxY
        }

        // screen bounds right and left
        if nf.minX > vf.maxX {
            nf.origin.x = vf.maxX - nf.width
        }
        if nf.maxX < vf.minX {
            nf.origin.x = vf.minX
        }

        if nf.height < vf.height && of.height > vf.height && !isInFullscreen {
            // If the window height is smaller than the visible frame, but it was
            // bigger previously recenter the smaller window vertically. This is
            // needed to counter the 'snap to top' behaviour.
            nf.origin.y = vf.minY + (vf.height - nf.height) / 2
        }
        return nf
    }

    @objc func setNormalWindowSize() { setWindowScale(1.0) }
    @objc func setHalfWindowSize() { setWindowScale(0.5) }
    @objc func setDoubleWindowSize() { setWindowScale(2.0) }

    func setWindowScale(_ scale: Double) {
        input?.command("set window-scale \(scale)")
    }

    func addWindowScale(_ scale: Double) {
        if isInFullscreen || scale == 0 { return }
        input?.command("no-osd add current-window-scale \(scale)")
    }

    var pinchSessionActive: Bool = false
    var pinchGestureActive: Bool = false
    var pinchBaseVideoSize: NSSize?
    var pinchCurrentScale: Double?
    var pinchCurrentVideoSize: NSSize?
    var pinchMinVideoHeight: CGFloat = 0
    var pinchMaxVideoSize: NSSize = .zero
    var pinchAnchorCenter: NSPoint?

    // smooth black-border collapse state (letterbox top/bottom or pillarbox left/right)
    var pinchBorderActive: Bool = false
    var pinchBorderStarted: Bool = false
    var pinchBorderStartTime: CFTimeInterval = 0
    var pinchBorderDuration: CFTimeInterval = 0
    var pinchBorderStartW: CGFloat = 0
    var pinchBorderStartH: CGFloat = 0
    var pinchBorderStartRatioW: CGFloat = 0
    var pinchBorderStartRatioH: CGFloat = 0
    var pinchBorderPrevW: CGFloat = 0
    var pinchBorderPrevH: CGFloat = 0
    var pinchBorderPrevRatioW: CGFloat = 0
    var pinchBorderPrevRatioH: CGFloat = 0
    var pinchBorderFallbackTimer: Timer?

    // automatic smooth aspect-ratio / geometry transition on idle -> video, file switches & geometry updates
    var autoTransitionActive: Bool = false
    var autoTransitionLockVideoScale: Bool = false
    var autoTransitionWaitingForFrame: Bool = false
    var autoTransitionFrameWaitFallback: DispatchWorkItem?
    var autoTransitionStartRect: NSRect = .zero
    var autoTransitionTargetRect: NSRect = .zero
    var autoTransitionVelocity: NSRect = .zero
    var autoTransitionAnchorCenter: NSPoint?
    var autoTransitionScreen: NSScreen?
    var autoTransitionStartOnScreen: Bool = false
    var autoTransitionStartTime: CFTimeInterval = 0
    var autoTransitionDuration: CFTimeInterval = 0
    var autoTransitionGen: UInt64 = 0
    var autoTransitionNotifiedActive: Bool = false
    var videoReferenceBox: NSSize?
    var videoReferenceBoxFromGeometry: Bool = false
    var preDragContentSize: NSSize?

    var activeResizeReasons: Set<String> = []
    var externalResizeGen: UInt64 = 0
    var externalResizeNotifiedActive: Bool = false
    var externalResizeSettleTimer: DispatchWorkItem?
    var lastObservedContentSize: NSSize = .zero
    var pendingToggleFullScreen: Bool = false
    var pendingZoomFlush: Bool = false

    private static let springK: Double = 6.5
    private static let springNorm: Double = 1.0 - (1.0 + 6.5) * exp(-6.5)

    // Critically damped spring ease (zero initial velocity, early smooth glide, silky landing)
    private static func pinchBorderSpringProgress(_ u: Double) -> Double {
        if u <= 0 { return 0 }
        if u >= 1 { return 1 }
        let ku = springK * u
        let raw = 1.0 - (1.0 + ku) * exp(-ku)
        return min(max(raw / springNorm, 0.0), 1.0)
    }

    // Derivative dp/du of pinchBorderSpringProgress(u) for C1 velocity-continuous retargeting
    private static func pinchBorderSpringProgressDerivative(_ u: Double) -> Double {
        if u <= 0 || u >= 1 { return 0 }
        let ku = springK * u
        return (springK * ku * exp(-ku)) / springNorm
    }

    private func notifyAutoResizeState(_ status: String, gen: UInt64) {
        guard !common.isQuitting else { return }
        input?.command("no-osd set user-data/mac-border-collapse \(status):\(gen)")
    }

    func notifyAutoResizeDone() {
        autoTransitionNotifiedActive = false
        autoTransitionGen &+= 1
        notifyAutoResizeState("done", gen: autoTransitionGen)
    }

    private func notifyWindowResizeState(_ status: String, gen: UInt64) {
        guard !common.isQuitting else { return }
        input?.command("no-osd set user-data/mac-window-resize \(status):\(gen)")
    }

    func beginResizeSuppression(reason: String, notifyUI: Bool = true) {
        if reason != "external" {
            externalResizeSettleTimer?.cancel()
            externalResizeSettleTimer = nil
            activeResizeReasons.remove("external")
        }
        activeResizeReasons.insert(reason)
        if reason == "fullscreen" {
            common.setFullscreenAnimating(true)
        }
        common.setSuppressExternalOSD(true)
        if notifyUI && !externalResizeNotifiedActive {
            externalResizeGen &+= 1
            externalResizeNotifiedActive = true
            notifyWindowResizeState("active", gen: externalResizeGen)
        }
    }

    func endResizeSuppression(reason: String) {
        if reason == "external" {
            externalResizeSettleTimer?.cancel()
            externalResizeSettleTimer = nil
        }
        let hadFullscreen = (reason == "fullscreen") && activeResizeReasons.contains("fullscreen")
        activeResizeReasons.remove(reason)
        if activeResizeReasons.isEmpty {
            common.view?.syncMousePositionSilent()
        }
        if hadFullscreen {
            common.setFullscreenAnimating(false)
            common.updateCursorVisibility()
        }
        guard activeResizeReasons.isEmpty else { return }
        common.setSuppressExternalOSD(false)
        if externalResizeNotifiedActive {
            let doneGen = externalResizeGen
            externalResizeNotifiedActive = false
            notifyWindowResizeState("done", gen: doneGen)
        }
    }

    func noteExternalResizeActivity() {
        activeResizeReasons.insert("external")
        common.setSuppressExternalOSD(true)
        if !externalResizeNotifiedActive {
            externalResizeGen &+= 1
            externalResizeNotifiedActive = true
            notifyWindowResizeState("active", gen: externalResizeGen)
        }
        externalResizeSettleTimer?.cancel()
        let timer = DispatchWorkItem { [weak self] in
            self?.endResizeSuppression(reason: "external")
        }
        externalResizeSettleTimer = timer
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.075, execute: timer)
    }

    func resetVideoReferenceBox() {
        videoReferenceBox = nil
        videoReferenceBoxFromGeometry = false
    }

    func setGeometryReferenceBox(_ size: NSSize) {
        let minContent = contentRect(forFrameRect: NSRect(origin: .zero, size: minSize)).size
        videoReferenceBox = NSSize(
            width: max(size.width, minContent.width),
            height: max(size.height, minContent.height)
        )
        videoReferenceBoxFromGeometry = true
    }

    private func cancelAutoTransitionFrameWait() {
        autoTransitionFrameWaitFallback?.cancel()
        autoTransitionFrameWaitFallback = nil
        autoTransitionWaitingForFrame = false
        common.setWaitingForTransitionFrame(false)
    }

    func notifyTransitionFirstFramePresented() {
        guard autoTransitionActive, autoTransitionWaitingForFrame else { return }
        cancelAutoTransitionFrameWait()
        guard !isInFullscreen, !isMiniaturized, !(isAnimating && !pinchSessionActive), !pinchGestureActive else {
            let shouldNotify = autoTransitionNotifiedActive
            autoTransitionActive = false
            autoTransitionLockVideoScale = false
            autoTransitionStartRect = .zero
            autoTransitionTargetRect = .zero
            autoTransitionVelocity = .zero
            autoTransitionAnchorCenter = nil
            autoTransitionScreen = nil
            autoTransitionStartOnScreen = false
            common.setAspectTransitionTarget(.zero, notifyResize: true)
            if shouldNotify {
                notifyAutoResizeDone()
            }
            endResizeSuppression(reason: "auto-transition")
            return
        }

        let curContentRect = contentRect(forFrameRect: frame)
        let dx = abs(autoTransitionTargetRect.origin.x - curContentRect.origin.x)
        let dy = abs(autoTransitionTargetRect.origin.y - curContentRect.origin.y)
        let dw = abs(autoTransitionTargetRect.size.width - curContentRect.size.width)
        let dh = abs(autoTransitionTargetRect.size.height - curContentRect.size.height)
        if max(max(dx, dy), max(dw, dh)) < 0.5 {
            finishPinchSession()
            return
        }
        let keptStart = keepOnScreen(contentRect: curContentRect, on: autoTransitionScreen)
        autoTransitionStartRect = curContentRect
        autoTransitionStartOnScreen =
            abs(keptStart.origin.x - curContentRect.origin.x) < 0.5 &&
            abs(keptStart.origin.y - curContentRect.origin.y) < 0.5
        autoTransitionVelocity = .zero
        let fps = max(Double(autoTransitionScreen?.maximumFramesPerSecond ?? 120), 60.0)
        autoTransitionStartTime = CACurrentMediaTime() - (1.0 / fps)

        beginPinchSessionIfNeeded(liveResizeGravity: autoTransitionLockVideoScale ? .center : .resizeAspectFill)
        pinchGestureActive = false
        pinchAnchorCenter = NSPoint(x: autoTransitionTargetRect.midX, y: autoTransitionTargetRect.midY)
        startPinchBorderFallbackTimerIfNeeded()
        stepPinchBorderAnimation()
    }

    private func scaleVideoReferenceBox(by factor: CGFloat) {
        guard factor.isFinite, factor > 0, abs(factor - 1.0) > 0.001 else { return }
        videoReferenceBoxFromGeometry = false
        let screen = currentScreen ?? self.screen ?? NSScreen.main
        let maxArea = screen.map { contentRect(forFrameRect: $0.visibleFrame).size }
            ?? NSSize(width: CGFloat.greatestFiniteMagnitude, height: CGFloat.greatestFiniteMagnitude)
        let minContent = contentRect(forFrameRect: NSRect(origin: .zero, size: minSize)).size
        if let ref = videoReferenceBox {
            let scaledW = min(max(ref.width * factor, minContent.width), maxArea.width)
            let scaledH = min(max(ref.height * factor, minContent.height), maxArea.height)
            videoReferenceBox = NSSize(width: scaledW, height: scaledH)
        } else if let cur = contentView?.frame.size, cur.width > 0, cur.height > 0 {
            videoReferenceBox = cur
        }
    }

    private func startPinchBorderFallbackTimerIfNeeded() {
        guard (pinchBorderActive && pinchBorderStarted) || autoTransitionActive else { return }
        guard !common.hasMainThreadLiveResizeDisplayLink, pinchBorderFallbackTimer == nil else { return }
        let timer = Timer(timeInterval: 1.0 / 120.0, repeats: true) { [weak self] _ in
            self?.stepPinchBorderAnimation()
        }
        RunLoop.main.add(timer, forMode: .common)
        pinchBorderFallbackTimer = timer
    }

    private func stopPinchBorderFallbackTimer() {
        pinchBorderFallbackTimer?.invalidate()
        pinchBorderFallbackTimer = nil
    }

    private func beginPinchSessionIfNeeded(liveResizeGravity: CALayerContentsGravity = .resizeAspectFill) {
        common.setLiveResizeContentsGravity(liveResizeGravity)
        if !pinchSessionActive {
            pinchSessionActive = true
            animationLock.lock()
            isAnimating = true
            animationLock.unlock()
            beginResizeSuppression(reason: "pinch", notifyUI: !autoTransitionNotifiedActive)
            common.windowWillStartLiveResize()
        }
    }

    private func finishPinchSession(callEndLiveResize: Bool = true, notifyDone: Bool = true) {
        stopPinchBorderFallbackTimer()
        cancelAutoTransitionFrameWait()
        let wasActive = pinchSessionActive
        let shouldNotifyDone = notifyDone && autoTransitionNotifiedActive
        let doneGen = autoTransitionGen
        if let base = pinchBaseVideoSize, let cur = pinchCurrentVideoSize, base.height > 0 {
            scaleVideoReferenceBox(by: cur.height / base.height)
        }
        pinchSessionActive = false
        pinchGestureActive = false
        pinchBaseVideoSize = nil
        pinchCurrentScale = nil
        pinchCurrentVideoSize = nil
        pinchAnchorCenter = nil
        pinchBorderActive = false
        pinchBorderStarted = false
        pinchBorderStartW = 0
        pinchBorderStartH = 0
        pinchBorderStartRatioW = 0
        pinchBorderStartRatioH = 0
        pinchBorderPrevW = 0
        pinchBorderPrevH = 0
        pinchBorderPrevRatioW = 0
        pinchBorderPrevRatioH = 0
        autoTransitionActive = false
        autoTransitionLockVideoScale = false
        autoTransitionStartRect = .zero
        autoTransitionTargetRect = .zero
        autoTransitionVelocity = .zero
        autoTransitionAnchorCenter = nil
        autoTransitionScreen = nil
        autoTransitionStartOnScreen = false
        autoTransitionNotifiedActive = false
        common.setAspectTransitionTarget(.zero, notifyResize: !(wasActive && callEndLiveResize))

        if wasActive {
            if let contentViewFrame = contentView?.frame, !isInFullscreen {
                unfsContentFrame = convertToScreen(contentViewFrame)
                if keepAspect {
                    contentAspectRatio = unfsContentFrame.size
                }
            }
            common.updateCachedWindowGeometry()
            animationLock.lock()
            isAnimating = false
            animationLock.broadcast()
            animationLock.unlock()
            if callEndLiveResize {
                common.windowDidEndLiveResize()
            }
        }

        if shouldNotifyDone {
            notifyAutoResizeState("done", gen: doneGen)
        }
        endResizeSuppression(reason: "pinch")
        endResizeSuppression(reason: "auto-transition")
    }

    func cancelPinchSession(notifyDone: Bool = true) {
        if pinchSessionActive {
            finishPinchSession(callEndLiveResize: true, notifyDone: notifyDone)
        } else if autoTransitionActive {
            cancelAutoTransitionFrameWait()
            let shouldNotify = notifyDone && autoTransitionNotifiedActive
            let doneGen = autoTransitionGen
            autoTransitionActive = false
            autoTransitionLockVideoScale = false
            autoTransitionStartRect = .zero
            autoTransitionTargetRect = .zero
            autoTransitionVelocity = .zero
            autoTransitionAnchorCenter = nil
            autoTransitionScreen = nil
            autoTransitionStartOnScreen = false
            autoTransitionNotifiedActive = false
            common.setAspectTransitionTarget(.zero, notifyResize: true)
            if shouldNotify {
                notifyAutoResizeState("done", gen: doneGen)
            }
            endResizeSuppression(reason: "pinch")
            endResizeSuppression(reason: "auto-transition")
        } else if notifyDone && autoTransitionNotifiedActive {
            autoTransitionLockVideoScale = false
            common.setAspectTransitionTarget(.zero, notifyResize: true)
            notifyAutoResizeDone()
            endResizeSuppression(reason: "pinch")
            endResizeSuppression(reason: "auto-transition")
        } else {
            autoTransitionLockVideoScale = false
            common.setAspectTransitionTarget(.zero, notifyResize: true)
            endResizeSuppression(reason: "pinch")
            endResizeSuppression(reason: "auto-transition")
        }
    }

    func cancelUserPinchIfActive(notifyDone: Bool = false) {
        if pinchSessionActive && !autoTransitionActive {
            finishPinchSession(callEndLiveResize: true, notifyDone: notifyDone)
        }
    }

    private func evaluateAutoTransitionState(at now: CFTimeInterval) -> (rect: NSRect, velocity: NSRect, completed: Bool) {
        if now <= autoTransitionStartTime {
            return (autoTransitionStartRect, .zero, false)
        }
        let elapsed = now - autoTransitionStartTime
        let duration = autoTransitionDuration
        if duration <= 0 || elapsed >= duration {
            return (autoTransitionTargetRect, .zero, true)
        }

        let u = elapsed / duration
        let p = CGFloat(Window.pinchBorderSpringProgress(u))
        let dpdu = Window.pinchBorderSpringProgressDerivative(u)
        let ku = Window.springK * u
        let expNegKu = exp(-ku)
        let velFactor = CGFloat(elapsed * (1.0 - u) * expNegKu)
        let velDeriv = CGFloat(((1.0 - 2.0 * u) - ku * (1.0 - u)) * expNegKu)
        let invDuration = CGFloat(dpdu / duration)

        func eval(_ start: CGFloat, _ target: CGFloat, _ v0: CGFloat) -> (CGFloat, CGFloat) {
            let delta = target - start
            let val = start + delta * p + v0 * velFactor
            let vel = delta * invDuration + v0 * velDeriv
            return (val, vel)
        }

        let (x, vx) = eval(autoTransitionStartRect.origin.x, autoTransitionTargetRect.origin.x, autoTransitionVelocity.origin.x)
        let (y, vy) = eval(autoTransitionStartRect.origin.y, autoTransitionTargetRect.origin.y, autoTransitionVelocity.origin.y)
        let (rawW, vw) = eval(autoTransitionStartRect.size.width, autoTransitionTargetRect.size.width, autoTransitionVelocity.size.width)
        let (rawH, vh) = eval(autoTransitionStartRect.size.height, autoTransitionTargetRect.size.height, autoTransitionVelocity.size.height)

        let minContent = contentRect(forFrameRect: NSRect(origin: .zero, size: minSize)).size
        var w = rawW
        var h = rawH
        var adjX = x
        var adjY = y
        if w < minContent.width {
            adjX -= (minContent.width - w) * 0.5
            w = minContent.width
        }
        if h < minContent.height {
            adjY -= (minContent.height - h) * 0.5
            h = minContent.height
        }

        return (
            NSRect(x: adjX, y: adjY, width: w, height: h),
            NSRect(x: vx, y: vy, width: vw, height: vh),
            false
        )
    }

    private func beginAutoRectTransition(
        targetSize rawSize: NSSize,
        forcedOrigin: NSPoint?,
        screen targetScreen: NSScreen?,
        leadIn: CFTimeInterval,
        notifyUI: Bool,
        waitForFirstFrame: Bool = false,
        lockVideoScale: Bool = false
    ) {
        let minContent = contentRect(forFrameRect: NSRect(origin: .zero, size: minSize)).size
        let clampedSize = NSSize(
            width: max(rawSize.width.rounded(), minContent.width.rounded(.up)),
            height: max(rawSize.height.rounded(), minContent.height.rounded(.up))
        )

        if isInFullscreen || isMiniaturized || (isAnimating && !pinchSessionActive) {
            if pinchSessionActive || autoTransitionActive {
                cancelPinchSession(notifyDone: false)
            } else {
                autoTransitionLockVideoScale = false
                common.setAspectTransitionTarget(.zero, notifyResize: true)
            }
            if isInFullscreen || isAnimating {
                let desired: NSRect
                if let origin = forcedOrigin {
                    desired = NSRect(origin: origin, size: clampedSize)
                } else {
                    let center = NSPoint(x: unfsContentFrame.midX, y: unfsContentFrame.midY)
                    desired = NSRect(
                        x: center.x - clampedSize.width * 0.5,
                        y: center.y - clampedSize.height * 0.5,
                        width: clampedSize.width,
                        height: clampedSize.height
                    )
                }
                unfsContentFrame = keepOnScreen(contentRect: desired, on: targetScreen)
                common.updateCachedWindowGeometry()
            } else if let origin = forcedOrigin {
                let target = keepOnScreen(contentRect: NSRect(origin: origin, size: clampedSize), on: targetScreen)
                updateFrame(target)
            } else {
                updateSize(clampedSize)
            }
            if notifyUI || autoTransitionNotifiedActive {
                notifyAutoResizeDone()
            }
            endResizeSuppression(reason: "auto-transition")
            return
        }

        if pinchGestureActive {
            autoTransitionLockVideoScale = false
            common.setAspectTransitionTarget(.zero, notifyResize: true)
            if notifyUI || autoTransitionNotifiedActive {
                notifyAutoResizeDone()
            }
            endResizeSuppression(reason: "auto-transition")
            return
        }

        let curContentRect = contentRect(forFrameRect: frame)
        guard curContentRect.width > 0, curContentRect.height > 0 else {
            autoTransitionLockVideoScale = false
            common.setAspectTransitionTarget(.zero, notifyResize: true)
            if notifyUI || autoTransitionNotifiedActive {
                notifyAutoResizeDone()
            }
            endResizeSuppression(reason: "auto-transition")
            return
        }

        let effectiveScreen = targetScreen ?? currentScreen ?? self.screen ?? NSScreen.main

        let desiredTargetRect: NSRect
        let anchorCenter: NSPoint
        if let origin = forcedOrigin {
            desiredTargetRect = NSRect(origin: origin, size: clampedSize)
            let kept = keepOnScreen(contentRect: desiredTargetRect, on: effectiveScreen)
            anchorCenter = NSPoint(x: kept.midX, y: kept.midY)
        } else {
            let baseCenter: NSPoint
            if autoTransitionActive, let existingAnchor = autoTransitionAnchorCenter {
                baseCenter = existingAnchor
            } else {
                baseCenter = NSPoint(x: curContentRect.midX, y: curContentRect.midY)
            }
            anchorCenter = baseCenter
            desiredTargetRect = NSRect(
                x: baseCenter.x - clampedSize.width * 0.5,
                y: baseCenter.y - clampedSize.height * 0.5,
                width: clampedSize.width,
                height: clampedSize.height
            )
        }
        let rawTargetRect = keepOnScreen(contentRect: desiredTargetRect, on: effectiveScreen)
        // Quantize to integral points so AppKit's NSWindow.setFrame rounding never
        // leaves a 0.25-0.75 pt residual that triggers phantom live-resize cycles on
        // subsequent same-aspect-ratio file switches.
        let targetRect = keepOnScreen(
            contentRect: NSRect(
                x: rawTargetRect.origin.x.rounded(),
                y: rawTargetRect.origin.y.rounded(),
                width: rawTargetRect.size.width.rounded(),
                height: rawTargetRect.size.height.rounded()
            ),
            on: effectiveScreen
        )

        let now = CACurrentMediaTime()

        // If already smoothly gliding to this exact target rect, keep the curve unbroken.
        if autoTransitionActive &&
           abs(targetRect.origin.x - autoTransitionTargetRect.origin.x) < 0.5 &&
           abs(targetRect.origin.y - autoTransitionTargetRect.origin.y) < 0.5 &&
           abs(targetRect.size.width - autoTransitionTargetRect.size.width) < 0.5 &&
           abs(targetRect.size.height - autoTransitionTargetRect.size.height) < 0.5
        {
            autoTransitionLockVideoScale = lockVideoScale
            if lockVideoScale {
                let scale = max(effectiveScreen?.backingScaleFactor ?? backingScaleFactor, 1.0)
                common.setAspectTransitionTarget(
                    NSSize(width: targetRect.size.width * scale, height: targetRect.size.height * scale),
                    notifyResize: true
                )
            } else {
                common.setAspectTransitionTarget(.zero, notifyResize: true)
            }
            if pinchSessionActive {
                common.setLiveResizeContentsGravity(lockVideoScale ? .center : .resizeAspectFill)
            }
            if !autoTransitionWaitingForFrame && now < autoTransitionStartTime && leadIn > 0 {
                autoTransitionStartTime = max(autoTransitionStartTime, now + leadIn)
            }
            if notifyUI {
                beginResizeSuppression(reason: "auto-transition", notifyUI: false)
                if !autoTransitionNotifiedActive {
                    autoTransitionGen &+= 1
                    autoTransitionNotifiedActive = true
                    notifyAutoResizeState("active", gen: autoTransitionGen)
                }
            } else if autoTransitionNotifiedActive {
                let doneGen = autoTransitionGen
                autoTransitionNotifiedActive = false
                notifyAutoResizeState("done", gen: doneGen)
                endResizeSuppression(reason: "auto-transition")
            }
            return
        }

        let dx = abs(targetRect.origin.x - curContentRect.origin.x)
        let dy = abs(targetRect.origin.y - curContentRect.origin.y)
        let dw = abs(targetRect.size.width - curContentRect.size.width)
        let dh = abs(targetRect.size.height - curContentRect.size.height)
        let maxDelta = max(max(dx, dy), max(dw, dh))

        // Skip live-resize animations for no-op or <=1 pt rounding nudges on same-aspect switches.
        guard maxDelta >= (lockVideoScale && !autoTransitionActive ? 1.5 : 0.5) else {
            if maxDelta >= 0.5 && !autoTransitionActive && !pinchSessionActive {
                common.clearPendingUnfsSize()
                activeResizeReasons.insert("auto-snap")
                updateFrame(targetRect)
                activeResizeReasons.remove("auto-snap")
                if let cur = contentView?.frame.size {
                    lastObservedContentSize = cur
                }
            }
            autoTransitionLockVideoScale = false
            common.setAspectTransitionTarget(.zero, notifyResize: true)
            if autoTransitionActive || pinchSessionActive {
                cancelPinchSession(notifyDone: notifyUI || autoTransitionNotifiedActive)
            } else {
                if keepAspect {
                    contentAspectRatio = unfsContentFrame.size
                }
                if notifyUI || autoTransitionNotifiedActive {
                    notifyAutoResizeDone()
                }
            }
            return
        }

        let wasMidFlight = autoTransitionActive && !autoTransitionWaitingForFrame && now >= autoTransitionStartTime
        let deferForFrame = waitForFirstFrame && (!autoTransitionActive || autoTransitionWaitingForFrame)
        let startRect: NSRect
        let initialVelocity: NSRect
        let startTime: CFTimeInterval

        if autoTransitionActive && !autoTransitionWaitingForFrame {
            if now < autoTransitionStartTime {
                startRect = curContentRect
                initialVelocity = .zero
                startTime = max(autoTransitionStartTime, now + leadIn)
            } else {
                let (_, vel, _) = evaluateAutoTransitionState(at: now)
                startRect = curContentRect
                initialVelocity = vel
                startTime = now
            }
        } else {
            pinchBorderActive = false
            pinchBorderStarted = false
            pinchBaseVideoSize = nil
            pinchCurrentVideoSize = nil
            pinchCurrentScale = nil
            startRect = curContentRect
            initialVelocity = .zero
            startTime = now + leadIn
        }

        let screenSpan = effectiveScreen.map { max($0.visibleFrame.width, $0.visibleFrame.height, 1) }
            ?? max(startRect.width, startRect.height, 1)
        let centerDx = abs(targetRect.midX - startRect.midX)
        let centerDy = abs(targetRect.midY - startRect.midY)
        let changeFraction = Double(max(
            dw / max(startRect.width, targetRect.width, 1),
            dh / max(startRect.height, targetRect.height, 1),
            max(centerDx, centerDy) / screenSpan
        ))
        let duration = min(max(0.20 + 0.22 * sqrt(changeFraction), 0.22), 0.38)

        let keptStart = keepOnScreen(contentRect: startRect, on: effectiveScreen)
        let startOnScreen =
            abs(keptStart.origin.x - startRect.origin.x) < 0.5 &&
            abs(keptStart.origin.y - startRect.origin.y) < 0.5

        let hadVisibleOSD = notifyUI && common.hasVisibleExternalOSD()

        cancelAutoTransitionFrameWait()

        var adjustedStartTime = startTime
        if notifyUI && !deferForFrame && !wasMidFlight && hadVisibleOSD {
            adjustedStartTime = max(startTime, now + 0.016)
        }

        autoTransitionActive = true
        autoTransitionLockVideoScale = lockVideoScale
        autoTransitionStartRect = startRect
        autoTransitionTargetRect = targetRect
        autoTransitionVelocity = initialVelocity
        autoTransitionAnchorCenter = anchorCenter
        autoTransitionScreen = effectiveScreen
        autoTransitionStartOnScreen = startOnScreen
        autoTransitionStartTime = adjustedStartTime
        autoTransitionDuration = duration

        if lockVideoScale {
            let scale = max(effectiveScreen?.backingScaleFactor ?? backingScaleFactor, 1.0)
            common.setAspectTransitionTarget(
                NSSize(width: targetRect.size.width * scale, height: targetRect.size.height * scale),
                notifyResize: true
            )
        } else {
            common.setAspectTransitionTarget(.zero, notifyResize: true)
        }

        if notifyUI {
            beginResizeSuppression(reason: "auto-transition", notifyUI: false)
            if !autoTransitionNotifiedActive || wasMidFlight {
                autoTransitionGen &+= 1
                autoTransitionNotifiedActive = true
                notifyAutoResizeState("active", gen: autoTransitionGen)
            }
        } else {
            endResizeSuppression(reason: "auto-transition")
            if autoTransitionNotifiedActive {
                let doneGen = autoTransitionGen
                autoTransitionNotifiedActive = false
                notifyAutoResizeState("done", gen: doneGen)
            }
        }

        common.titleBar?.hide(0.0)

        if deferForFrame {
            autoTransitionWaitingForFrame = true
            common.setWaitingForTransitionFrame(true)
            let fallback = DispatchWorkItem { [weak self] in
                self?.notifyTransitionFirstFramePresented()
            }
            autoTransitionFrameWaitFallback = fallback
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.15, execute: fallback)
        } else {
            beginPinchSessionIfNeeded(liveResizeGravity: autoTransitionLockVideoScale ? .center : .resizeAspectFill)
            pinchGestureActive = false
            pinchAnchorCenter = NSPoint(x: targetRect.midX, y: targetRect.midY)
            startPinchBorderFallbackTimerIfNeeded()
        }
    }

    func startAutoGeometryTransition(
        rect wr: NSRect,
        screen targetScreen: NSScreen?,
        forcePosition: Bool,
        updateReferenceBox: Bool = true,
        leadIn: CFTimeInterval = 0.0,
        notifyUI: Bool = true,
        waitForFirstFrame: Bool = false
    ) {
        let minContent = contentRect(forFrameRect: NSRect(origin: .zero, size: minSize)).size
        let targetSize = NSSize(
            width: max(wr.size.width, minContent.width),
            height: max(wr.size.height, minContent.height)
        )
        if updateReferenceBox {
            videoReferenceBox = targetSize
            videoReferenceBoxFromGeometry = true
        }
        let forcedOrigin: NSPoint? = forcePosition
            ? absolutePosition(for: wr, screen: targetScreen).origin
            : nil
        beginAutoRectTransition(
            targetSize: targetSize,
            forcedOrigin: forcedOrigin,
            screen: targetScreen,
            leadIn: leadIn,
            notifyUI: notifyUI,
            waitForFirstFrame: waitForFirstFrame,
            lockVideoScale: false
        )
    }

    func startAutoAspectTransition(
        fromIdle: Bool,
        suggestedSize: NSSize,
        forcedCenter: NSPoint? = nil,
        screen targetScreen: NSScreen? = nil,
        waitForFirstFrame: Bool = true
    ) {
        guard !isInFullscreen, !isMiniaturized, !(isAnimating && !pinchSessionActive),
              let currentSize = contentView?.frame.size,
              currentSize.width > 0, currentSize.height > 0 else {
            autoTransitionLockVideoScale = false
            common.setAspectTransitionTarget(.zero, notifyResize: true)
            notifyAutoResizeDone()
            return
        }

        let videoSize = common.videoDisplaySizePoints(fallback: currentSize)
        guard videoSize.width > 0, videoSize.height > 0 else {
            autoTransitionLockVideoScale = false
            common.setAspectTransitionTarget(.zero, notifyResize: true)
            notifyAutoResizeDone()
            return
        }
        let aspect = videoSize.width / videoSize.height

        let screen = targetScreen ?? currentScreen ?? self.screen ?? NSScreen.main
        let maxArea = screen.map { contentRect(forFrameRect: $0.visibleFrame).size } ?? currentSize
        let minContent = contentRect(forFrameRect: NSRect(origin: .zero, size: minSize)).size

        let baseIdleSize = autoTransitionActive ? autoTransitionTargetRect.size : currentSize
        let fitBox: NSSize
        if (fromIdle && !videoReferenceBoxFromGeometry) || videoReferenceBox == nil {
            fitBox = baseIdleSize
            videoReferenceBox = baseIdleSize
        } else {
            fitBox = videoReferenceBox!
        }
        videoReferenceBoxFromGeometry = false

        var targetH = min(fitBox.width / aspect, fitBox.height)
        var targetW = targetH * aspect

        let minFitScale = max(minContent.width / max(targetW, 1), minContent.height / max(targetH, 1))
        if minFitScale > 1.0 {
            targetW *= minFitScale
            targetH *= minFitScale
        }
        let maxFitScale = min(maxArea.width / max(targetW, 1), maxArea.height / max(targetH, 1))
        if maxFitScale < 1.0 {
            targetW *= maxFitScale
            targetH *= maxFitScale
        }
        targetW = max(targetW, minContent.width)
        targetH = max(targetH, minContent.height)

        let targetSize = NSSize(width: targetW, height: targetH)
        let forcedOrigin = forcedCenter.map {
            NSPoint(x: $0.x - targetSize.width * 0.5, y: $0.y - targetSize.height * 0.5)
        }
        beginAutoRectTransition(
            targetSize: targetSize,
            forcedOrigin: forcedOrigin,
            screen: screen,
            leadIn: waitForFirstFrame ? 0.0 : 0.02,
            notifyUI: true,
            waitForFirstFrame: waitForFirstFrame,
            lockVideoScale: true
        )
    }

    private func initializePinchGeometry(currentSize: NSSize) {
        let cRect = contentRect(forFrameRect: frame)
        let screen = currentScreen ?? self.screen ?? NSScreen.main
        let maxArea = screen.map { contentRect(forFrameRect: $0.visibleFrame).size } ?? currentSize
        let minContent = contentRect(forFrameRect: NSRect(origin: .zero, size: minSize)).size

        let videoSize = common.videoDisplaySizePoints(fallback: currentSize)
        let aspect: CGFloat
        if Bool(option.vo.keepaspect), videoSize.width > 0, videoSize.height > 0 {
            aspect = videoSize.width / videoSize.height
        } else {
            aspect = currentSize.width / currentSize.height
        }

        // Exact actual displayed video rect inside the current window (aspect-fitted -> zero jump)
        let videoH0 = min(currentSize.width / aspect, currentSize.height)
        let videoW0 = videoH0 * aspect

        let stdMinHeight = max(screen.map { $0.frame.height * Window.pinchMinHeightFraction } ?? minContent.height,
                               minContent.height,
                               minContent.width / max(aspect, 0.01))

        pinchBaseVideoSize = NSSize(width: videoW0, height: videoH0)
        pinchCurrentVideoSize = NSSize(width: videoW0, height: videoH0)
        pinchCurrentScale = 1.0
        pinchMinVideoHeight = min(stdMinHeight, videoH0)
        pinchMaxVideoSize = NSSize(width: max(maxArea.width, videoW0),
                                   height: max(maxArea.height, videoH0))
        if pinchAnchorCenter == nil {
            pinchAnchorCenter = NSPoint(x: cRect.midX, y: cRect.midY)
        }

        // If a border collapse is already smoothly in progress (e.g. a second pinch begins before
        // the previous settle finished), keep its continuous timeline intact.
        if pinchBorderActive && pinchBorderStarted {
            return
        }

        let extraW0 = max(0, currentSize.width - videoW0)
        let extraH0 = max(0, currentSize.height - videoH0)
        let borderThreshold: CGFloat = 0.5

        if extraW0 >= borderThreshold || extraH0 >= borderThreshold {
            let startW = extraW0 >= borderThreshold ? extraW0 : 0
            let startH = extraH0 >= borderThreshold ? extraH0 : 0
            let ratioW = startW > 0 && videoW0 > 0 ? (startW / videoW0) : 0
            let ratioH = startH > 0 && videoH0 > 0 ? (startH / videoH0) : 0
            let borderFraction = Double(max(extraW0 / max(currentSize.width, 1),
                                            extraH0 / max(currentSize.height, 1)))
            pinchBorderActive = true
            pinchBorderStarted = false
            pinchBorderStartTime = 0
            pinchBorderDuration = min(max(0.18 + 0.24 * sqrt(borderFraction), 0.20), 0.38)
            pinchBorderStartW = startW
            pinchBorderStartH = startH
            pinchBorderStartRatioW = ratioW
            pinchBorderStartRatioH = ratioH
            pinchBorderPrevW = startW
            pinchBorderPrevH = startH
            pinchBorderPrevRatioW = ratioW
            pinchBorderPrevRatioH = ratioH
        } else {
            pinchBorderActive = false
            pinchBorderStarted = false
            pinchBorderStartW = 0
            pinchBorderStartH = 0
            pinchBorderStartRatioW = 0
            pinchBorderStartRatioH = 0
            pinchBorderPrevW = 0
            pinchBorderPrevH = 0
            pinchBorderPrevRatioW = 0
            pinchBorderPrevRatioH = 0
        }
    }

    private func pinchClampedVideoSize(_ size: NSSize) -> NSSize {
        guard let screen = currentScreen ?? self.screen ?? NSScreen.main,
              size.width > 0, size.height > 0 else { return size }

        let maxArea = contentRect(forFrameRect: screen.visibleFrame).size
        let minContent = contentRect(forFrameRect: NSRect(origin: .zero, size: minSize)).size
        let aspect = size.width / size.height

        let stdMinHeight = max(screen.frame.height * Window.pinchMinHeightFraction,
                               minContent.height,
                               minContent.width / max(aspect, 0.01))
        let effectiveMinH = min(pinchMinVideoHeight, stdMinHeight)
        let effectiveMaxW = max(maxArea.width, pinchMaxVideoSize.width)
        let effectiveMaxH = max(maxArea.height, pinchMaxVideoSize.height)

        var newSize = size
        if newSize.height < effectiveMinH {
            newSize = NSSize(width: effectiveMinH * aspect, height: effectiveMinH)
        }

        let fit = min(effectiveMaxW / newSize.width, effectiveMaxH / newSize.height)
        if fit < 1 {
            newSize = NSSize(width: newSize.width * fit, height: newSize.height * fit)
        }

        // Ratchet effective limits smoothly back toward standard bounds as the user scales into range
        if newSize.height > pinchMinVideoHeight {
            pinchMinVideoHeight = min(stdMinHeight, newSize.height)
        }
        if newSize.width < pinchMaxVideoSize.width {
            pinchMaxVideoSize.width = max(maxArea.width, newSize.width)
        }
        if newSize.height < pinchMaxVideoSize.height {
            pinchMaxVideoSize.height = max(maxArea.height, newSize.height)
        }

        return newSize
    }

    private func evaluatePinchBorder(now: CFTimeInterval, videoSize: NSSize) -> (w: CGFloat, h: CGFloat, completed: Bool) {
        guard pinchBorderActive else {
            return (0, 0, true)
        }
        guard pinchBorderStarted else {
            return (pinchBorderPrevW, pinchBorderPrevH, false)
        }

        let elapsed = max(0, now - pinchBorderStartTime)
        let u = pinchBorderDuration > 0 ? min(elapsed / pinchBorderDuration, 1.0) : 1.0
        if u >= 1.0 {
            pinchBorderPrevW = 0
            pinchBorderPrevH = 0
            pinchBorderPrevRatioW = 0
            pinchBorderPrevRatioH = 0
            return (0, 0, true)
        }

        let remaining = CGFloat(1.0 - Window.pinchBorderSpringProgress(u))
        let screen = currentScreen ?? self.screen ?? NSScreen.main
        let maxArea = screen.map { contentRect(forFrameRect: $0.visibleFrame).size }
            ?? NSSize(width: CGFloat.greatestFiniteMagnitude, height: CGFloat.greatestFiniteMagnitude)
        let curContent = contentView?.frame.size ?? NSSize(width: videoSize.width + pinchBorderPrevW,
                                                           height: videoSize.height + pinchBorderPrevH)

        var bw: CGFloat = 0
        if pinchBorderStartRatioW > 0 {
            let targetRatioW = min(pinchBorderStartRatioW * remaining, pinchBorderPrevRatioW)
            let rawW = min(targetRatioW * videoSize.width, pinchBorderStartW * remaining, pinchBorderPrevW)
            let maxCapW = max(0, max(maxArea.width, curContent.width) - videoSize.width)
            bw = min(rawW, maxCapW)
            pinchBorderPrevW = bw
            pinchBorderPrevRatioW = videoSize.width > 0 ? (bw / videoSize.width) : 0
        }

        var bh: CGFloat = 0
        if pinchBorderStartRatioH > 0 {
            let targetRatioH = min(pinchBorderStartRatioH * remaining, pinchBorderPrevRatioH)
            let rawH = min(targetRatioH * videoSize.height, pinchBorderStartH * remaining, pinchBorderPrevH)
            let maxCapH = max(0, max(maxArea.height, curContent.height) - videoSize.height)
            bh = min(rawH, maxCapH)
            pinchBorderPrevH = bh
            pinchBorderPrevRatioH = videoSize.height > 0 ? (bh / videoSize.height) : 0
        }

        if bw < 0.05 && bh < 0.05 {
            pinchBorderPrevW = 0
            pinchBorderPrevH = 0
            pinchBorderPrevRatioW = 0
            pinchBorderPrevRatioH = 0
            return (0, 0, true)
        }
        return (bw, bh, false)
    }

    private func applyPinchContentSize(_ size: NSSize, force: Bool) {
        guard let currentSize = contentView?.frame.size else { return }
        let pixelStep: CGFloat = 1.0 / max(backingScaleFactor, 1.0)
        let threshold: CGFloat = force ? 0.01 : pixelStep
        guard abs(size.width - currentSize.width) >= threshold ||
              abs(size.height - currentSize.height) >= threshold else {
            return
        }

        let cRect = contentRect(forFrameRect: frame)
        let center = pinchAnchorCenter ?? NSPoint(x: cRect.midX, y: cRect.midY)
        pinchAnchorCenter = center

        var newContentFrame = NSRect(
            x: center.x - size.width * 0.5,
            y: center.y - size.height * 0.5,
            width: size.width,
            height: size.height
        )
        let kept = keepOnScreen(contentRect: newContentFrame)
        if abs(kept.origin.x - newContentFrame.origin.x) > 0.01 ||
           abs(kept.origin.y - newContentFrame.origin.y) > 0.01
        {
            newContentFrame = kept
            pinchAnchorCenter = NSPoint(x: kept.midX, y: kept.midY)
        }

        common.clearPendingUnfsSize()
        updateFrame(newContentFrame)
    }

    private func applyTransitionContentRect(_ rect: NSRect, force: Bool) {
        let currentRect = contentRect(forFrameRect: frame)
        let pixelStep: CGFloat = 1.0 / max(backingScaleFactor, 1.0)
        let threshold: CGFloat = force ? 0.01 : pixelStep
        guard abs(rect.origin.x - currentRect.origin.x) >= threshold ||
              abs(rect.origin.y - currentRect.origin.y) >= threshold ||
              abs(rect.size.width - currentRect.size.width) >= threshold ||
              abs(rect.size.height - currentRect.size.height) >= threshold else {
            return
        }

        common.clearPendingUnfsSize()
        updateFrame(rect)
    }

    func stepPinchBorderAnimation() {
        if autoTransitionActive {
            if autoTransitionWaitingForFrame {
                return
            }
            guard !isInFullscreen, !isMiniaturized else {
                finishPinchSession()
                return
            }
            let now = CACurrentMediaTime()
            if now < autoTransitionStartTime {
                return
            }
            let (rawRect, _, completed) = evaluateAutoTransitionState(at: now)
            let stepRect: NSRect
            if completed {
                stepRect = autoTransitionTargetRect
            } else if autoTransitionStartOnScreen && autoTransitionVelocity != .zero {
                stepRect = keepOnScreen(contentRect: rawRect, on: autoTransitionScreen)
            } else {
                stepRect = rawRect
            }
            applyTransitionContentRect(stepRect, force: completed)
            if completed {
                finishPinchSession()
            }
            return
        }

        guard pinchSessionActive, pinchBorderActive, pinchBorderStarted else { return }
        guard !isInFullscreen, !isMiniaturized else {
            finishPinchSession()
            return
        }
        guard let videoSize = pinchCurrentVideoSize,
              videoSize.width > 0, videoSize.height > 0 else {
            finishPinchSession()
            return
        }

        let now = CACurrentMediaTime()
        let border = evaluatePinchBorder(now: now, videoSize: videoSize)
        let minContent = contentRect(forFrameRect: NSRect(origin: .zero, size: minSize)).size
        let targetSize = NSSize(
            width: max(videoSize.width + border.w, minContent.width),
            height: max(videoSize.height + border.h, minContent.height)
        )
        applyPinchContentSize(targetSize, force: border.completed)

        if border.completed {
            pinchBorderActive = false
            pinchBorderStarted = false
            stopPinchBorderFallbackTimer()
            if !pinchGestureActive {
                finishPinchSession()
            }
        }
    }

    func pinchResize(by scaleDelta: Double, phase: NSEvent.Phase) {
        if isInFullscreen {
            if pinchSessionActive {
                finishPinchSession()
            }
            return
        }
        let ended = phase == .ended || phase == .cancelled
        guard let currentSize = contentView?.frame.size,
              currentSize.width > 0, currentSize.height > 0 else {
            if ended {
                finishPinchSession()
            }
            return
        }

        if !ended {
            cancelAutoTransitionFrameWait()
            if autoTransitionActive || autoTransitionLockVideoScale {
                autoTransitionActive = false
                autoTransitionLockVideoScale = false
                autoTransitionVelocity = .zero
                autoTransitionAnchorCenter = nil
                autoTransitionScreen = nil
                autoTransitionStartOnScreen = false
                common.setAspectTransitionTarget(.zero, notifyResize: true)
            }
            beginPinchSessionIfNeeded(liveResizeGravity: .resizeAspectFill)
            videoReferenceBoxFromGeometry = false
            pinchGestureActive = true
        } else if !pinchSessionActive {
            return
        }

        if phase == .began || pinchBaseVideoSize == nil || pinchCurrentScale == nil {
            initializePinchGeometry(currentSize: currentSize)
        }

        if scaleDelta != 0, scaleDelta.isFinite,
           let baseVideo = pinchBaseVideoSize, baseVideo.height > 0,
           let curScale = pinchCurrentScale
        {
            let now = CACurrentMediaTime()
            if pinchBorderActive && !pinchBorderStarted {
                pinchBorderStarted = true
                pinchBorderStartTime = now
                startPinchBorderFallbackTimerIfNeeded()
            }

            let factor = exp(min(max(scaleDelta, -4.0), 4.0))
            let nextScale = curScale * factor
            let candidateVideo = NSSize(width: baseVideo.width * CGFloat(nextScale),
                                        height: baseVideo.height * CGFloat(nextScale))
            let clampedVideo = pinchClampedVideoSize(candidateVideo)
            pinchCurrentVideoSize = clampedVideo
            pinchCurrentScale = Double(clampedVideo.height / baseVideo.height)

            let border = evaluatePinchBorder(now: now, videoSize: clampedVideo)
            if border.completed {
                pinchBorderActive = false
                pinchBorderStarted = false
                stopPinchBorderFallbackTimer()
            }

            let minContent = contentRect(forFrameRect: NSRect(origin: .zero, size: minSize)).size
            let targetSize = NSSize(
                width: max(clampedVideo.width + border.w, minContent.width),
                height: max(clampedVideo.height + border.h, minContent.height)
            )
            applyPinchContentSize(targetSize, force: border.completed)
        }

        if ended {
            pinchGestureActive = false
            if pinchBorderActive && pinchBorderStarted {
                startPinchBorderFallbackTimerIfNeeded()
            } else {
                finishPinchSession()
            }
        }
    }

    func windowDidChangeScreen(_ notification: Notification) {
        if screen == nil {
            return
        }
        let changed = currentScreen != screen
        if !isAnimating && changed {
            previousScreen = screen
        }
        currentScreen = screen
        common.updateCachedWindowGeometry()
        if changed {
            common.updateDisplaylink()
            common.windowDidChangeScreen()
        }
    }

    func windowDidChangeScreenProfile(_ notification: Notification) {
        common.windowDidChangeScreenProfile()
    }

    func windowDidChangeBackingProperties(_ notification: Notification) {
        common.updateCachedWindowGeometry()
        common.windowDidChangeBackingProperties()
        common.flagEvents(VO_EVENT_DPI)
    }

    // Do not trigger resize suppression from windowWillResize(_:to:): on macOS Sequoia+,
    // AppKit/WindowServer calls it speculatively with candidate tile/snap sizes during
    // plain window drags (performDrag) even when the window is only moving and never resizes.
    // Actual resizes are covered by windowWillStartLiveResize, setFrame, windowDidResize,
    // zoom, fullscreen transitions, pinchResize, and auto-transitions.

    func windowWillStartLiveResize(_ notification: Notification) {
        beginResizeSuppression(reason: "live-resize")
        if pinchSessionActive || autoTransitionActive {
            cancelPinchSession()
        }
        preDragContentSize = contentView?.frame.size
        common.windowWillStartLiveResize()
    }

    func windowDidEndLiveResize(_ notification: Notification) {
        if let oldSz = preDragContentSize, oldSz.height > 0,
           let newSz = contentView?.frame.size, newSz.height > 0
        {
            scaleVideoReferenceBox(by: newSz.height / oldSz.height)
        }
        preDragContentSize = nil
        if let contentViewFrame = contentView?.frame, !isAnimating && !isInFullscreen {
            unfsContentFrame = convertToScreen(contentViewFrame)
        }
        if let contentViewFrame = contentView?.frame {
            lastObservedContentSize = contentViewFrame.size
        }
        option.setOption(maximized: isZoomed)
        common.updateCachedWindowGeometry()
        common.windowDidEndLiveResize()
        endResizeSuppression(reason: "live-resize")
    }

    func windowDidResize(_ notification: Notification) {
        if let curSize = contentView?.frame.size {
            if lastObservedContentSize.width > 0 && lastObservedContentSize.height > 0 &&
               (abs(curSize.width - lastObservedContentSize.width) >= 1.0 ||
                abs(curSize.height - lastObservedContentSize.height) >= 1.0) &&
               (activeResizeReasons.isEmpty || activeResizeReasons.contains("external"))
            {
                noteExternalResizeActivity()
            }
            lastObservedContentSize = curSize
        }
        if let contentViewFrame = contentView?.frame, !isAnimating && !isInFullscreen && !inLiveResize {
            unfsContentFrame = convertToScreen(contentViewFrame)
        }
        common.updateCachedWindowGeometry()
        common.windowDidResize()
    }

    func windowShouldClose(_ sender: NSWindow) -> Bool {
        input?.put(key: MP_KEY_CLOSE_WIN)
        return false
    }

    func windowDidMiniaturize(_ notification: Notification) {
        if pinchSessionActive || autoTransitionActive {
            cancelPinchSession()
        }
        common.windowDidMiniaturize()
        option.setOption(minimized: true)
    }

    func windowDidDeminiaturize(_ notification: Notification) {
        option.setOption(minimized: false)
    }

    func windowDidResignKey(_ notification: Notification) {
        input?.cancelScrollPhase()
        isMoving = false
        common.view?.hasMouseDown = false
        common.setCursorVisibility(true)
    }

    func windowDidBecomeKey(_ notification: Notification) {
        common.view?.syncMousePositionSilent()
        common.updateCursorVisibility()
    }

    func windowDidBecomeMain(_ notification: Notification) {
        common.windowDidBecomeMain()
        common.updateCursorVisibility()
    }

    func windowDidChangeOcclusionState(_ notification: Notification) {
        if occlusionState.contains(.visible) {
            common.windowDidChangeOcclusionState()
            common.updateCursorVisibility()
        }
    }

    func windowWillMove(_ notification: Notification) {
        if (pinchSessionActive || autoTransitionActive) && !pinchGestureActive {
            cancelPinchSession()
        }
        isMoving = true
    }

    func windowDidMove(_ notification: Notification) {
        if NSEvent.pressedMouseButtons == 0 {
            isMoving = false
        }
        option.setOption(maximized: isZoomed)
    }
}

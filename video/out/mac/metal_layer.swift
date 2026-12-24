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

class MetalLayer: CAMetalLayer {
    weak var common: MacCommon?
    var log: LogHelper? { return common?.log }

    let dtdPixelFormats: [MTLPixelFormat] = [
        .bgra8Unorm,
        .rgba16Float,
        .bgr10a2Unorm
    ]

    // workaround for a MoltenVK workaround that sets the drawableSize to 1x1 to forcefully complete
    // the presentation, this causes flicker and the drawableSize possibly staying at 1x1
    override var drawableSize: CGSize {
        get { return super.drawableSize }
        set {
            if Int(newValue.width) > 1 && Int(newValue.height) > 1 {
                super.drawableSize = newValue
                if !inLiveResize {
                    flushBackgroundTransactionIfNeeded()
                }
            }
        }
    }

    private struct EDRCacheKey: Equatable {
        let isHLG: Bool
        let minLuma: Float
        let maxLuma: Float
        let scale: Float
    }

    let hdrLock = NSLock()
    var hdrActiveWanted: Bool = false
    var hdrIsHLG: Bool = false
    var hdrMinLuma: Float = 0.005
    var hdrMaxLuma: Float = 1000.0
    private var requestedWantsEDR: Bool = false
    private var requestedColorspace: CGColorSpace?
    private var requestedPixelFormat: MTLPixelFormat = .bgr10a2Unorm
    private var cachedEDRKey: EDRCacheKey?
    private var cachedEDRMetadata: CAEDRMetadata?
    private var mainEDRSyncPending: Bool = false
    private var mainCommittedEDRActive: Bool = false
    private var mainCommittedColorspace: CGColorSpace?
    private var hdrStateVersion: UInt64 = 0
    private var edrRampGeneration: UInt64 = 0
    private var isInvalidated: Bool = false

    func invalidateEDRSync() {
        hdrLock.withLock {
            isInvalidated = true
            mainEDRSyncPending = false
            mainCommittedEDRActive = false
            mainCommittedColorspace = nil
            hdrStateVersion &+= 1
            edrRampGeneration &+= 1
        }
    }

    func retriggerEDRSyncIfActive() {
        let shouldResync: Bool = hdrLock.withLock {
            guard !isInvalidated, hdrActiveWanted, requestedWantsEDR else { return false }
            mainCommittedEDRActive = false
            hdrStateVersion &+= 1
            return true
        }
        if shouldResync {
            scheduleMainThreadEDRSync()
        }
    }

    // Must be called WITHOUT holding hdrLock (touches CoreAnimation layer state).
    private func syncPreferredDynamicRange(active: Bool) {
        if #available(macOS 26.0, *) {
            let range: CALayer.DynamicRange = active ? .high : .standard
            if super.preferredDynamicRange != range {
                super.preferredDynamicRange = range
            }
        }
    }

    func updateHDRState(active: Bool, isHLG: Bool, minLuma: Float, maxLuma: Float) {
        var stateChanged = false
        var effective = false
        var targetMeta: CAEDRMetadata? = nil
        hdrLock.withLock {
            stateChanged = hdrActiveWanted != active ||
                           hdrIsHLG != isHLG ||
                           abs(hdrMinLuma - minLuma) > 0.0005 ||
                           abs(hdrMaxLuma - maxLuma) > 1.0
            hdrActiveWanted = active
            hdrIsHLG = isHLG
            hdrMinLuma = minLuma
            hdrMaxLuma = maxLuma
            if stateChanged {
                hdrStateVersion &+= 1
                effective = requestedWantsEDR && active
                targetMeta = desiredEDRMetadataLocked(fallback: nil)
            }
        }
        if stateChanged {
            var edrChanged = false
            if super.wantsExtendedDynamicRangeContent != effective {
                super.wantsExtendedDynamicRangeContent = effective
                edrChanged = true
            }
            syncPreferredDynamicRange(active: effective)
            let metaChanged = applySuperEDRMetadata(targetMeta)
            if edrChanged {
                updated(property: "HDR", flush: !metaChanged)
            }
            if metaChanged {
                updated(property: "HDR metadata", flush: true)
            } else if !edrChanged {
                if !Thread.isMainThread { CATransaction.flush() }
            }
            scheduleMainThreadEDRSync()
        }
    }

    func isHDRActive() -> Bool {
        return hdrLock.withLock { hdrActiveWanted }
    }

    // Must be called while holding hdrLock.
    private func desiredEDRMetadataLocked(fallback: CAEDRMetadata? = nil) -> CAEDRMetadata? {
        guard requestedWantsEDR && hdrActiveWanted else { return nil }
        let csName = requestedColorspace?.name as String?
        if hdrIsHLG || csName == (CGColorSpace.displayP3_HLG as String) ||
           ({ if #available(macOS 11.0, *) { return csName == (CGColorSpace.itur_2100_HLG as String) }; return false }())
        {
            return CAEDRMetadata.hlg
        }
        let scale: Float?
        switch requestedPixelFormat {
        case .rgba16Float:
            // Extended linear sRGB / Display P3 / BT.2020 uses 1.0 = SDR white directly in EDR.
            return nil
        case .bgr10a2Unorm:
            scale = 10000.0
        default:
            scale = nil
        }
        guard let scale else {
            return fallback
        }
        let safeMin = max(hdrMinLuma, 0.0001)
        let safeMax = max(hdrMaxLuma, 100.0)
        let key = EDRCacheKey(isHLG: false, minLuma: safeMin, maxLuma: safeMax, scale: scale)
        if cachedEDRKey == key, let cached = cachedEDRMetadata {
            return cached
        }
        let meta = CAEDRMetadata.hdr10(minLuminance: safeMin,
                                       maxLuminance: safeMax,
                                       opticalOutputScale: scale)
        cachedEDRKey = key
        cachedEDRMetadata = meta
        return meta
    }

    // Must be called WITHOUT holding hdrLock (avoids AB-BA lock inversion with CA's init(layer:)).
    private func applySuperEDRMetadata(_ target: CAEDRMetadata?) -> Bool {
        if super.edrMetadata !== target {
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            super.edrMetadata = target
            CATransaction.commit()
            return true
        }
        return false
    }

    private func flushBackgroundTransactionIfNeeded() {
        if !Thread.isMainThread {
            CATransaction.flush()
        }
    }

    private func scheduleMainThreadEDRSync() {
        let shouldSchedule: Bool = hdrLock.withLock {
            if isInvalidated || mainEDRSyncPending { return false }
            mainEDRSyncPending = true
            return true
        }
        guard shouldSchedule else { return }

        DispatchQueue.main.async { [weak self] in
            self?.performMainThreadEDRSync()
        }
    }

    private func performMainThreadEDRSync() {
        var gen: UInt64 = 0
        var didCommit = false
        var anyFullDisplaySync = false

        // Snapshot requested* under hdrLock, commit super.* OUTSIDE hdrLock (preventing
        // AB-BA deadlock with CoreAnimation's internal lock in init(layer:)), then re-check
        // hdrStateVersion so concurrent VO-thread updates always win with zero TOCTOU loss.
        for _ in 0..<4 {
            var active = false
            var cs: CGColorSpace? = nil
            var targetMeta: CAEDRMetadata? = nil
            var needsFullDisplaySync = false
            var snapshotVer: UInt64 = 0
            var shouldCommit = false

            hdrLock.withLock {
                mainEDRSyncPending = false
                guard !isInvalidated else { return }

                snapshotVer = hdrStateVersion
                active = requestedWantsEDR && hdrActiveWanted
                cs = requestedColorspace
                let activeChanged = (active != mainCommittedEDRActive)
                let csChanged = (cs !== mainCommittedColorspace && cs != mainCommittedColorspace)
                needsFullDisplaySync = activeChanged || csChanged
                if needsFullDisplaySync {
                    edrRampGeneration &+= 1
                }
                gen = edrRampGeneration
                mainCommittedEDRActive = active
                mainCommittedColorspace = cs
                targetMeta = desiredEDRMetadataLocked(fallback: nil)
                shouldCommit = true
            }

            guard shouldCommit else { break }
            didCommit = true
            if needsFullDisplaySync {
                anyFullDisplaySync = true
            }

            // Force a dirty commit on the Main Thread's CATransaction when EDR state or
            // colorspace transitions so WindowServer and AppKit's NSWindow/NSView
            // layer-hosting machinery immediately promote/demote EDR backing without
            // needing a window resize. Metadata-only steps during an EDR ramp skip the
            // toggle and full-window redisplay to avoid redundant frame work.
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            if needsFullDisplaySync {
                if active {
                    super.wantsExtendedDynamicRangeContent = false
                    super.wantsExtendedDynamicRangeContent = true
                } else {
                    super.wantsExtendedDynamicRangeContent = false
                }
                syncPreferredDynamicRange(active: active)
                super.colorspace = cs
            }
            super.edrMetadata = targetMeta
            CATransaction.commit()

            let converged: Bool = hdrLock.withLock {
                return isInvalidated || hdrStateVersion == snapshotVer
            }
            if converged { break }
        }

        let needReschedule: Bool = hdrLock.withLock {
            if isInvalidated { return false }
            let active = requestedWantsEDR && hdrActiveWanted
            let cs = requestedColorspace
            return (active != mainCommittedEDRActive) ||
                   (cs !== mainCommittedColorspace && cs != mainCommittedColorspace)
        }
        if needReschedule {
            scheduleMainThreadEDRSync()
        }

        guard didCommit, let common = self.common else { return }

        if anyFullDisplaySync {
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            self.setNeedsLayout()
            self.setNeedsDisplay()
            common.view?.needsLayout = true
            common.view?.needsDisplay = true
            common.hostView?.needsLayout = true
            common.hostView?.needsDisplay = true
            CATransaction.commit()
            CATransaction.flush()

            common.effectiveWindow?.displayIfNeeded()
        } else {
            CATransaction.flush()
        }

        let ev = common.updateEDRState()
        if ev != 0 {
            common.flagEvents(ev)
        }

        // macOS ramps NSScreen.maximumExtendedDynamicRangeColorComponentValue shortly after
        // WindowServer activates EDR; poll past the 450 ms EDR ramp guard so cachedMaxEDR
        // and preferred ref_luma settle even when paused or when macOS coalesces notifications.
        if anyFullDisplaySync {
            for delay in [0.12, 0.35, 0.50] {
                DispatchQueue.main.asyncAfter(deadline: .now() + delay) { [weak self] in
                    guard let self = self else { return }
                    let valid = self.hdrLock.withLock {
                        !self.isInvalidated && self.edrRampGeneration == gen
                    }
                    guard valid, let common = self.common else { return }
                    var ev = common.updateEDRState()
                    if delay >= 0.45 {
                        // Even if EDR headroom already settled before 450 ms, force one
                        // post-guard expose so paused frames swap off placeholder peak/ref_luma.
                        ev |= VO_EVENT_EXPOSE
                    }
                    if ev != 0 {
                        common.flagEvents(ev)
                    }
                }
            }
        }
    }

    override var pixelFormat: MTLPixelFormat {
        get { return super.pixelFormat }
        set {
            var fmtChanged = false
            var wantsEDR = false
            var targetMeta: CAEDRMetadata? = nil
            hdrLock.withLock {
                fmtChanged = requestedPixelFormat != newValue
                requestedPixelFormat = newValue
                hdrStateVersion &+= 1
                wantsEDR = requestedWantsEDR
                if wantsEDR {
                    targetMeta = desiredEDRMetadataLocked(fallback: nil)
                }
            }
            if super.pixelFormat != newValue {
                super.pixelFormat = newValue
                fmtChanged = true
            }
            if fmtChanged {
                let metaChanged = wantsEDR ? applySuperEDRMetadata(targetMeta) : false
                updated(property: "pixel format", flush: !metaChanged)
                if metaChanged {
                    updated(property: "HDR metadata", flush: true)
                }
                scheduleMainThreadEDRSync()
            }
        }
    }

    override var colorspace: CGColorSpace? {
        get { return super.colorspace }
        set {
            var csChanged = false
            var wantsEDR = false
            var targetMeta: CAEDRMetadata? = nil
            hdrLock.withLock {
                csChanged = requestedColorspace !== newValue && requestedColorspace != newValue
                requestedColorspace = newValue
                hdrStateVersion &+= 1
                wantsEDR = requestedWantsEDR
                if csChanged && wantsEDR {
                    targetMeta = desiredEDRMetadataLocked(fallback: nil)
                }
            }
            if super.colorspace !== newValue && super.colorspace != newValue {
                super.colorspace = newValue
            }
            if csChanged {
                let metaChanged = wantsEDR ? applySuperEDRMetadata(targetMeta) : false
                updated(property: "colorspace", flush: !metaChanged)
                if metaChanged {
                    updated(property: "HDR metadata", flush: true)
                }
                scheduleMainThreadEDRSync()
            }
        }
    }

    override var edrMetadata: CAEDRMetadata? {
        get { return super.edrMetadata }
        set {
            let targetMeta: CAEDRMetadata? = hdrLock.withLock {
                hdrStateVersion &+= 1
                return desiredEDRMetadataLocked(fallback: hdrActiveWanted ? newValue : nil)
            }
            if applySuperEDRMetadata(targetMeta) {
                updated(property: "HDR metadata", flush: true)
                scheduleMainThreadEDRSync()
            }
        }
    }

    override var wantsExtendedDynamicRangeContent: Bool {
        get { return super.wantsExtendedDynamicRangeContent }
        set {
            var effective = false
            var targetMeta: CAEDRMetadata? = nil
            hdrLock.withLock {
                requestedWantsEDR = newValue
                hdrStateVersion &+= 1
                effective = newValue && hdrActiveWanted
                targetMeta = desiredEDRMetadataLocked(fallback: nil)
            }
            var edrChanged = false
            if super.wantsExtendedDynamicRangeContent != effective {
                super.wantsExtendedDynamicRangeContent = effective
                edrChanged = true
            }
            syncPreferredDynamicRange(active: effective)
            let metaChanged = applySuperEDRMetadata(targetMeta)
            if edrChanged || metaChanged {
                if edrChanged {
                    updated(property: "HDR", flush: !metaChanged)
                }
                if metaChanged {
                    updated(property: "HDR metadata", flush: true)
                }
                scheduleMainThreadEDRSync()
            }
        }
    }

    // display sync is disabled during live resize, so frames with the new size are handed to the
    // compositor immediately instead of waiting for their own vsync slot. windowed content is
    // always composited, so this doesn't cause tearing. MoltenVK sets this on every swapchain
    // (re)creation, remember the requested value and apply it after the live resize ended.
    var requestedDisplaySync: Bool = true
    private let displaySyncLock = NSLock()
    private var _inLiveResize: Bool = false
    private var displaySyncVersion: UInt64 = 0

    // Commit displaySyncEnabled OUTSIDE displaySyncLock using version re-check so
    // CoreAnimation's init(layer:) can never AB-BA deadlock with displaySyncLock.
    private func commitDisplaySync() -> Bool {
        var anyChanged = false
        for _ in 0..<4 {
            let (value, ver): (Bool, UInt64) = displaySyncLock.withLock {
                (_inLiveResize ? false : requestedDisplaySync, displaySyncVersion)
            }
            if super.displaySyncEnabled != value {
                CATransaction.begin()
                CATransaction.setDisableActions(true)
                super.displaySyncEnabled = value
                CATransaction.commit()
                anyChanged = true
            }
            let converged: Bool = displaySyncLock.withLock { displaySyncVersion == ver }
            if converged { break }
        }
        return anyChanged
    }

    override var displaySyncEnabled: Bool {
        get { return super.displaySyncEnabled }
        set {
            displaySyncLock.withLock {
                requestedDisplaySync = newValue
                displaySyncVersion &+= 1
            }
            if commitDisplaySync() {
                updated(property: "display sync")
            }
        }
    }

    func applyDisplaySync() {
        if commitDisplaySync() {
            updated(property: "display sync")
        }
    }

    func disableDisplaySyncForQuit() {
        displaySyncLock.withLock {
            requestedDisplaySync = false
            displaySyncVersion &+= 1
        }
        _ = commitDisplaySync()
    }

    // workaround for MoltenVK problem setting this to false even when no transparent content is rendered
    private var _wantsAlpha: Bool = false
    private var _opaqueForced: Bool = false
    var wantsAlpha: Bool {
        get { return hdrLock.withLock { _wantsAlpha } }
        set {
            hdrLock.withLock { _wantsAlpha = newValue }
            isOpaque = !newValue
        }
    }
    var opaqueForced: Bool {
        get { return hdrLock.withLock { _opaqueForced } }
        set { hdrLock.withLock { _opaqueForced = newValue } }
    }
    override var isOpaque: Bool {
        get { return super.isOpaque }
        set {
            let (alpha, desired): (Bool, Bool) = hdrLock.withLock {
                _opaqueForced = (newValue == _wantsAlpha)
                return (_wantsAlpha, !_wantsAlpha)
            }
            if super.isOpaque != desired {
                super.isOpaque = desired
                backgroundColor = (alpha ? NSColor.clear : NSColor.black).cgColor
                updated(property: "opaque", flush: true)
            }
        }
    }

    // live resizing: prevent distortion of frames that lag behind the window size by keeping
    // their aspect ratio instead of stretching them to the new layer bounds, and present frames
    // without display sync to minimise the latency between window frame and content updates.
    // the renderer also uses cheap scalers during live resize, see vo->live_resize.
    var previousContentsGravity: CALayerContentsGravity = .resizeAspect
    var liveResizeGravity: CALayerContentsGravity = .resizeAspect {
        didSet {
            guard oldValue != liveResizeGravity, inLiveResize else { return }
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            contentsGravity = liveResizeGravity
            CATransaction.commit()
        }
    }
    @objc var inLiveResize: Bool {
        get { return displaySyncLock.withLock { _inLiveResize } }
        set {
            let changed: Bool = displaySyncLock.withLock {
                if _inLiveResize == newValue { return false }
                _inLiveResize = newValue
                displaySyncVersion &+= 1
                return true
            }
            if !changed { return }
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            if newValue {
                previousContentsGravity = contentsGravity
                contentsGravity = liveResizeGravity
            } else {
                contentsGravity = previousContentsGravity
                liveResizeGravity = .resizeAspect
            }
            CATransaction.commit()
            applyDisplaySync()
            log?.verbose("Live resize \(newValue ? "started" : "ended")")
        }
    }

    init(common com: MacCommon) {
        common = com
        super.init()

        let initialCS = super.colorspace
        hdrLock.withLock {
            requestedPixelFormat = .bgr10a2Unorm
            requestedColorspace = initialCS
            requestedWantsEDR = false
            mainCommittedEDRActive = false
            mainCommittedColorspace = initialCS
        }
        super.pixelFormat = .bgr10a2Unorm
        contentsGravity = .resizeAspect
        backgroundColor = NSColor.black.cgColor
        updated(property: "pixel format")
    }

    // necessary for when the layer containing window changes the screen
    override init(layer: Any) {
        guard let oldLayer = layer as? MetalLayer else {
            fatalError("init(layer: Any) passed an invalid layer")
        }
        common = oldLayer.common
        previousContentsGravity = oldLayer.previousContentsGravity
        liveResizeGravity = oldLayer.liveResizeGravity
        (_inLiveResize, requestedDisplaySync) = oldLayer.displaySyncLock.withLock {
            (oldLayer._inLiveResize, oldLayer.requestedDisplaySync)
        }
        (_wantsAlpha, _opaqueForced, hdrActiveWanted, hdrIsHLG, hdrMinLuma, hdrMaxLuma,
         requestedWantsEDR, requestedColorspace, requestedPixelFormat,
         cachedEDRKey, cachedEDRMetadata, isInvalidated,
         mainCommittedEDRActive, mainCommittedColorspace) = oldLayer.hdrLock.withLock {
            (oldLayer._wantsAlpha, oldLayer._opaqueForced, oldLayer.hdrActiveWanted, oldLayer.hdrIsHLG, oldLayer.hdrMinLuma, oldLayer.hdrMaxLuma,
             oldLayer.requestedWantsEDR, oldLayer.requestedColorspace, oldLayer.requestedPixelFormat,
             oldLayer.cachedEDRKey, oldLayer.cachedEDRMetadata, oldLayer.isInvalidated,
             oldLayer.mainCommittedEDRActive, oldLayer.mainCommittedColorspace)
        }
        super.init()
        contentsGravity = oldLayer.contentsGravity
        backgroundColor = oldLayer.backgroundColor
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) has not been implemented")
    }

    private func updated(property: String, flush: Bool = false) {
        let dtdPossible = isOpaque && dtdPixelFormats.contains(pixelFormat)

        log?.verbose("""
        Metal layer state changed (\(property))
        Pixel Format: \(pixelFormat.name) - Opaque: \(isOpaque) \(opaqueForced ? "(forced)" : "")
        Colorspace: \(colorspace?.longName ?? "nil")
        HDR: \(wantsExtendedDynamicRangeContent ? "active" : "inactive") - Metadata: \(edrMetadata?.description ?? "nil")
        Direct-to-Display: \(dtdPossible ? "possible" : "inactive") - Display Sync: \(displaySyncEnabled ? "active" : "inactive")
        """)

        // rendering is done on a dedicated vo thread without a cocoa run loop and
        // no implicit transactions, explicitly flush on needed property changes
        if flush && !Thread.isMainThread { CATransaction.flush() }
    }
}

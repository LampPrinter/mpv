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
import ImageIO
import MediaPlayer
import QuartzCore
import QuickLookThumbnailing

extension RemoteCommandCenter {
    typealias ConfigHandler = (MPRemoteCommandEvent) -> (MPRemoteCommandHandlerStatus)

    enum KeyType {
        case normal
        case repeatable
    }

    struct Config {
        let key: Int32
        let type: KeyType
        var state: NSEvent.EventType = .applicationDefined
        let handler: ConfigHandler

        init(key: Int32 = 0, type: KeyType = .normal, handler: @escaping ConfigHandler = { _ in return .commandFailed }) {
            self.key = key
            self.type = type
            self.handler = handler
        }
    }
}

class RemoteCommandCenter: EventSubscriber {
    unowned let appHub: AppHub
    var event: EventHelper? { return appHub.event }
    var input: InputHelper { return appHub.input }
    var configs: [MPRemoteCommand: Config] = [:]
    var disabledCommands: [MPRemoteCommand] = []
    var isPaused: Bool = false { didSet { scheduleInfoCenterUpdate() } }
    var duration: Int64 = 0 { didSet { scheduleInfoCenterUpdate() } }
    var position: Int64 = 0
    var rate: Double = 1 { didSet { scheduleInfoCenterUpdate() } }
    var title: String = "" { didSet { scheduleInfoCenterUpdate() } }
    var chapter: String? { didSet { scheduleInfoCenterUpdate() } }
    var album: String? { didSet { scheduleInfoCenterUpdate() } }
    var artist: String? { didSet { scheduleInfoCenterUpdate() } }
    var path: String?

    var currentMediaPath: String?
    var coverGen: UInt64 = 0
    var coverPath: String?
    var cover: NSImage? { didSet { scheduleInfoCenterUpdate() } }
    var coverThumb: NSImage? { didSet { scheduleInfoCenterUpdate() } }

    private var isStarted: Bool = false
    private var infoUpdateScheduled: Bool = false

    private var hasVideoTrack: Bool = false
    private var hasAlbumArtTrack: Bool = false
    private var videoWidth: Int64 = 0
    private var thumbIsBright: Bool = false
    private var ytFetchInFlight: Bool = false
    private var qlFetchInFlight: Bool = false
    private var grabInFlight: Bool = false
    private var grabAttempt: Int = 0
    private var lastGrabPos: Int64 = -1
    private var grabWorkItem: DispatchWorkItem?
    private var seekPublishWorkItem: DispatchWorkItem?
    private var lastPublishedPos: Double = 0
    private var lastPublishedAt: CFTimeInterval = 0
    private var lastPublishedPaused: Bool = true
    private var lastPublishedRate: Double = 1
    private static let maxGrabAttempts: Int = 2
    private var activeURLTask: URLSessionDataTask?
    private lazy var thumbURLSession: URLSession = {
        let cfg = URLSessionConfiguration.ephemeral
        cfg.urlCache = nil
        cfg.httpCookieStorage = nil
        cfg.timeoutIntervalForRequest = 8
        cfg.timeoutIntervalForResource = 12
        return URLSession(configuration: cfg)
    }()
    private var cachedArtworkImage: NSImage?
    private var cachedArtwork: MPMediaItemArtwork?
    private var activeObserver: NSObjectProtocol?

    let queue: DispatchQueue = DispatchQueue(label: "io.mpv.remote.queue")
    var infoCenter: MPNowPlayingInfoCenter { return MPNowPlayingInfoCenter.default() }
    var commandCenter: MPRemoteCommandCenter { return MPRemoteCommandCenter.shared() }

    init(_ appHub: AppHub) {
        self.appHub = appHub

        configs = [
            commandCenter.pauseCommand: Config(key: MP_KEY_PAUSEONLY, handler: keyHandler),
            commandCenter.playCommand: Config(key: MP_KEY_PLAYONLY, handler: keyHandler),
            commandCenter.stopCommand: Config(key: MP_KEY_STOP, handler: keyHandler),
            commandCenter.nextTrackCommand: Config(key: MP_KEY_NEXT, handler: keyHandler),
            commandCenter.previousTrackCommand: Config(key: MP_KEY_PREV, handler: keyHandler),
            commandCenter.togglePlayPauseCommand: Config(key: MP_KEY_PLAY, handler: keyHandler),
            commandCenter.seekForwardCommand: Config(key: MP_KEY_FORWARD, type: .repeatable, handler: keyHandler),
            commandCenter.seekBackwardCommand: Config(key: MP_KEY_REWIND, type: .repeatable, handler: keyHandler),
            commandCenter.changePlaybackPositionCommand: Config(handler: seekHandler)
        ]

        disabledCommands = [
            commandCenter.changePlaybackRateCommand,
            commandCenter.changeRepeatModeCommand,
            commandCenter.changeShuffleModeCommand,
            commandCenter.skipForwardCommand,
            commandCenter.skipBackwardCommand,
            commandCenter.enableLanguageOptionCommand,
            commandCenter.disableLanguageOptionCommand,
            commandCenter.ratingCommand,
            commandCenter.likeCommand,
            commandCenter.dislikeCommand,
            commandCenter.bookmarkCommand
        ]

        for cmd in disabledCommands {
            cmd.isEnabled = false
        }
    }

    func registerEvents() {
        event?.subscribe(self, event: .init(name: "duration", format: MPV_FORMAT_INT64))
        event?.subscribe(self, event: .init(name: "time-pos", format: MPV_FORMAT_INT64))
        event?.subscribe(self, event: .init(name: "speed", format: MPV_FORMAT_DOUBLE))
        event?.subscribe(self, event: .init(name: "pause", format: MPV_FORMAT_FLAG))
        event?.subscribe(self, event: .init(name: "media-title", format: MPV_FORMAT_STRING))
        event?.subscribe(self, event: .init(name: "chapter-metadata/title", format: MPV_FORMAT_STRING))
        event?.subscribe(self, event: .init(name: "metadata/by-key/album", format: MPV_FORMAT_STRING))
        event?.subscribe(self, event: .init(name: "metadata/by-key/artist", format: MPV_FORMAT_STRING))
        event?.subscribe(self, event: .init(name: "path", format: MPV_FORMAT_STRING))
        event?.subscribe(self, event: .init(name: "track-list", format: MPV_FORMAT_NODE))
        event?.subscribe(self, event: .init(name: "video-params/w", format: MPV_FORMAT_INT64))
    }

    func start() {
        let work = { [weak self] in
            guard let self = self else { return }
            self.isStarted = true
            for (cmd, config) in self.configs {
                cmd.isEnabled = true
                cmd.removeTarget(nil)
                cmd.addTarget(handler: config.handler)
            }

            self.updateInfoCenter()

            if self.activeObserver == nil {
                self.activeObserver = NotificationCenter.default.addObserver(
                    forName: NSApplication.willBecomeActiveNotification,
                    object: nil,
                    queue: .main
                ) { [weak self] _ in
                    self?.makeCurrent()
                }
            }
        }
        if Thread.isMainThread {
            work()
        } else {
            DispatchQueue.main.async(execute: work)
        }
    }

    func stop() {
        let work = { [weak self] in
            guard let self = self else { return }
            self.isStarted = false
            self.infoUpdateScheduled = false
            self.coverGen &+= 1
            for (cmd, _) in self.configs {
                cmd.isEnabled = false
                cmd.removeTarget(nil)
            }

            self.cancelPendingArtworkWork()
            self.infoCenter.nowPlayingInfo = nil
            self.infoCenter.playbackState = .unknown

            if let observer = self.activeObserver {
                NotificationCenter.default.removeObserver(observer)
                self.activeObserver = nil
            }
        }
        if Thread.isMainThread {
            work()
        } else {
            DispatchQueue.main.async(execute: work)
        }
    }

    func makeCurrent() {
        guard isStarted else { return }
        infoCenter.playbackState = .paused
        infoCenter.playbackState = .playing
        updateInfoCenter()
    }

    private func scheduleInfoCenterUpdate() {
        guard isStarted, !infoUpdateScheduled else { return }
        infoUpdateScheduled = true
        DispatchQueue.main.async { [weak self] in
            guard let self = self else { return }
            self.infoUpdateScheduled = false
            self.updateInfoCenter()
        }
    }

    func updateInfoCenter() {
        guard isStarted else { return }
        let activeArtwork = cover ?? coverThumb
        let mediaType: MPNowPlayingInfoMediaType = (hasVideoTrack || !hasAlbumArtTrack && videoWidth > 0) ? .video : .audio
        infoCenter.playbackState = isPaused ? .paused : .playing

        var info = infoCenter.nowPlayingInfo ?? [:]
        info[MPNowPlayingInfoPropertyMediaType] = NSNumber(value: mediaType.rawValue)
        info[MPNowPlayingInfoPropertyPlaybackProgress] = NSNumber(value: 0.0)
        info[MPNowPlayingInfoPropertyPlaybackRate] = NSNumber(value: isPaused ? 0 : rate)
        info[MPNowPlayingInfoPropertyElapsedPlaybackTime] = NSNumber(value: position)
        info[MPMediaItemPropertyPlaybackDuration] = NSNumber(value: duration)
        info[MPMediaItemPropertyTitle] = title
        info[MPMediaItemPropertyArtist] = artist ?? chapter ?? ""
        info[MPMediaItemPropertyAlbumTitle] = album ?? ""

        if let img = activeArtwork {
            if cachedArtworkImage !== img {
                let targetSize = img.size
                cachedArtworkImage = img
                cachedArtwork = MPMediaItemArtwork(boundsSize: targetSize) { _ in return img }
            }
            if let artwork = cachedArtwork {
                info[MPMediaItemPropertyArtwork] = artwork
            }
        } else {
            cachedArtworkImage = nil
            cachedArtwork = nil
            info.removeValue(forKey: MPMediaItemPropertyArtwork)
        }

        infoCenter.nowPlayingInfo = info
        lastPublishedPos = Double(position)
        lastPublishedAt = CACurrentMediaTime()
        lastPublishedPaused = isPaused
        lastPublishedRate = rate
    }

    private func scheduleCoalescedSeekPublish() {
        seekPublishWorkItem?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self = self else { return }
            self.seekPublishWorkItem = nil
            self.updateInfoCenter()
        }
        seekPublishWorkItem = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.35, execute: work)
    }

    private func cancelPendingArtworkWork() {
        grabWorkItem?.cancel()
        grabWorkItem = nil
        seekPublishWorkItem?.cancel()
        seekPublishWorkItem = nil
        activeURLTask?.cancel()
        activeURLTask = nil
        ytFetchInFlight = false
        qlFetchInFlight = false
        grabInFlight = false
    }

    private func resetArtworkForNewPath(_ newPath: String?) {
        cancelPendingArtworkWork()
        coverGen &+= 1
        currentMediaPath = newPath
        coverPath = nil
        thumbIsBright = false
        grabAttempt = 0
        lastGrabPos = -1
        videoWidth = 0
        cover = nil
        coverThumb = nil

        guard let newPath = newPath, !newPath.isEmpty else { return }
        startThumbPipeline(for: newPath, gen: coverGen)
    }

    private func startThumbPipeline(for mediaPath: String, gen: UInt64) {
        if let ytId = extractYouTubeID(from: mediaPath) {
            fetchYouTubeThumb(videoID: ytId, gen: gen)
            return
        }

        if !mediaPath.isUrl() {
            queue.async { [weak self] in
                let exists = FileManager.default.fileExists(atPath: mediaPath)
                DispatchQueue.main.async {
                    guard let self = self, self.coverGen == gen else { return }
                    if exists {
                        self.fetchQuickLookThumb(path: mediaPath, gen: gen)
                    } else if self.videoWidth > 0 {
                        self.scheduleVideoFrameGrab(gen: gen, delay: 0.3)
                    }
                }
            }
            return
        }

        if videoWidth > 0 {
            scheduleVideoFrameGrab(gen: gen, delay: 0.3)
        }
    }

    private func updateTracks(_ tracks: [Any?]) {
        var foundVideo = false
        var foundAlbumArt = false
        for item in tracks {
            guard let track = item as? [String: Any?] else { continue }
            if (track["type"] as? String) == "video" {
                if (track["image"] as? Bool) == true {
                    if (track["albumart"] as? Bool) == true {
                        foundAlbumArt = true
                    }
                } else {
                    foundVideo = true
                }
            }
        }
        let trackTypeChanged = (hasVideoTrack != foundVideo || hasAlbumArtTrack != foundAlbumArt)
        hasVideoTrack = foundVideo
        hasAlbumArtTrack = foundAlbumArt
        if trackTypeChanged {
            scheduleInfoCenterUpdate()
        }

        if let p = path, p != currentMediaPath {
            resetArtworkForNewPath(p)
        }

        let gen = coverGen
        let mediaPath = path
        queue.async { [weak self] in
            self?.generateCover(tracks: tracks, mediaPath: mediaPath, gen: gen)
        }

        if cover == nil && !thumbIsBright && (hasVideoTrack || hasAlbumArtTrack) &&
           videoWidth > 0 && !ytFetchInFlight && !qlFetchInFlight && !grabInFlight &&
           grabWorkItem == nil && grabAttempt < Self.maxGrabAttempts
        {
            scheduleVideoFrameGrab(gen: gen, delay: 0.3)
        }
    }

    private func generateCover(tracks: [Any?], mediaPath: String?, gen: UInt64) {
        var imageCoverPath: String?
        var externalCoverPath: String?

        for item in tracks {
            guard let track = item as? [String: Any?] else { continue }
            if (track["image"] as? Bool) == true {
                if track["external"] as? Bool == false && track["albumart"] as? Bool == false && imageCoverPath == nil {
                    imageCoverPath = mediaPath
                    continue
                }
                if let filename = track["external-filename"] as? String, externalCoverPath == nil {
                    externalCoverPath = filename
                    continue
                }
            }
        }

        guard let resolvedPath = imageCoverPath ?? externalCoverPath else { return }

        var image = NSImage(contentsOf: URL(fileURLWithPath: resolvedPath))
        if let url = URL(string: resolvedPath), image == nil {
            image = NSImage(contentsOf: url)
        }
        guard let loadedImage = image else { return }

        DispatchQueue.main.async { [weak self] in
            guard let self = self, self.coverGen == gen else { return }
            if self.coverPath == resolvedPath && self.cover != nil { return }
            self.coverPath = resolvedPath
            self.cover = loadedImage
        }
    }

    private func extractYouTubeID(from rawPath: String) -> String? {
        var urlStr = rawPath
        if urlStr.hasPrefix("ytdl://") {
            urlStr = String(urlStr.dropFirst("ytdl://".count))
        }
        guard let comps = URLComponents(string: urlStr),
              var host = comps.host?.lowercased()
        else { return nil }

        for prefix in ["www.", "m.", "music."] where host.hasPrefix(prefix) {
            host = String(host.dropFirst(prefix.count))
        }

        var vid: String?
        if host == "youtu.be" {
            vid = comps.path.split(separator: "/").first.map(String.init)
        } else if host == "youtube.com" || host == "youtube-nocookie.com" {
            let p = comps.path
            if p.hasPrefix("/playlist") || p.hasPrefix("/channel") || p.hasPrefix("/@") || p.hasPrefix("/c/") {
                return nil
            }
            if let qv = comps.queryItems?.first(where: { $0.name == "v" })?.value {
                vid = qv
            } else {
                let parts = p.split(separator: "/").map(String.init)
                if parts.count >= 2 && ["shorts", "live", "embed", "v"].contains(parts[0]) {
                    vid = parts[1]
                }
            }
        }

        guard let id = vid, id.count == 11 else { return nil }
        let valid = CharacterSet(charactersIn: "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-")
        guard id.unicodeScalars.allSatisfy({ valid.contains($0) }) else { return nil }
        return id
    }

    private func fetchYouTubeThumb(videoID: String, gen: UInt64) {
        let candidates = [
            "https://i.ytimg.com/vi/\(videoID)/maxresdefault.jpg",
            "https://i.ytimg.com/vi/\(videoID)/sddefault.jpg",
            "https://i.ytimg.com/vi/\(videoID)/hqdefault.jpg"
        ]
        ytFetchInFlight = true
        fetchYouTubeThumbCandidate(urls: candidates, index: 0, gen: gen)
    }

    private func fetchYouTubeThumbCandidate(urls: [String], index: Int, gen: UInt64) {
        guard coverGen == gen else { return }
        guard index < urls.count, let url = URL(string: urls[index]) else {
            ytFetchInFlight = false
            if cover == nil && !thumbIsBright && videoWidth > 0 {
                scheduleVideoFrameGrab(gen: gen, delay: 0.25)
            }
            return
        }

        let task = thumbURLSession.dataTask(with: url) { [weak self] data, response, error in
            guard let self = self else { return }
            let statusCode = (response as? HTTPURLResponse)?.statusCode ?? 0
            if error == nil, statusCode == 200, let data = data,
               let cgImage = self.decodeCGImage(from: data), cgImage.width > 200
            {
                let cropped = self.cropLetterboxed16x9IfNeeded(cgImage)
                let nsImg = NSImage(cgImage: cropped, size: NSSize(width: cropped.width, height: cropped.height))
                DispatchQueue.main.async {
                    guard self.coverGen == gen else { return }
                    self.ytFetchInFlight = false
                    self.activeURLTask = nil
                    self.thumbIsBright = true
                    self.coverThumb = nsImg
                }
                return
            }

            DispatchQueue.main.async {
                guard self.coverGen == gen else { return }
                self.activeURLTask = nil
                self.fetchYouTubeThumbCandidate(urls: urls, index: index + 1, gen: gen)
            }
        }
        activeURLTask = task
        task.resume()
    }

    private func fetchQuickLookThumb(path: String, gen: UInt64) {
        qlFetchInFlight = true
        let request = QLThumbnailGenerator.Request(
            fileAt: URL(fileURLWithPath: path),
            size: CGSize(width: 640, height: 640),
            scale: 1,
            representationTypes: .thumbnail
        )
        QLThumbnailGenerator.shared.generateBestRepresentation(for: request) { [weak self] thumbnail, _ in
            guard let self = self else { return }
            if let thumbnail = thumbnail, thumbnail.type == .thumbnail {
                let cgImg = thumbnail.cgImage
                let bright = self.isCGImageBright(cgImg)
                let nsImg = NSImage(cgImage: cgImg, size: NSSize(width: cgImg.width, height: cgImg.height))
                DispatchQueue.main.async {
                    guard self.coverGen == gen else { return }
                    self.qlFetchInFlight = false
                    if bright {
                        self.thumbIsBright = true
                        self.coverThumb = nsImg
                    } else {
                        if self.coverThumb == nil {
                            self.coverThumb = nsImg
                        }
                        if self.videoWidth > 0 {
                            self.scheduleVideoFrameGrab(gen: gen, delay: 0.35)
                        }
                    }
                }
                return
            }

            DispatchQueue.main.async {
                guard self.coverGen == gen else { return }
                self.qlFetchInFlight = false
                if self.cover == nil && !self.thumbIsBright && self.videoWidth > 0 {
                    self.scheduleVideoFrameGrab(gen: gen, delay: 0.3)
                }
            }
        }
    }

    private func scheduleVideoFrameGrab(gen: UInt64, delay: TimeInterval) {
        guard coverGen == gen, cover == nil, !thumbIsBright, !grabInFlight, videoWidth > 0 else { return }
        grabWorkItem?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self = self, self.coverGen == gen else { return }
            self.grabWorkItem = nil
            self.requestVideoFrameGrab(gen: gen)
        }
        grabWorkItem = work
        DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work)
    }

    private func requestVideoFrameGrab(gen: UInt64) {
        guard coverGen == gen, cover == nil, !thumbIsBright, !grabInFlight,
              videoWidth > 0, grabAttempt < Self.maxGrabAttempts else { return }
        guard let event = event else { return }

        grabInFlight = true
        grabAttempt += 1
        lastGrabPos = position

        event.commandAsync(["screenshot-raw", "thumbnail", "rgba"]) { [weak self] error, resultNode in
            guard let self = self else { return }
            guard self.coverGen == gen else { return }

            guard error >= 0,
                  let nodePtr = resultNode,
                  let rawFrame = self.extractRawFrame(from: nodePtr.pointee)
            else {
                self.grabInFlight = false
                if self.grabAttempt < Self.maxGrabAttempts && self.cover == nil && !self.thumbIsBright {
                    self.scheduleVideoFrameGrab(gen: gen, delay: 1.5)
                }
                return
            }

            self.queue.async {
                let (avgLuma, maxLuma) = self.measureRGBALuma(
                    data: rawFrame.data,
                    width: rawFrame.width,
                    height: rawFrame.height,
                    stride: rawFrame.stride
                )
                let isBright = !(avgLuma < 14.0 && maxLuma < 28.0)
                let nsImg = self.makeNSImageFromRGBA(
                    data: rawFrame.data,
                    width: rawFrame.width,
                    height: rawFrame.height,
                    stride: rawFrame.stride
                )

                DispatchQueue.main.async {
                    guard self.coverGen == gen else { return }
                    self.grabInFlight = false
                    if let img = nsImg {
                        if isBright || self.grabAttempt >= Self.maxGrabAttempts {
                            self.thumbIsBright = true
                            self.coverThumb = img
                        } else {
                            self.coverThumb = img
                            self.scheduleVideoFrameGrab(gen: gen, delay: 2.5)
                        }
                    } else if self.grabAttempt < Self.maxGrabAttempts {
                        self.scheduleVideoFrameGrab(gen: gen, delay: 1.5)
                    }
                }
            }
        }
    }

    private struct RawFrame {
        let width: Int
        let height: Int
        let stride: Int
        let data: Data
    }

    private func extractRawFrame(from node: mpv_node) -> RawFrame? {
        guard node.format == MPV_FORMAT_NODE_MAP, let listPtr = node.u.list else { return nil }
        let count = Int(listPtr.pointee.num)
        guard let keys = listPtr.pointee.keys, let values = listPtr.pointee.values else { return nil }

        var w = 0
        var h = 0
        var stride = 0
        var bytes: Data?

        for i in 0..<count {
            guard let keyPtr = keys[i] else { continue }
            let key = String(cString: keyPtr)
            let val = values[i]
            switch key {
            case "w":
                if val.format == MPV_FORMAT_INT64 { w = Int(val.u.int64) }
            case "h":
                if val.format == MPV_FORMAT_INT64 { h = Int(val.u.int64) }
            case "stride":
                if val.format == MPV_FORMAT_INT64 { stride = Int(val.u.int64) }
            case "data":
                if val.format == MPV_FORMAT_BYTE_ARRAY, let ba = val.u.ba, let ptr = ba.pointee.data, ba.pointee.size > 0 {
                    bytes = Data(bytes: ptr, count: ba.pointee.size)
                }
            default:
                break
            }
        }

        guard w > 1, h > 1, stride >= w * 4, let data = bytes, data.count >= stride * h else { return nil }
        return RawFrame(width: w, height: h, stride: stride, data: data)
    }

    private func measureRGBALuma(data: Data, width: Int, height: Int, stride: Int) -> (avg: Double, max: Double) {
        let cols = 16
        let rows = 16
        var sum = 0.0
        var peak = 0.0
        var samples = 0

        data.withUnsafeBytes { rawBuf in
            guard let ptr = rawBuf.baseAddress?.assumingMemoryBound(to: UInt8.self) else { return }
            for r in 0..<rows {
                let y = min(height - 1, (r * height) / rows + height / (rows * 2))
                let rowBase = y * stride
                for c in 0..<cols {
                    let x = min(width - 1, (c * width) / cols + width / (cols * 2))
                    let off = rowBase + x * 4
                    let luma = 0.2126 * Double(ptr[off]) + 0.7152 * Double(ptr[off + 1]) + 0.0722 * Double(ptr[off + 2])
                    sum += luma
                    if luma > peak { peak = luma }
                    samples += 1
                }
            }
        }
        return samples > 0 ? (sum / Double(samples), peak) : (0, 0)
    }

    private func makeNSImageFromRGBA(data: Data, width: Int, height: Int, stride: Int) -> NSImage? {
        guard let provider = CGDataProvider(data: data as CFData),
              let cs = CGColorSpace(name: CGColorSpace.sRGB),
              let cgImage = CGImage(
                width: width,
                height: height,
                bitsPerComponent: 8,
                bitsPerPixel: 32,
                bytesPerRow: stride,
                space: cs,
                bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.noneSkipLast.rawValue),
                provider: provider,
                decode: nil,
                shouldInterpolate: true,
                intent: .defaultIntent
              )
        else { return nil }
        return NSImage(cgImage: cgImage, size: NSSize(width: width, height: height))
    }

    private func decodeCGImage(from data: Data) -> CGImage? {
        guard let src = CGImageSourceCreateWithData(data as CFData, nil) else { return nil }
        return CGImageSourceCreateImageAtIndex(src, 0, nil)
    }

    private func sample32x32RGBA(_ image: CGImage) -> [UInt8]? {
        let w = 32
        let h = 32
        var buf = [UInt8](repeating: 0, count: w * h * 4)
        guard let cs = CGColorSpace(name: CGColorSpace.sRGB),
              let ctx = CGContext(
                data: &buf,
                width: w,
                height: h,
                bitsPerComponent: 8,
                bytesPerRow: w * 4,
                space: cs,
                bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue
              )
        else { return nil }
        ctx.draw(image, in: CGRect(x: 0, y: 0, width: w, height: h))
        return buf
    }

    private func isCGImageBright(_ image: CGImage) -> Bool {
        guard let buf = sample32x32RGBA(image) else { return true }
        var sum = 0.0
        var peak = 0.0
        for i in stride(from: 0, to: buf.count, by: 4) {
            let luma = 0.2126 * Double(buf[i]) + 0.7152 * Double(buf[i + 1]) + 0.0722 * Double(buf[i + 2])
            sum += luma
            if luma > peak { peak = luma }
        }
        let avg = sum / Double(32 * 32)
        return !(avg < 14.0 && peak < 28.0)
    }

    private func cropLetterboxed16x9IfNeeded(_ image: CGImage) -> CGImage {
        let w = image.width
        let h = image.height
        guard w > 0, h > 0 else { return image }
        let aspect = Double(w) / Double(h)
        // YouTube sddefault (640x480) & hqdefault (480x360) are 4:3 with black top/bottom letterbox bars
        guard abs(aspect - (4.0 / 3.0)) < 0.05 else { return image }

        let targetH = Int((Double(w) * 9.0 / 16.0).rounded())
        guard targetH > 0, targetH < h else { return image }
        let barH = (h - targetH) / 2
        guard barH >= 16 else { return image }

        // Verify top and bottom bars are actually dark letterbox bars before cropping
        let sampleW = 32
        let sampleH = 32
        guard let buf = sample32x32RGBA(image) else { return image }

        let bandRows = max(2, Int((Double(barH) / Double(h) * Double(sampleH)).rounded(.down)))
        var barSum = 0.0
        var barCount = 0
        for row in [0..<bandRows, (sampleH - bandRows)..<sampleH] {
            for y in row {
                for x in 0..<sampleW {
                    let off = (y * sampleW + x) * 4
                    barSum += 0.2126 * Double(buf[off]) + 0.7152 * Double(buf[off + 1]) + 0.0722 * Double(buf[off + 2])
                    barCount += 1
                }
            }
        }
        guard barCount > 0, (barSum / Double(barCount)) < 14.0 else { return image }

        let cropRect = CGRect(x: 0, y: barH, width: w, height: targetH)
        return image.cropping(to: cropRect) ?? image
    }

    lazy var keyHandler: ConfigHandler = { [weak self] event in
        guard let self = self, let config = self.configs[event.command] else {
            return .commandFailed
        }

        var state = config.state
        if config.type == .repeatable {
            state = config.state == .keyDown ? .keyUp : .keyDown
            self.configs[event.command]?.state = state
        }
        self.input.put(key: config.key, type: state)

        return .success
    }

    lazy var seekHandler: ConfigHandler = { [weak self] event in
        guard let self = self, let posEvent = event as? MPChangePlaybackPositionCommandEvent else {
            return .commandFailed
        }

        let cmd = String(format: "seek %.02f absolute", posEvent.positionTime)
        return self.input.command(cmd) ? .success : .commandFailed
    }

    func handle(event: EventHelper.Event) {
        switch event.name {
        case "time-pos":
            let newPos = max(event.int ?? 0, 0)
            position = newPos
            // macOS extrapolates elapsed playback time from rate; only publish on real seeks
            // (coalesced by 0.35s so scrubbing doesn't flood mediaremoted over XPC).
            let elapsed = lastPublishedPaused ? 0.0 : max(0.0, CACurrentMediaTime() - lastPublishedAt) * lastPublishedRate
            let predicted = lastPublishedPos + elapsed
            if lastPublishedAt == 0 || abs(Double(newPos) - predicted) >= 2.0 {
                scheduleCoalescedSeekPublish()
            }
            if cover == nil && !thumbIsBright && hasVideoTrack && videoWidth > 0 &&
               !ytFetchInFlight && !qlFetchInFlight && !grabInFlight &&
               grabWorkItem == nil && grabAttempt < Self.maxGrabAttempts &&
               lastGrabPos >= 0 && abs(newPos - lastGrabPos) >= 3
            {
                scheduleVideoFrameGrab(gen: coverGen, delay: 0.15)
            }
        case "pause": isPaused = event.bool ?? false
        case "duration": duration = event.int ?? 0
        case "speed": rate = event.double ?? 1
        case "media-title": title = event.string ?? ""
        case "chapter-metadata/title": chapter = event.string
        case "metadata/by-key/album": album = event.string
        case "metadata/by-key/artist": artist = event.string
        case "path":
            path = event.string
            if path != currentMediaPath {
                resetArtworkForNewPath(path)
            }
        case "video-params/w":
            let newW = event.int ?? 0
            videoWidth = newW
            if newW > 0 && cover == nil && !thumbIsBright &&
               !ytFetchInFlight && !qlFetchInFlight && !grabInFlight &&
               grabWorkItem == nil && grabAttempt < Self.maxGrabAttempts
            {
                scheduleVideoFrameGrab(gen: coverGen, delay: 0.3)
            }
        case "track-list":
            updateTracks(event.array)
        default: break
        }
    }
}

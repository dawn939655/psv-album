import Cocoa
import Foundation

// MARK: - 数据

let rootDir: URL = URL(fileURLWithPath: NSHomeDirectory()).appendingPathComponent("Pictures/PSV截图")
let filesDir: URL = rootDir.appendingPathComponent("files")
let metaURL: URL = rootDir.appendingPathComponent("metadata.json")

struct Shot: Decodable {
    let game: String
    let ts: Int
    let file: String
    let token: String
}

struct Meta: Decodable {
    let updated: String?
    let items: [Shot]
}

func dateText(_ ms: Int) -> String {
    let d = Date(timeIntervalSince1970: Double(ms) / 1000.0)
    let f = DateFormatter()
    f.dateFormat = "yyyy-MM-dd HH:mm"
    return f.string(from: d)
}

final class Store {
    static let shared = Store()
    var all: [Shot] = []
    var updated: String = ""
    private var cache: [String: NSImage] = [:]

    func load() {
        guard let data = try? Data(contentsOf: metaURL),
              let m = try? JSONDecoder().decode(Meta.self, from: data) else {
            all = []
            return
        }
        all = m.items
        updated = m.updated ?? ""
    }

    func image(_ shot: Shot) -> NSImage? {
        if let c = cache[shot.token] { return c }
        let url = filesDir.appendingPathComponent(shot.file)
        guard let img = NSImage(contentsOf: url) else { return nil }
        cache[shot.token] = img
        return img
    }

    var games: [String] {
        var seen = Set<String>()
        var out: [String] = []
        for s in all where !seen.contains(s.game) {
            seen.insert(s.game)
            out.append(s.game)
        }
        return out.sorted()
    }
}

// MARK: - 单张缩略图

final class ShotItem: NSCollectionViewItem {
    static let id = NSUserInterfaceItemIdentifier("shot")
    var onOpen: ((Shot) -> Void)?
    var shot: Shot?

    private let thumb = NSImageView()
    private let name = NSTextField(labelWithString: "")
    private let time = NSTextField(labelWithString: "")

    override func loadView() {
        let box = NSView()
        box.wantsLayer = true
        box.layer?.cornerRadius = 10
        box.layer?.backgroundColor = NSColor(calibratedWhite: 0.12, alpha: 1).cgColor

        thumb.imageScaling = .scaleProportionallyUpOrDown
        thumb.wantsLayer = true
        thumb.layer?.cornerRadius = 8
        thumb.layer?.masksToBounds = true
        thumb.layer?.backgroundColor = NSColor(calibratedWhite: 0.05, alpha: 1).cgColor

        name.font = .systemFont(ofSize: 11, weight: .medium)
        name.textColor = NSColor(calibratedWhite: 0.92, alpha: 1)
        name.lineBreakMode = .byTruncatingTail

        time.font = .systemFont(ofSize: 10)
        time.textColor = NSColor(calibratedWhite: 0.55, alpha: 1)

        for v in [thumb, name, time] {
            v.translatesAutoresizingMaskIntoConstraints = false
            box.addSubview(v)
        }
        NSLayoutConstraint.activate([
            thumb.topAnchor.constraint(equalTo: box.topAnchor, constant: 8),
            thumb.leadingAnchor.constraint(equalTo: box.leadingAnchor, constant: 8),
            thumb.trailingAnchor.constraint(equalTo: box.trailingAnchor, constant: -8),
            thumb.heightAnchor.constraint(equalTo: thumb.widthAnchor, multiplier: 544.0 / 960.0),

            name.topAnchor.constraint(equalTo: thumb.bottomAnchor, constant: 6),
            name.leadingAnchor.constraint(equalTo: box.leadingAnchor, constant: 10),
            name.trailingAnchor.constraint(equalTo: box.trailingAnchor, constant: -10),

            time.topAnchor.constraint(equalTo: name.bottomAnchor, constant: 1),
            time.leadingAnchor.constraint(equalTo: name.leadingAnchor),
            time.trailingAnchor.constraint(equalTo: name.trailingAnchor)
        ])
        view = box
    }

    func configure(_ s: Shot) {
        shot = s
        thumb.image = Store.shared.image(s)
        name.stringValue = s.game
        time.stringValue = dateText(s.ts)
    }

    override var isSelected: Bool {
        didSet {
            view.layer?.borderWidth = isSelected ? 2 : 0
            view.layer?.borderColor = NSColor.controlAccentColor.cgColor
        }
    }

    override func mouseDown(with event: NSEvent) {
        if let s = shot { onOpen?(s) }
    }
}

// MARK: - 大图浏览

final class ViewerView: NSView {
    var shots: [Shot] = []
    var index: Int = 0
    var onClose: (() -> Void)?

    private var accum: CGFloat = 0
    private var picker: NSSharingServicePicker?

    private enum BarAction { case copy, save, share, reveal }
    private var barButtons: [(String, NSRect, BarAction)] = []
    private var pillRect: NSRect = .zero
    private var hudText: String = ""
    private var flashText: String?
    private var flashUntil: Date = .distantPast
    private var tracking: NSTrackingArea?

    private let hudFont = NSFont.systemFont(ofSize: 13, weight: .medium)
    private let btnFont = NSFont.systemFont(ofSize: 12, weight: .semibold)

    override var isOpaque: Bool { true }
    override var acceptsFirstResponder: Bool { true }

    override init(frame: NSRect) {
        super.init(frame: frame)
        wantsLayer = true
        layer?.backgroundColor = NSColor.black.cgColor
        addTrackingArea(NSTrackingArea(rect: .zero,
                                       options: [.mouseMoved, .mouseEnteredAndExited, .activeInKeyWindow, .inVisibleRect],
                                       owner: self, userInfo: nil))
    }

    required init?(coder: NSCoder) { fatalError() }

    func show(_ list: [Shot], at i: Int) {
        shots = list
        index = max(0, min(list.count - 1, i))
        refresh()
    }

    private var current: Shot? {
        guard index >= 0, index < shots.count else { return nil }
        return shots[index]
    }

    private func refresh() {
        guard let s = current else { return }
        hudText = "\(s.game)    \(dateText(s.ts))    \(index + 1) / \(shots.count)"
        layoutBar()
        needsDisplay = true
    }

    private func step(_ d: Int) {
        let n = index + d
        if n < 0 || n >= shots.count { return }
        index = n
        refresh()
    }

    // MARK: 底部工具条（全部手绘，避免系统按钮在无边框窗口里不显示）

    private func textWidth(_ s: String, _ f: NSFont) -> CGFloat {
        (s as NSString).size(withAttributes: [.font: f]).width
    }

    private func layoutBar() {
        let titles: [(String, BarAction)] = [("复制图片", .copy), ("存储为…", .save), ("分享…", .share), ("在访达中显示", .reveal)]
        var widths: [CGFloat] = titles.map { max(56, textWidth($0.0, btnFont) + 24) }
        let pillW = max(280, textWidth(hudText, hudFont) + 32)
        let gap: CGFloat = 10
        var total = pillW + 14
        for w in widths { total += w + gap }
        total -= gap
        var x = max(24, (bounds.width - total) / 2)
        let cy = barCenterY
        pillRect = NSRect(x: x, y: cy - 15, width: pillW, height: 30)
        x += pillW + 14
        barButtons = []
        for (i, t) in titles.enumerated() {
            let r = NSRect(x: x, y: cy - 13, width: widths[i], height: 26)
            barButtons.append((t.0, r, t.1))
            x += widths[i] + gap
        }
    }

    private var barCenterY: CGFloat { 40 }

    override func layout() {
        super.layout()
        layoutBar()
    }

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
    }

    override func resetCursorRects() {
        addCursorRect(NSRect(x: 0, y: 0, width: 40, height: bounds.height), cursor: .pointingHand)
        addCursorRect(NSRect(x: bounds.width - 40, y: 0, width: 40, height: bounds.height), cursor: .pointingHand)
        for (_, r, _) in barButtons { addCursorRect(r, cursor: .pointingHand) }
    }

    override func keyDown(with event: NSEvent) {
        if event.modifierFlags.contains(.command) {
            switch event.charactersIgnoringModifiers?.lowercased() {
            case "c": doCopy(); return
            case "s": doSave(); return
            default: break
            }
        }
        switch event.keyCode {
        case 53: onClose?()
        case 123: step(-1)
        case 124: step(1)
        default: super.keyDown(with: event)
        }
    }

    override func scrollWheel(with event: NSEvent) {
        if abs(event.scrollingDeltaX) > abs(event.scrollingDeltaY) {
            accum += event.scrollingDeltaX
            if accum <= -60 { step(1); accum = 0 }
            if accum >= 60 { step(-1); accum = 0 }
        }
    }

    override func mouseDown(with event: NSEvent) {
        window?.makeFirstResponder(self)
        let p = convert(event.locationInWindow, from: nil)
        for (_, r, a) in barButtons where r.insetBy(dx: -4, dy: -4).contains(p) {
            switch a {
            case .copy: doCopy()
            case .save: doSave()
            case .share: doShare()
            case .reveal: doReveal()
            }
            return
        }
        if event.clickCount >= 2 { onClose?(); return }
        if p.x < 60 { step(-1) } else if p.x > bounds.width - 60 { step(1) }
    }

    // MARK: 分享 / 保存

    private func imageOfCurrent() -> NSImage? {
        guard let s = current else { return nil }
        return Store.shared.image(s)
    }

    private func urlOfCurrent() -> URL? {
        guard let s = current else { return nil }
        return filesDir.appendingPathComponent(s.file)
    }

    private func suggestName() -> String {
        guard let s = current else { return "PSV截图.png" }
        var g = s.game.replacingOccurrences(of: "/", with: "_")
        g = g.replacingOccurrences(of: ":", with: "_")
        let d = Date(timeIntervalSince1970: Double(s.ts) / 1000.0)
        let f = DateFormatter()
        f.dateFormat = "yyyyMMdd_HHmmss"
        let ext = (s.file as NSString).pathExtension
        return "\(g)_\(f.string(from: d)).\(ext.isEmpty ? "png" : ext)"
    }

    private func doCopy() {
        guard let img = imageOfCurrent() else { return }
        let pb = NSPasteboard.general
        pb.clearContents()
        pb.writeObjects([img])
        flash("已复制图片，去微信聊天窗口按 ⌘V 粘贴发送")
    }

    private func doSave() {
        guard let url = urlOfCurrent() else { return }
        let panel = NSSavePanel()
        panel.nameFieldStringValue = suggestName()
        panel.canCreateDirectories = true
        panel.title = "存储这一张"
        panel.message = "选个位置，只存当前看的这一张"
        panel.directoryURL = FileManager.default.urls(for: .desktopDirectory, in: .userDomainMask).first
        guard let win = window else { return }
        panel.beginSheetModal(for: win) { resp in
            guard resp == .OK, let dst = panel.url else { return }
            try? FileManager.default.removeItem(at: dst)
            do {
                try FileManager.default.copyItem(at: url, to: dst)
                self.flash("已保存这一张：\(dst.lastPathComponent)")
            } catch {
                self.flash("保存失败：\(error.localizedDescription)")
            }
        }
    }

    private func doShare() {
        guard let img = imageOfCurrent() else { return }
        let items: [Any] = urlOfCurrent().map { [$0 as Any] } ?? [img]
        let p = NSSharingServicePicker(items: items)
        picker = p
        let anchor = barButtons.first(where: { if case .share = $0.2 { return true }; return false })?.1
            ?? NSRect(x: bounds.midX, y: barCenterY, width: 10, height: 10)
        p.show(relativeTo: anchor, of: self, preferredEdge: .maxY)
    }

    private func doReveal() {
        guard let url = urlOfCurrent() else { return }
        NSWorkspace.shared.activateFileViewerSelecting([url])
    }

    private func flash(_ text: String) {
        flashText = text
        flashUntil = Date().addingTimeInterval(1.8)
        needsDisplay = true
        DispatchQueue.main.asyncAfter(deadline: .now() + 1.9) { [weak self] in
            guard let self else { return }
            if Date() >= self.flashUntil { self.flashText = nil; self.needsDisplay = true }
        }
    }

    func debugAct(_ name: String) {
        switch name {
        case "copy": doCopy()
        case "save": doSave()
        case "share": doShare()
        case "reveal": doReveal()
        default: break
        }
    }

    // MARK: 绘制

    override func draw(_ dirtyRect: NSRect) {
        NSColor.black.setFill()
        bounds.fill()

        if let img = imageOfCurrent(), img.size.width > 0 {
            let avail = NSRect(x: 0, y: 88, width: bounds.width, height: bounds.height - 132)
            let sz = img.size
            let scale = min(avail.width / sz.width, avail.height / sz.height)
            let w = sz.width * scale, h = sz.height * scale
            let dst = NSRect(x: (bounds.width - w) / 2, y: avail.minY + (avail.height - h) / 2, width: w, height: h)
            img.draw(in: dst, from: .zero, operation: .copy, fraction: 1.0)
        }

        // 底部条
        NSColor(calibratedWhite: 0.06, alpha: 1).setFill()
        NSRect(x: 0, y: 0, width: bounds.width, height: 84).fill()
        NSColor(calibratedWhite: 1, alpha: 0.07).setFill()
        NSRect(x: 0, y: 84, width: bounds.width, height: 1).fill()

        // 胶囊
        if flashText != nil {
            NSColor(calibratedRed: 0.13, green: 0.55, blue: 0.30, alpha: 0.95).setFill()
        } else {
            NSColor(calibratedWhite: 1, alpha: 0.10).setFill()
        }
        NSBezierPath(roundedRect: pillRect, xRadius: 15, yRadius: 15).fill()
        let shown = flashText ?? hudText
        let color = NSColor(calibratedWhite: 0.96, alpha: 1)
        let attrs: [NSAttributedString.Key: Any] = [.font: hudFont, .foregroundColor: color]
        let ts = (shown as NSString).size(withAttributes: attrs)
        (shown as NSString).draw(at: NSPoint(x: pillRect.midX - ts.width / 2,
                                             y: pillRect.midY - ts.height / 2), withAttributes: attrs)

        // 按钮
        for (title, r, _) in barButtons {
            NSColor(calibratedWhite: 1, alpha: 0.14).setFill()
            NSBezierPath(roundedRect: r, xRadius: 7, yRadius: 7).fill()
            let ba: [NSAttributedString.Key: Any] = [.font: btnFont, .foregroundColor: NSColor(calibratedWhite: 0.93, alpha: 1)]
            let bs = (title as NSString).size(withAttributes: ba)
            (title as NSString).draw(at: NSPoint(x: r.midX - bs.width / 2, y: r.midY - bs.height / 2), withAttributes: ba)
        }

        // 左右提示箭头
        let arrow = NSColor(calibratedWhite: 1, alpha: 0.22)
        let ay = 88 + (bounds.height - 132) / 2
        arrow.setFill()
        if index > 0 { drawArrow(at: NSPoint(x: 22, y: ay), right: false, color: arrow) }
        if index < shots.count - 1 { drawArrow(at: NSPoint(x: bounds.width - 22, y: ay), right: true, color: arrow) }
    }

    private func drawArrow(at p: NSPoint, right: Bool, color: NSColor) {
        let path = NSBezierPath()
        let s: CGFloat = 13
        if right {
            path.move(to: NSPoint(x: p.x - s / 2, y: p.y + s))
            path.line(to: NSPoint(x: p.x + s / 2, y: p.y))
            path.line(to: NSPoint(x: p.x - s / 2, y: p.y - s))
        } else {
            path.move(to: NSPoint(x: p.x + s / 2, y: p.y + s))
            path.line(to: NSPoint(x: p.x - s / 2, y: p.y))
            path.line(to: NSPoint(x: p.x + s / 2, y: p.y - s))
        }
        path.lineWidth = 2.5
        path.lineCapStyle = .round
        color.setStroke()
        path.stroke()
    }
}

final class ViewerWindow: NSWindow {
    var viewer: ViewerView!
    init(shots: [Shot], at i: Int) {
        let screen = NSScreen.main?.frame ?? NSRect(x: 0, y: 0, width: 1280, height: 800)
        super.init(contentRect: screen, styleMask: [.borderless], backing: .buffered, defer: false)
        isOpaque = true
        isReleasedWhenClosed = false
        backgroundColor = .black
        level = .normal
        collectionBehavior = [.fullScreenAuxiliary]
        viewer = ViewerView(frame: screen)
        viewer.show(shots, at: i)
        viewer.onClose = { [weak self] in self?.orderOut(nil); self?.close() }
        contentView = viewer
        makeKeyAndOrderFront(nil)
        if let act = ProcessInfo.processInfo.environment["PSV_ALBUM_DEBUG_ACT"] {
            let vv = viewer!
            DispatchQueue.main.asyncAfter(deadline: .now() + 1.2) { vv.debugAct(act) }
        }
        makeFirstResponder(viewer)
            }
    override var canBecomeKey: Bool { true }
    override var canBecomeMain: Bool { true }
}

// MARK: - 主界面

final class AlbumVC: NSViewController, NSCollectionViewDataSource, NSCollectionViewDelegate {
    private var list: [Shot] = []
    private var filter = "全部游戏"
    private var collection: NSCollectionView!
    private var gamePopup: NSPopUpButton!
    private var countLabel: NSTextField!
    private var statusLabel: NSTextField!
    private var reloadButton: NSButton!
    private var viewerWin: ViewerWindow?
    private var syncing = false
    private let emptyLabel = NSTextField(labelWithString: "")

    override func loadView() {
        let v = NSView(frame: NSRect(x: 0, y: 0, width: 1180, height: 780))
        v.wantsLayer = true
        v.layer?.backgroundColor = NSColor(calibratedWhite: 0.07, alpha: 1).cgColor

        let title = NSTextField(labelWithString: "PSV 截图相册")
        title.font = .systemFont(ofSize: 19, weight: .bold)
        title.textColor = .white

        countLabel = NSTextField(labelWithString: "")
        countLabel.font = .systemFont(ofSize: 12)
        countLabel.textColor = NSColor(calibratedWhite: 0.6, alpha: 1)

        gamePopup = NSPopUpButton(frame: NSRect(x: 0, y: 0, width: 170, height: 26), pullsDown: false)
        gamePopup.target = self
        gamePopup.action = #selector(gameChanged)
        gamePopup.addItem(withTitle: "全部游戏")

        reloadButton = NSButton(title: "更新图库", target: self, action: #selector(syncNow))
        reloadButton.bezelStyle = .rounded
        let folderButton = NSButton(title: "打开文件夹", target: self, action: #selector(openFolder))
        folderButton.bezelStyle = .rounded

        let layout = NSCollectionViewFlowLayout()
        layout.itemSize = NSSize(width: 256, height: 196)
        layout.minimumInteritemSpacing = 16
        layout.minimumLineSpacing = 18
        layout.sectionInset = NSEdgeInsets(top: 18, left: 18, bottom: 18, right: 18)

        collection = NSCollectionView()
        collection.collectionViewLayout = layout
        collection.dataSource = self
        collection.delegate = self
        collection.isSelectable = true
        collection.backgroundColors = [NSColor(calibratedWhite: 0.07, alpha: 1)]
        collection.register(ShotItem.self, forItemWithIdentifier: ShotItem.id)

        let scroll = NSScrollView()
        scroll.documentView = collection
        scroll.hasVerticalScroller = true
        scroll.drawsBackground = false
        scroll.autohidesScrollers = true

        statusLabel = NSTextField(labelWithString: "")
        statusLabel.font = .systemFont(ofSize: 11)
        statusLabel.textColor = NSColor(calibratedWhite: 0.5, alpha: 1)

        emptyLabel.font = .systemFont(ofSize: 13)
        emptyLabel.textColor = NSColor(calibratedWhite: 0.45, alpha: 1)
        emptyLabel.alignment = .center
        emptyLabel.isHidden = true

        let leftRow = NSStackView(views: [title, countLabel])
        leftRow.orientation = .horizontal
        leftRow.spacing = 10

        let rightRow = NSStackView(views: [gamePopup, reloadButton, folderButton])
        rightRow.orientation = .horizontal
        rightRow.spacing = 8

        // 先全部加进层级，再连约束，避免“没有共同祖先”导致崩/卡
        let all: [NSView] = [leftRow, rightRow, scroll, statusLabel, emptyLabel]
        for sub in all {
            sub.translatesAutoresizingMaskIntoConstraints = false
            v.addSubview(sub)
        }
        view = v

        NSLayoutConstraint.activate([
            leftRow.topAnchor.constraint(equalTo: v.topAnchor, constant: 16),
            leftRow.leadingAnchor.constraint(equalTo: v.leadingAnchor, constant: 20),
            leftRow.heightAnchor.constraint(equalToConstant: 30),

            rightRow.centerYAnchor.constraint(equalTo: leftRow.centerYAnchor),
            rightRow.trailingAnchor.constraint(equalTo: v.trailingAnchor, constant: -20),
            rightRow.leadingAnchor.constraint(greaterThanOrEqualTo: leftRow.trailingAnchor, constant: 12),

            scroll.topAnchor.constraint(equalTo: leftRow.bottomAnchor, constant: 14),
            scroll.leadingAnchor.constraint(equalTo: v.leadingAnchor),
            scroll.trailingAnchor.constraint(equalTo: v.trailingAnchor),
            scroll.bottomAnchor.constraint(equalTo: statusLabel.topAnchor, constant: -6),

            statusLabel.leadingAnchor.constraint(equalTo: v.leadingAnchor, constant: 22),
            statusLabel.trailingAnchor.constraint(equalTo: v.trailingAnchor, constant: -22),
            statusLabel.bottomAnchor.constraint(equalTo: v.bottomAnchor, constant: -10),
            statusLabel.heightAnchor.constraint(equalToConstant: 16),

            emptyLabel.centerXAnchor.constraint(equalTo: scroll.centerXAnchor),
            emptyLabel.centerYAnchor.constraint(equalTo: scroll.centerYAnchor)
        ])
    }

    override func viewDidLoad() {
        super.viewDidLoad()
        Store.shared.load()

        rebuildPopup()
        applyFilter()

        DispatchQueue.main.asyncAfter(deadline: .now() + 0.6) { [weak self] in
            guard let self = self else { return }
            let dbg = ProcessInfo.processInfo.environment["PSV_ALBUM_DEBUG_VIEWER"]
            if dbg == "2", !self.list.isEmpty {
                self.stressTest(3)
                return
            }
            if dbg != nil, !self.list.isEmpty {
                self.openViewer(at: 0)
                return
            }
            self.autoSyncIfStale()
        }
    }

    private func rebuildPopup() {
        let cur = filter
        gamePopup.removeAllItems()
        gamePopup.addItem(withTitle: "全部游戏")
        for g in Store.shared.games { gamePopup.addItem(withTitle: g) }
        if let i = (gamePopup.itemTitles.firstIndex(of: cur)) {
            gamePopup.selectItem(at: i)
        } else {
            filter = "全部游戏"
            gamePopup.selectItem(at: 0)
        }
    }

    private func applyFilter() {
        let all = Store.shared.all
        let isAll = filter.isEmpty || filter == "全部" || filter == "全部游戏"
        list = isAll ? all : all.filter { $0.game == filter }
        countLabel.stringValue = "共 \(all.count) 张 · 当前显示 \(list.count) 张"
        let up = Store.shared.updated
        if up.isEmpty {
            statusLabel.stringValue = "还没有同步过 —— 点右上角「更新图库」"
        } else {
            statusLabel.stringValue = "上次同步：\(up)　·　图片位置 ~/Pictures/PSV截图　·　双击大图后可用 ← → 或双指左右滑切换，ESC 退出"
        }
        collection.reloadData()
        emptyLabel.isHidden = !list.isEmpty
        emptyLabel.stringValue = all.isEmpty
            ? "还没有图片。点右上角「更新图库」，会从飞书把截图下载到本地。"
            : "这个游戏还没有截图。"
    }

    @objc private func gameChanged() {
        filter = gamePopup.titleOfSelectedItem ?? "全部游戏"
        applyFilter()
    }

    @objc private func openFolder() {
        try? FileManager.default.createDirectory(at: rootDir, withIntermediateDirectories: true)
        NSWorkspace.shared.open(rootDir)
    }

    private func autoSyncIfStale() {
        let up = Store.shared.updated
        if up.isEmpty { syncNow(); return }
        let f = DateFormatter()
        f.dateFormat = "yyyy-MM-dd HH:mm:ss"
        if let d = f.date(from: up), Date().timeIntervalSince(d) > 6 * 3600 {
            syncNow()
        }
    }

    @objc func syncNow() {
        if syncing { return }
        syncing = true
        reloadButton.isEnabled = false
        reloadButton.title = "同步中…"
        statusLabel.stringValue = "正在从飞书拉取列表与新图片…"

        guard let script = Bundle.main.path(forResource: "sync", ofType: "py") else {
            statusLabel.stringValue = "找不到同步脚本（App 包不完整）"
            finishSync()
            return
        }

        DispatchQueue.global().async {
            let p = Process()
            p.executableURL = URL(fileURLWithPath: "/usr/bin/python3")
            p.arguments = [script]
            let pipe = Pipe()
            p.standardOutput = pipe
            p.standardError = pipe
            var last = ""
            do {
                try p.run()
                let data = pipe.fileHandleForReading.readDataToEndOfFile()
                p.waitUntilExit()
                let out = String(data: data, encoding: .utf8) ?? ""
                for line in out.split(separator: "\n") where !line.isEmpty {
                    last = String(line)
                }
            } catch {
                last = "同步失败：\(error.localizedDescription)"
            }
            DispatchQueue.main.async {
                Store.shared.load()
                self.rebuildPopup()
                self.applyFilter()
                if !last.isEmpty { self.statusLabel.stringValue = last }
                self.finishSync()
            }
        }
    }

    private func finishSync() {
        syncing = false
        reloadButton.isEnabled = true
        reloadButton.title = "更新图库"
    }

    // MARK: 集合视图

    func collectionView(_ collectionView: NSCollectionView, numberOfItemsInSection section: Int) -> Int {
        list.count
    }

    func collectionView(_ collectionView: NSCollectionView, itemForRepresentedObjectAt indexPath: IndexPath) -> NSCollectionViewItem {
        let item = collectionView.makeItem(withIdentifier: ShotItem.id, for: indexPath) as! ShotItem
        let s = list[indexPath.item]
        item.configure(s)
        item.onOpen = { [weak self] shot in
            guard let self = self else { return }
            if let i = self.list.firstIndex(where: { $0.token == shot.token }) {
                self.openViewer(at: i)
            }
        }
        return item
    }

    private func stressTest(_ times: Int) {
        if times <= 0 {
            openViewer(at: 0)
            return
        }
        openViewer(at: 0)
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) { [weak self] in
            self?.viewerWin?.viewer.onClose?()
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.3) {
                self?.stressTest(times - 1)
            }
        }
    }

    private func openViewer(at i: Int) {
        guard !list.isEmpty, i >= 0, i < list.count else { return }
        viewerWin?.orderOut(nil)
        viewerWin?.close()
        viewerWin = nil

        let w = ViewerWindow(shots: list, at: i)
        w.viewer.onClose = { [weak self, weak w] in
            w?.orderOut(nil)
            w?.close()
            self?.viewerWin = nil
        }
        viewerWin = w
    }
}

// MARK: - App

final class AppDelegate: NSObject, NSApplicationDelegate {
    var win: NSWindow!
    var vc: AlbumVC!

    func applicationDidFinishLaunching(_ notification: Notification) {
        NSApp.setActivationPolicy(.regular)
        win = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 1180, height: 780),
                       styleMask: [.titled, .closable, .miniaturizable, .resizable],
                       backing: .buffered, defer: false)
        win.title = "PSV 截图相册"
        win.minSize = NSSize(width: 820, height: 560)
        win.appearance = NSAppearance(named: .darkAqua)
        vc = AlbumVC()
        win.contentViewController = vc

        win.center()
        win.makeKeyAndOrderFront(nil)
        win.orderFrontRegardless()
        NSApp.activate(ignoringOtherApps: true)
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }
}

let app = NSApplication.shared
let delegate = AppDelegate()
app.delegate = delegate
app.run()

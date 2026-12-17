import SwiftUI
import CryptoKit
import Compression

// No free-form text in this schema. A query, path or volume identifier cannot
// be passed as a diagnostic. Nothing leaves memory until the user copies it.
@MainActor final class IndexDiagnostics {
    static let shared = IndexDiagnostics()
    enum Event: String, Codable { case scan, query, patch, checkpoint, restore, failed, refresh }
    struct Entry: Encodable {
        let date: Date
        let event: Event
        let count: Int
        let milliseconds: Double
    }
    private var entries: [Entry] = []
    func record(_ event: Event, count: Int = 0, elapsed: Double = 0) {
        if entries.count == 64 { entries.removeFirst() }
        entries.append(Entry(date: Date(), event: event, count: count,
                             milliseconds: (elapsed * 1000).rounded() / 1000))
    }
    func json() -> String {
        let encoder = JSONEncoder()
        encoder.dateEncodingStrategy = .iso8601
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
        return String(decoding: (try? encoder.encode(entries)) ?? Data(), as: UTF8.self)
    }
    @objc func copySummary() {
        NSPasteboard.general.clearContents()
        NSPasteboard.general.setString(json(), forType: .string)
    }
}

struct VolumeCheckpoint: Sendable {
    struct Row: Codable, Equatable {
        var name, path: String
        var type: UInt8
        var size: UInt64
        var modified: Int
    }
    struct Block: Codable, Equatable {
        let hash: String
        let bytes: Int
    }
    struct Manifest: Codable, Identifiable {
        let id, root, scope: String
        let saved: Date
        let count: Int
        let blocks: [Block]
    }

    static func hash(_ data: Data) -> String {
        SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
    }
    static func key(_ value: String) -> String { hash(Data(value.utf8)) }
    static func valid(_ key: String) -> Bool { key.count == 64 && key.allSatisfy(\.isHexDigit) }
    let directory: URL
    private var fm: FileManager { .default }
    private func folder(_ id: String) -> URL { directory.appendingPathComponent(id) }

    func list() -> [Manifest] {
        let keys = (try? fm.contentsOfDirectory(atPath: directory.path)) ?? []
        return keys.filter(Self.valid).compactMap { id -> Manifest? in
            let url = folder(id).appendingPathComponent("manifest.json")
            guard let data = try? Data(contentsOf: url),
                  let manifest = try? JSONDecoder().decode(Manifest.self, from: data),
                  manifest.id == id, manifest.root.hasPrefix("/Volumes/"),
                  manifest.root.split(separator: "/").count == 2,
                  manifest.count > 0, manifest.blocks.allSatisfy({ Self.valid($0.hash) }) else { return nil }
            return manifest
        }.sorted { $0.saved > $1.saved }
    }

    func remove(_ id: String) throws {
        guard Self.valid(id) else { throw CocoaError(.fileReadInvalidFileName) }
        try fm.removeItem(at: folder(id))
    }

    // Immutable compressed chunks. A single atomic manifest swap publishes a
    // consistent generation. Failed writes leave the prior manifest readable.
    func save(id: String, root: String, scope: String, count: Int,
              read: (Int) throws -> [Row], validate: () -> Bool) throws -> Manifest {
        guard Self.valid(id), count > 0 else { throw CocoaError(.fileWriteUnknown) }
        let target = folder(id)
        try fm.createDirectory(at: target, withIntermediateDirectories: true,
                               attributes: [.posixPermissions: 0o700])
        let encoder = PropertyListEncoder()
        encoder.outputFormat = .binary
        var blocks: [Block] = []
        for start in stride(from: 0, to: count, by: 1024) {
            try autoreleasepool {
                let batch = try read(start)
                guard batch.count == min(1024, count - start),
                      batch.allSatisfy({ $0.path == root || $0.path.hasPrefix(root + "/") })
                else { throw CocoaError(.fileReadCorruptFile) }
                let raw = try encoder.encode(batch)
                guard raw.count <= 16 * 1024 * 1024 else { throw CocoaError(.fileWriteOutOfSpace) }
                let packed = try (raw as NSData).compressed(using: .lz4) as Data
                let key = Self.hash(packed)
                let url = target.appendingPathComponent(key)
                if !fm.fileExists(atPath: url.path) || (try? Data(contentsOf: url)) != packed {
                    try packed.write(to: url, options: .atomic)
                }
                blocks.append(Block(hash: key, bytes: raw.count))
            }
        }
        guard validate() else { throw CocoaError(.fileReadUnknown) }
        let next = Manifest(id: id, root: root, scope: scope, saved: Date(), count: count, blocks: blocks)
        let manifestURL = target.appendingPathComponent("manifest.json")
        if let data = try? Data(contentsOf: manifestURL),
           let old = try? JSONDecoder().decode(Manifest.self, from: data),
           old.id == id, old.root == root, old.scope == scope, old.count == count,
           old.blocks == blocks { return old }
        try JSONEncoder().encode(next).write(to: manifestURL, options: .atomic)
        let keep = Set(blocks.map(\.hash))
        for name in (try? fm.contentsOfDirectory(atPath: target.path)) ?? []
            where Self.valid(name) && !keep.contains(name) {
            try? fm.removeItem(at: target.appendingPathComponent(name))
        }
        return next
    }

    func load(_ manifest: Manifest, consume: (Row) throws -> Void) throws {
        guard Self.valid(manifest.id) else { throw CocoaError(.fileReadCorruptFile) }
        var count = 0
        for block in manifest.blocks {
            try autoreleasepool {
                guard Self.valid(block.hash), (1...16*1024*1024).contains(block.bytes) else {
                    throw CocoaError(.fileReadCorruptFile)
                }
                let url = folder(manifest.id).appendingPathComponent(block.hash)
                let packed = try Data(contentsOf: url)
                guard Self.hash(packed) == block.hash else { throw CocoaError(.fileReadCorruptFile) }
                let raw = try (packed as NSData).decompressed(using: .lz4) as Data
                guard raw.count == block.bytes else { throw CocoaError(.fileReadCorruptFile) }
                let rows = try PropertyListDecoder().decode([Row].self, from: raw)
                for row in rows {
                    guard (row.path == manifest.root || row.path.hasPrefix(manifest.root + "/")),
                          !row.name.contains("/"), !row.name.isEmpty else { throw CocoaError(.fileReadCorruptFile) }
                    try consume(row)
                    count += 1
                }
            }
        }
        guard count == manifest.count else { throw CocoaError(.fileReadCorruptFile) }
    }
}

#if !ARCHIVE_TEST
@MainActor final class VolumeLibrary: ObservableObject {
    static let shared = VolumeLibrary()
    struct Selection: Sendable {
        fileprivate var cached: [String: (Date, MEVolumeIndex)] = [:]
        var indexes: [MEVolumeIndex] = []
        var maskedRoots: [String] = []
    }
    struct Entry: Identifiable {
        let manifest: VolumeCheckpoint.Manifest
        let online, available: Bool
        var id: String { manifest.id }
    }
    @Published private(set) var entries: [Entry] = []
    @Published private(set) var busy = false
    @Published private(set) var failed = false
    @Published var enabled = UserDefaults.standard.bool(forKey: "volumes.keep") {
        didSet {
            UserDefaults.standard.set(enabled, forKey: "volumes.keep")
            synchronize()
        }
    }
    @Published var showOffline = UserDefaults.standard.object(forKey: "volumes.show") as? Bool ?? true {
        didSet {
            UserDefaults.standard.set(showOffline, forKey: "volumes.show")
            synchronize(write: false)
        }
    }
    private(set) var selection = Selection()
    private let queue = DispatchQueue(label: "MacEverything.volumes", qos: .utility)
    private var revision = 0
    private var scheduled: Task<Void, Never>?
    private var firstEdit: Date?
    private var disconnecting: Set<String> = []
    private var activeScope = ""
    private var store: VolumeCheckpoint {
        VolumeCheckpoint(directory: URL(fileURLWithPath: SearchViewModel.cacheDir)
            .appendingPathComponent("volume-checkpoints-v1", isDirectory: true))
    }

    private struct Mount: Sendable {
        let id, root: String
        let device: Int32

        nonisolated init?(_ url: URL) {
            let path = url.path
            guard path.hasPrefix("/Volumes/"), path.split(separator: "/").count == 2,
                  let info = try? url.resourceValues(forKeys: [.volumeUUIDStringKey, .volumeIsLocalKey,
                                                              .volumeURLForRemountingKey]),
                  let identity = FileIdentity.read(path) else { return nil }
            let key: String
            if info.volumeIsLocal == false, let server = info.volumeURLForRemounting,
               let host = server.host {
                key = "network|" + host + "|" + server.path
            } else if let uuid = info.volumeUUIDString { key = "uuid|" + uuid }
            else { return nil }
            id = VolumeCheckpoint.key(key)
            root = path
            device = identity.device
        }
    }

    func disconnect(_ path: String) {
        disconnecting.insert(path)
        synchronize(write: false)
    }

    func reconnect(_ path: String) {
        disconnecting.remove(path)
        synchronize()
    }

    func scheduleCheckpoint() {
        guard enabled else { return }
        if firstEdit == nil { firstEdit = Date() }
        guard scheduled == nil || Date().timeIntervalSince(firstEdit!) < 300 else { return }
        scheduled?.cancel()
        scheduled = Task { @MainActor [weak self] in
            do { try await Task.sleep(for: .seconds(30)) } catch { return }
            self?.scheduled = nil
            self?.firstEdit = nil
            self?.synchronize()
        }
    }

    func remove(_ id: String) {
        let disk = store
        queue.async {
            let ok = (try? disk.remove(id)) != nil
            Task { @MainActor in
                if ok { self.synchronize(write: false) } else { self.failed = true }
            }
        }
    }

    func synchronize(write: Bool = true) {
        let cfg = AppSettings.shared.snapshot
        let roots = cfg.indexRoots
        let scope = VolumeCheckpoint.key(([roots, cfg.excludedPaths, cfg.excludedPatterns].map {
            $0.sorted().joined(separator: "\u{0}")
        } + [String(cfg.indexHiddenFiles), String(cfg.indexSystemFiles),
             String(cfg.indexAppBundleContents)]).joined(separator: "\u{1}"))
        let disk = store, keep = enabled, show = enabled && showOffline
        let absent = disconnecting
        if activeScope != scope || !show {
            selection = Selection()
            activeScope = scope
        }
        let cached = selection.cached
        revision += 1
        let ticket = revision
        busy = true
        queue.async { [weak self] in
            let started = Date()
            let urls = FileManager.default.mountedVolumeURLs(includingResourceValuesForKeys: nil,
                                                              options: []) ?? []
            let mounted = urls.filter { !absent.contains($0.path) && $0.path.hasPrefix("/Volumes/") }
            let mounts = mounted.compactMap(Mount.init)
            let bridge = MacSearchBridge.shared()
            var errors = false
            var saved = 0
            let waiting = keep && write && bridge.isSyncing
            if keep && write && !waiting {
                for mount in mounts where roots.contains(where: {
                    $0 == "/" || $0 == "/Volumes" || $0 == mount.root ||
                    $0.hasPrefix(mount.root + "/")
                }) {
                    do {
                        guard let reader = bridge.volumeReader(mount.root), reader.count > 0 else { continue }
                        _ = try disk.save(id: mount.id, root: mount.root, scope: scope, count: Int(reader.count)) { offset in
                            guard let batch = reader.batch(at: UInt(offset)),
                                  batch.allSatisfy({ $0.device == mount.device }) else {
                                throw CocoaError(.fileReadUnknown)
                            }
                            return batch.map { .init(name: $0.name, path: $0.path, type: $0.type,
                                                     size: $0.size, modified: $0.modTime) }
                        } validate: {
                            let current = Mount(URL(fileURLWithPath: mount.root))
                            return current?.device == mount.device && current?.id == mount.id
                        }
                        saved += 1
                    } catch { errors = true }
                }
            }
            var entries: [Entry] = []
            var selected = Selection()
            var used = Set<String>()
            for manifest in disk.list() {
                let online = mounts.contains { $0.id == manifest.id }
                let occupied = mounted.contains { $0.path == manifest.root }
                let compatible = scope == manifest.scope && (online || !occupied)
                var available = compatible
                if !online && !occupied && keep {
                    selected.maskedRoots.append(manifest.root + "/")
                    if show && compatible && used.insert(manifest.root).inserted {
                        do {
                            if let (date, index) = cached[manifest.id], date == manifest.saved {
                                selected.cached[manifest.id] = (date, index)
                                selected.indexes.append(index)
                            } else {
                                let index = MEVolumeIndex()
                                try disk.load(manifest) { row in
                                    guard index.appendName(row.name, path: row.path, type: row.type,
                                                           size: row.size, modified: row.modified)
                                    else { throw CocoaError(.fileWriteUnknown) }
                                }
                                guard index.finish() else { throw CocoaError(.fileWriteUnknown) }
                                selected.indexes.append(index)
                                selected.cached[manifest.id] = (manifest.saved, index)
                            }
                        } catch { available = false; errors = true }
                    }
                }
                entries.append(Entry(manifest: manifest, online: online, available: available))
            }
            let result = (entries, selected, errors, saved)
            Task { @MainActor [weak self] in
                guard let self, ticket == self.revision else { return }
                let changed = !self.selection.maskedRoots.isEmpty || !result.1.maskedRoots.isEmpty ||
                    self.entries.contains(where: { !$0.online })
                self.entries = result.0
                self.selection = result.1
                self.failed = result.2
                self.busy = false
                if waiting { self.scheduleCheckpoint() }
                IndexDiagnostics.shared.record(result.2 ? .failed : (result.3 > 0 ? .checkpoint : .restore),
                    count: result.3 > 0 ? result.3 : result.1.indexes.count,
                    elapsed: Date().timeIntervalSince(started) * 1000)
                if changed { NotificationCenter.default.post(name: .searchServiceDidRefresh, object: nil) }
            }
        }
    }
}
#endif

import Foundation
import Darwin

struct FileIdentity: Equatable, Sendable {
    let device: Int32
    let inode: UInt64

    init?(device: Int32, inode: UInt64) {
        guard inode != 0 else { return nil }
        self.device = device
        self.inode = inode
    }

    static func read(_ path: String) -> Self? {
        var info = stat()
        guard lstat(path, &info) == 0 else { return nil }
        return Self(device: info.st_dev, inode: info.st_ino)
    }

    // lstat checks the directory entry itself, including when it is a symlink.
    func verify(_ path: String) throws {
        guard Self.read(path) == self else { throw CocoaError(.fileReadNoSuchFile) }
    }
}

struct FileMutationGuard: Equatable {
    private let identity: FileIdentity
    private let volume: String?
    private let seconds: Int
    private let nanos: Int

    init?(_ path: String, expected: FileIdentity?) {
        var info = stat()
        guard let expected, lstat(path, &info) == 0,
              expected == FileIdentity(device: info.st_dev, inode: info.st_ino) else { return nil }
        identity = expected
        let parent = URL(fileURLWithPath: path).deletingLastPathComponent()
        volume = try? parent.resourceValues(forKeys: [.volumeUUIDStringKey]).volumeUUIDString
        seconds = info.st_ctimespec.tv_sec
        nanos = info.st_ctimespec.tv_nsec
    }
}

/// Filesystem operations shared by the destination picker and batch rename UI.
/// Existing destinations are never replaced or merged.
enum FileOperationPlan {
    struct Change: Sendable {
        let source: URL
        let destination: URL
    }

    struct Outcome: Sendable {
        var changes: [Change] = []
        var failures: [String] = []
    }

    static func topLevelSources(_ urls: [URL]) -> [URL] {
        let unique = Array(Set(urls.map { $0.standardizedFileURL.path })).sorted()
        return unique.filter { path in
            !unique.contains { ancestor in
                guard path.hasPrefix(ancestor + "/") else { return false }
                let values = try? URL(fileURLWithPath: ancestor).resourceValues(forKeys: [.isDirectoryKey, .isSymbolicLinkKey])
                return values?.isDirectory == true && values?.isSymbolicLink != true
            }
        }.map { URL(fileURLWithPath: $0) }
    }

    static func transfer(_ urls: [URL], to directory: URL, move: Bool, identities: [String: FileIdentity]? = nil) -> Outcome {
        var outcome = Outcome()
        let manager = FileManager.default
        for source in topLevelSources(urls) {
            let destination = directory.appendingPathComponent(source.lastPathComponent)
            do {
                let actualSource = source.resolvingSymlinksInPath().standardizedFileURL.path
                let actualDestination = destination.resolvingSymlinksInPath().standardizedFileURL.path
                guard actualDestination != actualSource,
                      !actualDestination.hasPrefix(actualSource + "/") else {
                    throw CocoaError(.fileWriteInvalidFileName)
                }
                if let identities {
                    guard let identity = identities[source.path] else { throw CocoaError(.fileReadNoSuchFile) }
                    try identity.verify(source.path)
                }
                if move {
                    try manager.moveItem(at: source, to: destination)
                } else {
                    try manager.copyItem(at: source, to: destination)
                }
                outcome.changes.append(Change(source: source, destination: destination))
            } catch {
                outcome.failures.append("\(source.path) → \(destination.path)\n\(error.localizedDescription)")
            }
        }
        return outcome
    }

    static func renameChanges(_ urls: [URL], find: String, replacement: String) throws -> [Change] {
        guard !find.isEmpty else { throw CocoaError(.fileWriteInvalidFileName) }
        var changes: [Change] = []
        var destinations: Set<String> = []
        for source in topLevelSources(urls) {
            let name = source.lastPathComponent.replacingOccurrences(of: find, with: replacement)
            guard name != source.lastPathComponent else { continue }
            guard !name.isEmpty, name != ".", name != "..", !name.contains("/"), !name.contains("\0") else {
                throw CocoaError(.fileWriteInvalidFileName)
            }
            let destination = source.deletingLastPathComponent().appendingPathComponent(name)
            guard destinations.insert(destination.path).inserted,
                  (try? FileManager.default.attributesOfItem(atPath: destination.path)) == nil else {
                throw CocoaError(.fileWriteFileExists, userInfo: [NSFilePathErrorKey: destination.path])
            }
            changes.append(Change(source: source, destination: destination))
        }
        return changes
    }

    static func rename(_ changes: [Change], identities: [String: FileIdentity]? = nil) -> Outcome {
        var outcome = Outcome()
        for change in changes {
            do {
                if let identities {
                    guard let identity = identities[change.source.path] else { throw CocoaError(.fileReadNoSuchFile) }
                    try identity.verify(change.source.path)
                }
                try FileManager.default.moveItem(at: change.source, to: change.destination)
                outcome.changes.append(change)
            } catch {
                outcome.failures.append("\(change.source.path)\n\(error.localizedDescription)")
            }
        }
        return outcome
    }
}

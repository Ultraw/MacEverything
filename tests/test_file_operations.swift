import Foundation

@main struct FileOperationTests {
    static func main() throws {
        let fm = FileManager.default
        let root = fm.temporaryDirectory.appendingPathComponent("mace-file-tests-\(UUID().uuidString)")
        try fm.createDirectory(at: root, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: root) }
        func folder(_ name: String) throws -> URL {
            let url = root.appendingPathComponent(name)
            try fm.createDirectory(at: url, withIntermediateDirectories: true)
            return url
        }
        func file(_ directory: URL, _ name: String, _ content: String = "original") throws -> URL {
            let url = directory.appendingPathComponent(name)
            try Data(content.utf8).write(to: url)
            return url
        }
        let source = try folder("source"), destination = try folder("destination")
        let a = try file(source, "a.txt"), b = try file(source, "b.txt")
        let copied = FileOperationPlan.transfer([a, b], to: destination, move: false)
        precondition(copied.changes.count == 2 && copied.failures.isEmpty)
        precondition(fm.fileExists(atPath: a.path) && fm.fileExists(atPath: b.path))
        let conflict = FileOperationPlan.transfer([a], to: destination, move: false)
        precondition(conflict.changes.isEmpty && conflict.failures.count == 1)
        precondition((try? String(contentsOf: destination.appendingPathComponent("a.txt"), encoding: .utf8)) == "original")
        let movedDir = try folder("moved")
        let moved = FileOperationPlan.transfer([a, b], to: movedDir, move: true)
        precondition(moved.changes.count == 2 && moved.failures.isEmpty)
        precondition(!fm.fileExists(atPath: a.path) && !fm.fileExists(atPath: b.path))
        let parent = try folder("parent"), child = try file(parent, "child.txt")
        precondition(FileOperationPlan.topLevelSources([parent, child, parent]).map(\.path) == [parent.standardizedFileURL.path])
        let nested = try folder("parent/nested")
        let selfCopy = FileOperationPlan.transfer([parent], to: nested, move: false)
        precondition(selfCopy.changes.isEmpty && selfCopy.failures.count == 1)
        let alias = root.appendingPathComponent("alias")
        try fm.createSymbolicLink(at: alias, withDestinationURL: nested)
        precondition(FileOperationPlan.transfer([parent], to: alias, move: true).changes.isEmpty)
        let movedParent = FileOperationPlan.transfer([parent, child], to: movedDir, move: true)
        precondition(movedParent.changes.count == 1 && movedParent.failures.isEmpty)
        precondition(fm.fileExists(atPath: movedDir.appendingPathComponent("parent/child.txt").path))
        let r1 = try file(source, "old_1.dwg"), r2 = try file(source, "old_2.dwg")
        let plan = try FileOperationPlan.renameChanges([r1,r2], find: "old_", replacement: "社区_")
        precondition(plan.count == 2)
        let renamed = FileOperationPlan.rename(plan)
        precondition(renamed.changes.count == 2 && renamed.failures.isEmpty)
        precondition((try? String(contentsOf: source.appendingPathComponent("社区_1.dwg"), encoding: .utf8)) == "original")
        let existing = try file(source,"new_1.dwg","keep")
        let old = try file(source,"old_1.dwg")
        do {
            _ = try FileOperationPlan.renameChanges([old], find: "old_", replacement: "new_")
            preconditionFailure("rename must reject an existing name")
        } catch {}
        precondition((try? String(contentsOf: existing, encoding: .utf8)) == "keep")
        for invalid in ["", ".", "..", "bad/name", "bad\0name"] {
            do {
                _ = try FileOperationPlan.renameChanges([old], find: "old_1.dwg", replacement: invalid)
                preconditionFailure("invalid filename accepted")
            } catch {}
        }
        let unmatched = try FileOperationPlan.renameChanges([old], find: "missing", replacement: "new")
        precondition(unmatched.isEmpty)
        let missing = source.appendingPathComponent("missing")
        let partial = FileOperationPlan.transfer([missing, old], to: destination, move: true)
        precondition(partial.changes.count == 1 && partial.failures.count == 1)
        let stale = try file(source, "retained.pdf")
        let expected = FileIdentity.read(stale.path)!
        let before = FileMutationGuard(stale.path, expected: expected)!
        let changes = try FileOperationPlan.renameChanges([stale], find: "retained", replacement: "moved")
        try fm.moveItem(at: stale, to: source.appendingPathComponent("retained-backup.pdf"))
        _ = try file(source, "retained.pdf", "replacement")
        precondition(FileMutationGuard(stale.path, expected: expected) == nil)
        precondition(FileMutationGuard(stale.path, expected: FileIdentity.read(stale.path)) != before)
        let staleIDs = [stale.path: expected]
        precondition(FileOperationPlan.rename(changes, identities: staleIDs).failures.count == 1)
        precondition(FileOperationPlan.transfer([stale], to: destination, move: true, identities: staleIDs).failures.count == 1)
        let preserved = try String(contentsOf: stale, encoding: .utf8)
        precondition(preserved == "replacement")
        print("PASS: reject same-path replacements in trash, rename and move")
        print("PASS: multi-file copy/move, contents, collision protection, nested selection, symlink destination, batch rename, validation, partial failures")
    }
}

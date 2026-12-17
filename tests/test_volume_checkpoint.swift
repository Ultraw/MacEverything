import Foundation

@main struct VolumeTests {
    @MainActor static func main() throws {
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        defer { try? FileManager.default.removeItem(at: directory) }
        let store = VolumeCheckpoint(directory: directory)
        let root = "/Volumes/Fixture"
        let id = VolumeCheckpoint.key("disk-a")
        var rows = (0..<1025).map {
            VolumeCheckpoint.Row(name: "design-\($0).dwg", path: root, type: 1, size: UInt64($0), modified: 42)
        }
        func save(_ key: String, commit: Bool = true) throws -> VolumeCheckpoint.Manifest {
            try store.save(id: key, root: root, scope: "example", count: rows.count,
                           read: { Array(rows.dropFirst($0).prefix(1024)) }, validate: { commit })
        }
        let first = try save(id)
        let other = try save(VolumeCheckpoint.key("disk-b"))
        precondition(store.list().count == 2)
        let same = try save(id)
        precondition(same.saved == first.saved)
        rows[1024].size = 100000
        do {
            _ = try save(id, commit: false)
            fatalError("interrupted commit must fail")
        } catch {}
        let previous = store.list().first { $0.id == id }!
        precondition(previous.blocks == first.blocks)
        let last = try save(id)
        precondition(first.blocks[0] == last.blocks[0] && first.blocks[1] != last.blocks[1])
        var loaded: [VolumeCheckpoint.Row] = []
        try store.load(last) { loaded.append($0) }
        precondition(loaded == rows)
        let file = directory.appendingPathComponent(id).appendingPathComponent(last.blocks[0].hash)
        try Data([0,1,2]).write(to: file)
        do {
            try store.load(last) { _ in }
            fatalError("corrupt block accepted")
        } catch {}
        try store.remove(id)
        precondition(store.list().map(\.id) == [other.id])
        try store.load(other) { _ in }
        do {
            try store.remove("..")
            fatalError("bad volume identifier accepted")
        } catch {}
        for i in 1...70 { IndexDiagnostics.shared.record(.patch, count: i) }
        let json = IndexDiagnostics.shared.json()
        let entries = try JSONSerialization.jsonObject(with: Data(json.utf8)) as! [[String: Any]]
        precondition(entries.count == 64 && entries.first?["count"] as? Int == 7)
        precondition(entries.allSatisfy { Set($0.keys) == ["date","event","count","milliseconds"] })
        print("PASS: isolated snapshots, incremental blocks, interrupted commit, integrity, diagnostic schema")
    }
}

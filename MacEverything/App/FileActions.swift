import AppKit
import SwiftUI

@MainActor
enum FileActions {
    static func open(_ item: FileItem) {
        guard item.canAccess else { NSSound.beep(); return }
        open(URL(fileURLWithPath: item.fullPath), isApplication: item.isApplication)
    }

    static func open(_ items: [FileItem]) {
        guard items.allSatisfy(\.canAccess) else { NSSound.beep(); return }
        for item in items {
            open(item)
        }
    }

    static func open(_ url: URL, isApplication: Bool = false) {
        (NSApp.keyWindow as? SearchPanel)?.orderOut(nil)
        let configuration = NSWorkspace.OpenConfiguration()
        let completion: @Sendable (NSRunningApplication?, Error?) -> Void = { _, error in
            guard let error else { return }
            AppLogger.error("FileActions", "Failed to open \(url.path): \(error.localizedDescription)")
            Task { @MainActor in
                NSSound.beep()
            }
        }

        if isApplication {
            NSWorkspace.shared.openApplication(
                at: url,
                configuration: configuration,
                completionHandler: completion
            )
        } else {
            NSWorkspace.shared.open(
                url,
                configuration: configuration,
                completionHandler: completion
            )
        }
    }

    static func open(_ urls: [URL], withApplicationAt applicationURL: URL) {
        guard !urls.isEmpty else { return }
        (NSApp.keyWindow as? SearchPanel)?.orderOut(nil)
        let configuration = NSWorkspace.OpenConfiguration()
        NSWorkspace.shared.open(
            urls,
            withApplicationAt: applicationURL,
            configuration: configuration
        ) { _, error in
            guard let error else { return }
            AppLogger.error(
                "FileActions",
                "Failed to open items with \(applicationURL.path): \(error.localizedDescription)"
            )
            Task { @MainActor in
                NSSound.beep()
            }
        }
    }

    static func applicationsThatCanOpen(_ urls: [URL]) -> [OpenWithApplication] {
        guard !urls.isEmpty else { return [] }
        let workspace = NSWorkspace.shared
        let pathSets = urls.map { url in
            Set(workspace.urlsForApplications(toOpen: url).map {
                $0.standardizedFileURL.path
            })
        }
        guard var commonPaths = pathSets.first else { return [] }
        for paths in pathSets.dropFirst() {
            commonPaths.formIntersection(paths)
        }
        return commonPaths.map { path in
            let url = URL(fileURLWithPath: path)
            return OpenWithApplication(
                url: url,
                name: FileManager.default.displayName(atPath: path)
            )
        }.sorted {
            let comparison = $0.name.localizedStandardCompare($1.name)
            return comparison == .orderedSame ? $0.url.path < $1.url.path : comparison == .orderedAscending
        }
    }

    static func showOpenWithMenu(for urls: [URL]) {
        let applications = applicationsThatCanOpen(urls)
        let menu = NSMenu()
        let handler = OpenWithMenuHandler(urls: urls)

        if applications.isEmpty {
            let item = NSMenuItem(title: L10n.tr("No Applications Found"), action: nil, keyEquivalent: "")
            item.isEnabled = false
            menu.addItem(item)
        } else {
            for application in applications {
                let item = NSMenuItem(
                    title: application.name,
                    action: #selector(OpenWithMenuHandler.open(_:)),
                    keyEquivalent: ""
                )
                item.target = handler
                item.representedObject = application.url
                item.image = NSWorkspace.shared.icon(forFile: application.url.path)
                menu.addItem(item)
            }
        }

        _ = withExtendedLifetime(handler) {
            menu.popUp(positioning: nil, at: NSEvent.mouseLocation, in: nil)
        }
    }

    static func revealInFinder(_ item: FileItem) {
        guard item.canAccess else { NSSound.beep(); return }
        revealInFinder(path: item.fullPath)
    }

    static func revealInFinder(path: String) {
        (NSApp.keyWindow as? SearchPanel)?.orderOut(nil)
        NSWorkspace.shared.selectFile(path, inFileViewerRootedAtPath: "")
    }

    static func revealInFinder(_ items: [FileItem]) {
        guard items.allSatisfy(\.canAccess) else { NSSound.beep(); return }
        guard !items.isEmpty else { return }
        (NSApp.keyWindow as? SearchPanel)?.orderOut(nil)
        NSWorkspace.shared.activateFileViewerSelecting(
            items.map { URL(fileURLWithPath: $0.fullPath) }
        )
    }

    static func openFolder(_ item: FileItem) {
        guard item.canAccess else { NSSound.beep(); return }
        open(URL(fileURLWithPath: item.fullPath))
    }

    static func openInTerminal(_ item: FileItem) {
        guard item.canAccess else { NSSound.beep(); return }
        let directory = item.isFolder ? item.fullPath : item.path
        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/usr/bin/open")
        process.arguments = ["-a", "Terminal", directory]
        do {
            try process.run()
        } catch {
            AppLogger.error("FileActions", "Failed to open Terminal: \(error.localizedDescription)")
            NSSound.beep()
        }
    }

    private static var isChangingFiles = false

    static func copyPaths(_ items: [FileItem]) {
        guard !items.isEmpty else { return }
        NSPasteboard.general.clearContents()
        NSPasteboard.general.setString(items.map(\.fullPath).joined(separator: "\n"), forType: .string)
    }

    static func transferFiles(_ items: [FileItem], move: Bool, onMoved: (([String]) -> Void)?) {
        guard !items.isEmpty, !isChangingFiles else { return }
        let picker = NSOpenPanel()
        picker.canChooseFiles = false
        picker.canChooseDirectories = true
        picker.canCreateDirectories = true
        picker.allowsMultipleSelection = false
        picker.message = L10n.tr(move ? "Choose a destination for moving the selected files" : "Choose a destination for copying the selected files")
        picker.prompt = L10n.tr(move ? "Move Here" : "Copy Here")
        guard picker.runModal() == .OK, let destination = picker.url else { return }
        let urls = items.map { URL(fileURLWithPath: $0.fullPath) }
        let identities = identitiesForOperation(items)
        runOperation({ FileOperationPlan.transfer(urls, to: destination, move: move, identities: identities) }) { changes in
            if move {
                for change in changes {
                    MacSearchBridge.shared().refreshRenamedPath(from: change.source.path, to: change.destination.path)
                }
                // A selected folder may also include selected descendants in the results.
                let removed = items.filter { item in
                    changes.contains { item.fullPath == $0.source.path || item.fullPath.hasPrefix($0.source.path + "/") }
                }.map(\.id)
                onMoved?(removed)
            }
        }
    }

    static func renameFiles(_ items: [FileItem], onRenamed: @escaping ([FileOperationPlan.Change]) -> Void) {
        guard !items.isEmpty, !isChangingFiles else { return }
        let alert = NSAlert()
        alert.messageText = L10n.tr("Batch Rename")
        alert.informativeText = L10n.tr("Replace text in the selected filenames. Review the preview before applying.")
        let fields = NSStackView()
        fields.orientation = .vertical
        fields.alignment = .leading
        fields.spacing = 8
        fields.frame = NSRect(x: 0, y: 0, width: 360, height: 100)
        let find = NSTextField(string: "")
        let replacement = NSTextField(string: "")
        find.placeholderString = L10n.tr("Find text")
        replacement.placeholderString = L10n.tr("Replace with (empty removes text)")
        for field in [find, replacement] {
            field.widthAnchor.constraint(equalToConstant: 360).isActive = true
            fields.addArrangedSubview(field)
        }
        alert.accessoryView = fields
        alert.addButton(withTitle: L10n.tr("Preview"))
        alert.addButton(withTitle: L10n.tr("Cancel"))
        alert.window.initialFirstResponder = find
        guard alert.runModal() == .alertFirstButtonReturn else { return }
        do {
            let changes = try FileOperationPlan.renameChanges(items.map { URL(fileURLWithPath: $0.fullPath) },
                                                             find: find.stringValue, replacement: replacement.stringValue)
            guard !changes.isEmpty else {
                showOperationFailures([L10n.tr("No filenames match the text.")])
                return
            }
            let preview = NSAlert()
            preview.messageText = L10n.tr("Rename %d Items", changes.count)
            preview.informativeText = changes.prefix(8).map {
                "\($0.source.path)\n→ \($0.destination.lastPathComponent)"
            }.joined(separator: "\n\n") + (changes.count > 8 ? "\n\n…" : "")
            preview.addButton(withTitle: L10n.tr("Rename"))
            preview.addButton(withTitle: L10n.tr("Cancel"))
            guard preview.runModal() == .alertFirstButtonReturn else { return }
            let identities = identitiesForOperation(items)
            runOperation({ FileOperationPlan.rename(changes, identities: identities) }, completion: onRenamed)
        } catch {
            showOperationFailures([error.localizedDescription])
        }
    }

    private static func runOperation(_ operation: @escaping @Sendable () -> FileOperationPlan.Outcome,
                                     completion: @escaping ([FileOperationPlan.Change]) -> Void) {
        guard !isChangingFiles else { return }
        isChangingFiles = true
        let panel = NSPanel(contentRect: NSRect(x: 0, y: 0, width: 320, height: 85),
                            styleMask: [.titled], backing: .buffered, defer: false)
        panel.title = L10n.tr("Processing files…")
        let indicator = NSProgressIndicator(frame: NSRect(x: 20, y: 30, width: 280, height: 16))
        indicator.style = .bar
        indicator.isIndeterminate = true
        indicator.startAnimation(nil)
        panel.contentView?.addSubview(indicator)
        let owner = NSApp.keyWindow
        if let owner { owner.beginSheet(panel) } else { panel.center(); panel.orderFront(nil) }
        Task {
            let outcome = await Task.detached(priority: .userInitiated, operation: operation).value
            if let owner { owner.endSheet(panel) }
            panel.orderOut(nil)
            isChangingFiles = false
            completion(outcome.changes)
            if !outcome.failures.isEmpty { showOperationFailures(outcome.failures) }
        }
    }

    private static func showOperationFailures(_ failures: [String]) {
        let alert = NSAlert()
        alert.messageText = L10n.tr("Some file operations could not be completed")
        alert.informativeText = failures.prefix(5).joined(separator: "\n\n")
            + (failures.count > 5 ? "\n\n… (\(failures.count))" : "")
        alert.runModal()
    }

    static func copyFiles(_ items: [FileItem]) {
        guard items.allSatisfy(\.canAccess) else { copyPaths(items); return }
        guard !items.isEmpty else { return }
        NSPasteboard.general.clearContents()
        NSPasteboard.general.writeObjects(items.map { NSURL(fileURLWithPath: $0.fullPath) })
    }

    static func copyFilenames(_ items: [FileItem]) {
        guard !items.isEmpty else { return }
        NSPasteboard.general.clearContents()
        NSPasteboard.general.setString(items.map(\.name).joined(separator: "\n"), forType: .string)
    }

    private static func identitiesForOperation(_ items: [FileItem]) -> [String: FileIdentity] {
        var values: [String: FileIdentity] = [:]
        for item in items where !item.offline { values[item.fullPath] = item.identity }
        return values
    }

    static func moveToTrash(_ items: [FileItem]) -> [String] {
        guard !items.isEmpty else { return [] }
        let stamps = items.map { FileMutationGuard($0.fullPath, expected: $0.offline ? nil : $0.identity) }
        guard !stamps.contains(nil) else {
            showOperationFailures([L10n.tr("File unavailable or replaced. Refresh the search and try again.")])
            return []
        }
        let alert = NSAlert()
        alert.messageText = L10n.tr("Move %d items to the Trash?", items.count)
        alert.informativeText = items.prefix(5).map(\.fullPath).joined(separator: "\n")
        alert.addButton(withTitle: L10n.tr("Move to Trash"))
        alert.addButton(withTitle: L10n.tr("Cancel")).keyEquivalent = "\u{1b}"
        guard alert.runModal() == .alertFirstButtonReturn else { return [] }
        var removed: [String] = []
        var failures: [String] = []
        for (item, stamp) in zip(items, stamps) {
            guard FileMutationGuard(item.fullPath, expected: item.identity) == stamp else {
                failures.append(item.name + " · " + L10n.tr("File unavailable or replaced. Refresh the search and try again."))
                continue
            }
            do {
                try FileManager.default.trashItem(at: URL(fileURLWithPath: item.fullPath), resultingItemURL: nil)
                removed.append(item.id)
            } catch { failures.append(item.name + " · " + error.localizedDescription) }
        }
        if !failures.isEmpty { showOperationFailures(failures) }
        return removed
    }

    static func quickLook(_ items: [FileItem]) {
        guard items.allSatisfy(\.canAccess) else { NSSound.beep(); return }
        QuickLookPreviewController.shared.open(
            urls: items.map { URL(fileURLWithPath: $0.fullPath) }
        )
    }
}

struct OpenWithApplication: Identifiable {
    let url: URL
    let name: String

    var id: String { url.path }
}

@MainActor
private final class OpenWithMenuHandler: NSObject {
    let urls: [URL]

    init(urls: [URL]) {
        self.urls = urls
    }

    @objc func open(_ sender: NSMenuItem) {
        guard let applicationURL = sender.representedObject as? URL else { return }
        FileActions.open(urls, withApplicationAt: applicationURL)
    }
}

struct OpenWithMenu: View {
    let urls: [URL]

    private var applications: [OpenWithApplication] {
        FileActions.applicationsThatCanOpen(urls)
    }

    var body: some View {
        let applications = applications
        Menu(L10n.tr("Open With...")) {
            if applications.isEmpty {
                Button(L10n.tr("No Applications Found")) {}
                    .disabled(true)
            } else {
                ForEach(applications) { application in
                    Button {
                        FileActions.open(urls, withApplicationAt: application.url)
                    } label: {
                        Label {
                            Text(application.name)
                        } icon: {
                            Image(nsImage: NSWorkspace.shared.icon(forFile: application.url.path))
                        }
                    }
                }
            }
        }
    }
}

struct FileItemContextMenu: View {
    let item: FileItem
    let actionItems: [FileItem]
    var onRename: (() -> Void)?
    var onDeleteItems: ((_ ids: [String]) -> Void)?

    var body: some View {
        if actionItems.contains(where: \.offline) {
            Button(L10n.tr("Copy Path")) { FileActions.copyPaths(actionItems) }
            Button(L10n.tr("Copy Filename")) { FileActions.copyFilenames(actionItems) }
        } else {
            onlineMenu
        }
    }

    @ViewBuilder private var onlineMenu: some View {
        Button(fileActionTitle("Open", multi: "Open %d Items", count: actionItems.count)) {
            FileActions.open(actionItems)
        }
        OpenWithMenu(urls: actionItems.map { URL(fileURLWithPath: $0.fullPath) })
        Button(fileActionTitle("Reveal in Finder", multi: "Reveal %d Items in Finder", count: actionItems.count)) {
            FileActions.revealInFinder(actionItems)
        }
        if item.isFolder && actionItems.count == 1 {
            Button(L10n.tr("Open Folder")) { FileActions.openFolder(item) }
        }
        Button(fileActionTitle("Quick Look", multi: "Quick Look %d Items", count: actionItems.count)) {
            FileActions.quickLook(actionItems)
        }
        Button(fileActionTitle("Rename", multi: "Rename %d Items", count: actionItems.count)) {
            if actionItems.count == 1, let onRename {
                onRename()
            } else {
                FileActions.renameFiles(actionItems) { changes in
                    for change in changes {
                        MacSearchBridge.shared().refreshRenamedPath(from: change.source.path, to: change.destination.path)
                    }
                    onDeleteItems?(changes.map { $0.source.path })
                }
            }
        }
        Divider()
        Button(fileActionTitle("Copy File", multi: "Copy %d Files", count: actionItems.count)) {
            FileActions.copyFiles(actionItems)
        }
        Button(L10n.tr("Copy to Folder…")) {
            FileActions.transferFiles(actionItems, move: false, onMoved: nil)
        }
        Button(L10n.tr("Move to Folder…")) {
            FileActions.transferFiles(actionItems, move: true, onMoved: onDeleteItems)
        }
        Button(fileActionTitle("Copy Path", multi: "Copy %d Full Paths", count: actionItems.count)) {
            FileActions.copyPaths(actionItems)
        }
        Button(fileActionTitle("Copy Filename", multi: "Copy %d Filenames", count: actionItems.count)) {
            FileActions.copyFilenames(actionItems)
        }
        Divider()
        Menu {
            ForEach(Array([( "Red", NSColor.systemRed), ("Orange", .systemOrange), ("Yellow", .systemYellow), ("Green", .systemGreen), ("Blue", .systemBlue), ("Purple", .systemPurple), ("Gray", .systemGray)].enumerated()), id: \.offset) { _, tag in
                Button { addTag(tag.0) } label: {
                    Label { Text(tag.0) } icon: { Image(nsImage: tagImage(tag.1)).renderingMode(.original) }
                        .labelStyle(.titleAndIcon)
                }
            }
            Button {
                let alert = NSAlert()
                alert.messageText = "Add Custom Tag"
                let input = NSTextField(frame: NSRect(x: 0, y: 0, width: 240, height: 24))
                alert.accessoryView = input
                alert.addButton(withTitle: "Add")
                alert.addButton(withTitle: "Cancel")
                if alert.runModal() == .alertFirstButtonReturn { addTag(input.stringValue) }
            } label: { Label("Custom Tag…", systemImage: "tag") }
                .labelStyle(.titleAndIcon)
        } label: {
            Label("Add Tag", systemImage: "tag")
        }
        .labelStyle(.titleAndIcon)
        Menu {
            let tags = Set(actionItems.flatMap { item in
                (try? URL(fileURLWithPath: item.fullPath).resourceValues(forKeys: [.tagNamesKey]).tagNames) ?? []
            }).sorted()
            if tags.isEmpty { Text("No Tags") }
            ForEach(tags, id: \.self) { tag in
                Button { removeTag(tag) } label: { Label(tag, systemImage: "tag") }
                    .labelStyle(.titleAndIcon)
            }
        } label: {
            Label("Remove Tag", systemImage: "tag.slash")
        }
        .labelStyle(.titleAndIcon)
        Divider()
        Button(L10n.tr("Open in Terminal")) { FileActions.openInTerminal(item) }
            .disabled(actionItems.count != 1)
        Button(role: .destructive) {
            let removed = FileActions.moveToTrash(actionItems)
            if !removed.isEmpty { onDeleteItems?(removed) }
        } label: {
            Text(fileActionTitle("Move to Trash", multi: "Move %d Items to Trash", count: actionItems.count))
        }
    }
    private func addTag(_ input: String) {
        let tag = input.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !tag.isEmpty else { return }
        var failures: [String] = []
        for item in actionItems {
            let url = URL(fileURLWithPath: item.fullPath)
            do {
                try item.verifyIdentity()
                let tags = try url.resourceValues(forKeys: [.tagNamesKey]).tagNames ?? []
                if !tags.contains(tag) { try (url as NSURL).setResourceValue(tags + [tag], forKey: .tagNamesKey) }
            } catch { failures.append("\(item.fullPath): \(error.localizedDescription)") }
        }
        if !failures.isEmpty {
            let alert = NSAlert()
            alert.messageText = "Some tags could not be added"
            alert.informativeText = failures.joined(separator: "\n")
            alert.runModal()
        }
    }

    private func removeTag(_ tag: String) {
        var failures: [String] = []
        for item in actionItems {
            let url = URL(fileURLWithPath: item.fullPath)
            do {
                try item.verifyIdentity()
                let tags = try url.resourceValues(forKeys: [.tagNamesKey]).tagNames ?? []
                if tags.contains(tag) { try (url as NSURL).setResourceValue(tags.filter { $0 != tag }, forKey: .tagNamesKey) }
            } catch { failures.append("\(item.fullPath): \(error.localizedDescription)") }
        }
        if !failures.isEmpty {
            let alert = NSAlert()
            alert.messageText = "Some tags could not be removed"
            alert.informativeText = failures.joined(separator: "\n")
            alert.runModal()
        }
    }

    private func tagImage(_ color: NSColor) -> NSImage {
        NSImage(size: NSSize(width: 16, height: 16), flipped: false) { _ in
            color.setFill()
            NSBezierPath(ovalIn: NSRect(x: 3, y: 3, width: 10, height: 10)).fill()
            return true
        }
    }

}

func fileActionTitle(_ single: String, multi: String, count: Int) -> String {
    count > 1 ? L10n.tr(multi, count) : L10n.tr(single)
}

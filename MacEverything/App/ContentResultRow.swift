import SwiftUI
import AppKit

struct ContentResultRow: View {
    let item: ContentFileItem
    let keyword: String
    var onDelete: (() -> Void)?
    @ObservedObject private var settings = AppSettings.shared
    @ObservedObject private var iconCache = FileIconCache.shared
    @EnvironmentObject private var theme: ThemeManager
    @State private var isHovered = false

    var body: some View {
        let measure = settings.showContentSnippets ? ResultRowMetrics.stackedHeight : ResultRowMetrics.effectiveHeight
        let rowHeight = measure(
            settings.resultRowHeight,
            theme.bodyNSFont.ascender - theme.bodyNSFont.descender + theme.bodyNSFont.leading
        )
        let iconSize = min(rowHeight - 8, 22)
        HStack(spacing: 10) {
            fileIcon(for: item.filePath)
                .resizable()
                .aspectRatio(contentMode: .fit)
                .frame(width: iconSize, height: iconSize)

            VStack(alignment: .leading, spacing: rowHeight < 40 ? 1 : 3) {
                HStack(spacing: 6) {
                    Text(item.fileName)
                        .font(theme.bodyFont)
                        .fontWeight(.medium)
                        .foregroundColor(theme.resolvedTextColor)
                        .lineLimit(1)
                        .help(item.fileName)

                    if settings.showPath {
                        Text(directoryPath(item.filePath))
                            .font(.caption)
                            .foregroundColor(.secondary)
                            .lineLimit(1)
                            .truncationMode(.middle)
                            .help(directoryPath(item.filePath))
                    }
                }

                if settings.showContentSnippets {
                    buildHighlightedText(text: item.snippet,
                                         ranges: contentSnippetRanges(in: item.snippet, keyword: keyword),
                                         font: .caption, color: .secondary, highlightColor: .accentColor)
                        .lineLimit(rowHeight < 60 ? 1 : 2)
                }
            }

            Spacer()
        }
        .frame(height: rowHeight)
        .clipped()
        .padding(.horizontal, 6)
        .background(
            RoundedRectangle(cornerRadius: 7, style: .continuous)
                .fill(isHovered ? Color.primary.opacity(0.055) : Color.clear)
        )
        .contentShape(Rectangle())
        .onHover { hovering in
            isHovered = hovering
        }
        .contextMenu {
            Button(L10n.tr("Open")) { openFile() }
            OpenWithMenu(urls: [URL(fileURLWithPath: item.filePath)])
            Button(L10n.tr("Reveal in Finder")) { revealInFinder() }
            Button(L10n.tr("Quick Look")) { quickLook() }
            Divider()
            Button(L10n.tr("Copy File")) { copyFile() }
            Button(L10n.tr("Copy Filename")) { copyFilename() }
            Divider()
            Button(L10n.tr("Open in Terminal")) { openInTerminal() }
            Button(role: .destructive) { trashFile() } label: {
                Text(L10n.tr("Move to Trash"))
            }
        }
        .onDrag {
            return NSItemProvider(object: NSURL(fileURLWithPath: item.filePath))
        }
        .background(
            ResultClickMonitor(enabled: true) { clickCount, modifiers in
                handleClick(clickCount: clickCount, modifiers: modifiers)
            }
        )
        .accessibilityIdentifier("contentResultRow")
    }

    private func directoryPath(_ fullPath: String) -> String {
        if let range = fullPath.range(of: "/", options: .backwards) {
            return String(fullPath[fullPath.startIndex..<range.lowerBound])
        }
        return fullPath
    }

    private func fileIcon(for path: String) -> Image {
        _ = iconCache.revision
        return Image(nsImage: iconCache.icon(forPath: path))
    }

    private func openFile() {
        FileActions.open(
            URL(fileURLWithPath: item.filePath),
            isApplication: item.filePath.lowercased().hasSuffix(".app")
        )
    }

    private func revealInFinder() {
        FileActions.revealInFinder(path: item.filePath)
    }

    private func openInFinder() {
        FileActions.open(URL(fileURLWithPath: directoryPath(item.filePath)))
    }

    private func handleClick(clickCount: Int, modifiers: NSEvent.ModifierFlags) {
        for action in ResultClickResolver.actions(
            clickCount: clickCount,
            modifiers: modifiers,
            supportsSelection: false
        ) {
            switch action {
            case .open:
                openFile()
            case .reveal:
                revealInFinder()
            case .selectExclusive, .selectRange, .toggleSelection:
                break
            }
        }
    }



    private func copyFile() {
        NSPasteboard.general.clearContents()
        NSPasteboard.general.writeObjects([NSURL(fileURLWithPath: item.filePath)])
    }

    private func copyFilename() {
        NSPasteboard.general.clearContents()
        NSPasteboard.general.setString(item.fileName, forType: .string)
    }

    private func trashFile() {
        let result = FileItem(id: item.filePath, index: 0, name: item.fileName,
            path: directoryPath(item.filePath), type: item.fileType, size: 0, modTime: 0, identity: item.identity)
        if !FileActions.moveToTrash([result]).isEmpty { onDelete?() }
    }

    private func openInTerminal() {
        let dirPath = (item.filePath as NSString).deletingLastPathComponent
        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/usr/bin/open")
        process.arguments = ["-a", "Terminal", dirPath]
        try? process.run()
    }

    private func quickLook() {
        QuickLookPreviewController.shared.open(urls: [URL(fileURLWithPath: item.filePath)])
    }
}

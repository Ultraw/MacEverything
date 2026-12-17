import SwiftUI
import AppKit

/// Finder-like icon-view cell for file search results. Shows a large thumbnail
/// (always on, regardless of the list-mode thumbnail toggle) above the filename.
/// Mirrors ResultRow's selection / click / context-menu / drag behavior, but
/// uses a stacked layout instead of the multi-column row.
struct ResultGridCell: View {
    let item: FileItem
    let hints: [HighlightHint]
    let isSelected: Bool
    let selectedItems: [FileItem]
    let onSelect: (_ extending: Bool, _ toggling: Bool) -> Void
    var onDeleteItems: ((_ ids: [String]) -> Void)?

    @ObservedObject private var settings = AppSettings.shared
    @ObservedObject private var iconCache = FileIconCache.shared
    @ObservedObject private var thumbnailService = ThumbnailService.shared
    @EnvironmentObject private var theme: ThemeManager
    @State private var isHovered = false

    var body: some View {
        let iconSize = settings.gridIconSize
        VStack(spacing: 6) {
            gridVisual(pixelSize: iconSize)
                .resizable()
                .aspectRatio(contentMode: .fit)
                .frame(width: iconSize, height: iconSize)

            highlightMatches(in: item.name, hints: hints,
                             font: theme.bodyFont, color: theme.resolvedTextColor)
                .lineLimit(2)
                .multilineTextAlignment(.center)
                .frame(maxWidth: .infinity)
                .help(item.name)
        }
        .frame(width: iconSize + 16, height: iconSize + 48)
        .padding(4)
        .background(
            RoundedRectangle(cornerRadius: 8)
                .fill(rowBackground)
        )
        .overlay(
            RoundedRectangle(cornerRadius: 8)
                .strokeBorder(Color.accentColor.opacity(isSelected ? 0.8 : 0), lineWidth: 2)
        )
        .contentShape(Rectangle())
        .onHover { hovering in
            isHovered = hovering
        }
        .help(item.offline ? L10n.tr("Offline · Copy path only") : item.fullPath)
        .contextMenu {
            FileItemContextMenu(
                item: item,
                actionItems: contextActionItems,
                onDeleteItems: onDeleteItems
            )
        }
        .background(
            ResultClickMonitor(enabled: true,
                               dragURLs: contextActionItems.filter { !$0.offline }.map { URL(fileURLWithPath: $0.fullPath) },
                               preservesMultipleSelection: isSelected && selectedItems.count > 1) { clickCount, modifiers in
                handleClick(clickCount: clickCount, modifiers: modifiers)
            }
        )
        .accessibilityIdentifier("resultGridCell")
    }

    private func gridVisual(pixelSize: CGFloat) -> Image {
        // Subscribe to cache revisions so async thumbnails trigger a re-render.
        if item.offline { return Image(systemName: "externaldrive.badge.xmark") }
        _ = iconCache.revision
        // Grid mode always shows thumbnails for browsable files; the list-mode
        // `showThumbnails` toggle does not apply here.
        if !item.isFolder && !item.isApplication {
            _ = thumbnailService.revision
            if let thumb = thumbnailService.thumbnail(for: item.fullPath,
                                                       modTime: item.modTime,
                                                       pixelSize: pixelSize) {
                return Image(nsImage: thumb)
            }
        }
        return Image(nsImage: iconCache.icon(for: item))
    }

    private var rowBackground: Color {
        if isSelected {
            return Color.accentColor.opacity(0.18)
        }
        return isHovered ? Color.primary.opacity(0.055) : Color.clear
    }

    private var contextActionItems: [FileItem] {
        selectedItems.isEmpty || !isSelected
            ? [item]
            : selectedItems
    }

    private func handleClick(clickCount: Int, modifiers: NSEvent.ModifierFlags) {
        let actions = ResultClickResolver.actions(
            clickCount: clickCount,
            modifiers: modifiers,
            supportsSelection: true
        )
        for action in actions {
            switch action {
            case .selectExclusive:
                onSelect(false, false)
            case .selectRange:
                onSelect(true, false)
            case .toggleSelection:
                onSelect(false, true)
            case .open:
                FileActions.open(item)
            case .reveal:
                FileActions.revealInFinder(item)
            }
        }
    }
}

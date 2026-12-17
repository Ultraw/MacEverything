import SwiftUI
import Quartz

struct ContentView: View {
    @StateObject private var viewModel = SearchViewModel()
    @StateObject private var columnLayout = ResultColumnLayout()
    @ObservedObject private var service = SearchServiceModel.shared
    @ObservedObject private var searchOptions = SearchOptions.shared
    @ObservedObject private var settings = AppSettings.shared
    @EnvironmentObject private var theme: ThemeManager
    @State private var scrollViewID = 0
    @State private var pendingRefresh = false
    @State private var hostWindow: NSWindow?
    @FocusState private var isSearchFieldFocused: Bool
    @State private var resultListFocused = false
    @State private var showsAI = false
    @State private var showPathFilter = false
    @State private var showingExport = false
    @State private var showingAdvancedFilters = false
    @State private var searchFieldFocusRequest = 0
    @State private var gridWidth: CGFloat = 800
    @State private var resultColumnWidth: CGFloat = 0
    @State private var resultAreaWidth: CGFloat = 800
    @State private var inspectorVisibilityOverride: Bool?

    var body: some View {
        VStack(spacing: 0) {
            WindowReader { window in
                hostWindow = window
                viewModel.registerActiveWindow(window)
                updateSearchWindowTitle()
            }
            .frame(width: 0, height: 0)

            // Permission banner
            PermissionView()

            HStack(spacing: 10) {
                Image(systemName: showsAI ? "sparkles" : "magnifyingglass")
                    .font(.system(size: 20, weight: .medium))
                    .foregroundStyle(showsAI ? Color.purple : Color.secondary)
                HighlightedSearchField(
                    text: $viewModel.searchText,
                    placeholder: settings.contentIndexingEnabled
                        ? L10n.tr("Search files... (infile: for content search)")
                        : L10n.tr("Search files..."),
                    ghostSuggestion: viewModel.ghostSuggestion,
                    isFocused: $isSearchFieldFocused,
                    onTab: {
                        if viewModel.ghostSuggestion != nil {
                            viewModel.acceptGhostSuggestion()
                            return true
                        }
                        return false
                    },
                    onSubmit: {
                        viewModel.submitSearch()
                    },
                    onF2: {
                        viewModel.requestRenameForSelected()
                    },
                    onArrowDown: {
                        guard !viewModel.isContentSearch, !viewModel.displayItems.isEmpty else { return false }
                        resultListFocused = true
                        return true
                    },
                    onEscape: {
                        handleEscape()
                    },
                    focusRequest: searchFieldFocusRequest
                )
                .frame(height: 32)
                .onChange(of: viewModel.searchText) {
                    viewModel.onSearchTextChanged()
                    updateSearchWindowTitle()
                }
                SearchOptionBadges(options: searchOptions)
                Button {
                    showsAI.toggle()
                } label: {
                    HStack(spacing: 4) {
                        Image(systemName: "sparkles")
                        Text("AI")
                    }
                    .font(.system(size: 11.5, weight: .medium))
                    .padding(.horizontal, 8).padding(.vertical, 4)
                    .foregroundStyle(showsAI ? Color.white : Color.secondary)
                    .background(showsAI ? Color.purple : Color.primary.opacity(0.06),
                                in: RoundedRectangle(cornerRadius: 6))
                }
                .buttonStyle(.plain)
                .help(L10n.tr("AI Search"))
                .accessibilityIdentifier("aiSearch")
                if !viewModel.searchText.isEmpty {
                    Button {
                        viewModel.searchText = ""
                        // H-8: .onChange(of: searchText) will trigger onSearchTextChanged() automatically
                    } label: {
                        Image(systemName: "xmark.circle.fill")
                            .font(.system(size: 15))
                            .foregroundColor(.secondary)
                    }
                    .buttonStyle(.plain)
                    .accessibilityIdentifier("clearButton")
                }
            }
            .padding(.horizontal, 16)
            .padding(.vertical, 10)
            .background(showsAI ? Color.purple.opacity(0.06) : Color.clear)

            if showsAI {
                AIQueryBar(query: viewModel.searchText) { translated in
                    viewModel.searchText = translated
                    showsAI = false
                    restoreSearchFocus()
                }
            }

            if !viewModel.isContentSearch {
                QuickFilterBar(
                    quickFilter: $viewModel.quickFilter,
                    pathFilter: $viewModel.pathFilter,
                    showPathFilter: $showPathFilter,
                    displayControlsDisabled: service.isScanning || viewModel.displayItems.isEmpty,
                    inspectorVisible: inspectorIsVisible(for: resultAreaWidth),
                    toggleInspector: toggleInspector
                )
                .padding(.horizontal, 14)
                .padding(.bottom, 7)
            }

            Divider()

            GeometryReader { proxy in
                HStack(spacing: 0) {
                    VStack(spacing: 0) {
            // Results list
            if service.startupFailed {
                VStack(spacing: 12) {
                    Spacer()
                    Image(systemName: "exclamationmark.shield.fill")
                        .font(.system(size: 40))
                        .foregroundColor(.red)
                    Text(L10n.tr("Search Service Unavailable"))
                        .font(.headline)
                    Text(service.startupFailureReason)
                        .font(.callout)
                        .foregroundColor(.secondary)
                        .multilineTextAlignment(.center)
                        .padding(.horizontal, 32)
                    Text(L10n.tr("Resolve the reported issue, then retry the index."))
                        .font(.caption)
                        .foregroundColor(.secondary)
                        .multilineTextAlignment(.center)
                        .padding(.horizontal, 32)
                    Button(L10n.tr("Retry")) {
                        SearchServiceModel.shared.startIncremental()
                    }
                    .padding(.top, 8)
                    Spacer()
                }
            } else if service.isScanning {
                VStack(spacing: 12) {
                    Spacer()
                    ProgressView()
                        .controlSize(.large)
                    Text(L10n.tr("Indexing files... %d items scanned", Int(service.scannedCount)))
                        .font(.callout)
                        .foregroundColor(.secondary)
                    Spacer()
                }
            } else if viewModel.isContentSearch {
                // Content search results
                if viewModel.contentSearchUnavailable {
                    VStack(spacing: 8) {
                        Spacer()
                        Image(systemName: "text.magnifyingglass")
                            .font(.system(size: 36))
                            .foregroundColor(.secondary.opacity(0.5))
                        Text(L10n.tr("Content indexing is disabled"))
                            .font(.headline)
                        Text(L10n.tr("Enable text content indexing in Settings to use content search."))
                            .font(.caption)
                            .foregroundColor(.secondary)
                        Spacer()
                    }
                } else if viewModel.contentResults.isEmpty && !viewModel.contentKeyword.isEmpty && service.scanComplete {
                    VStack(spacing: 8) {
                        Spacer()
                        if service.isContentIndexing {
                            ProgressView()
                                .controlSize(.large)
                                .padding(.bottom, 4)
                            Text(L10n.tr("Content index is building..."))
                                .font(.headline)
                                .foregroundColor(.orange)
                            if let progress = service.contentIndexProgress {
                                Text(L10n.tr("Indexed %d / %d files", Int(progress.indexed), Int(progress.total)))
                                    .font(.subheadline)
                                    .foregroundColor(.secondary)
                            }
                            Text(L10n.tr("Search results will appear after indexing completes"))
                                .font(.caption)
                                .foregroundColor(.secondary)
                        } else {
                            Image(systemName: "doc.text.magnifyingglass")
                                .font(.system(size: 36))
                                .foregroundColor(.secondary.opacity(0.5))
                                .padding(.bottom, 4)
                            Text(L10n.tr("No content matches found"))
                                .foregroundColor(.secondary)
                            if service.contentIndexedCount == 0 {
                                Text(L10n.tr("No files indexed. Configure extensions in Content Settings."))
                                    .font(.caption)
                                    .foregroundColor(.secondary)
                            }
                        }
                        Spacer()
                    }
                } else if viewModel.contentKeyword.isEmpty {
                    VStack {
                        Spacer()
                        Text(L10n.tr("Type a keyword after infile: to search file contents"))
                            .foregroundColor(.secondary)
                        Spacer()
                    }
                } else {
                    ScrollView {
                        LazyVStack(spacing: 0) {
                            ForEach(viewModel.contentResults) { item in
                                ContentResultRow(item: item, keyword: viewModel.contentKeyword,
                                    onDelete: {
                                        viewModel.removeContentItem(id: item.id)
                                    })
                                    .padding(.horizontal, 8)
                                    .padding(.vertical, 2)
                            }
                            if viewModel.contentResults.count < viewModel.totalMatches {
                                ProgressView()
                                    .padding()
                                    .onAppear { viewModel.loadMoreContent() }
                            }
                        }
                    }
                    .padding(.vertical, 4)
                    .id(scrollViewID)
                    .accessibilityIdentifier("contentResultsList")
                }
            } else if viewModel.displayItems.isEmpty && !viewModel.searchText.isEmpty && service.scanComplete {
                VStack {
                    Spacer()
                    Text(L10n.tr("No results found"))
                        .foregroundColor(.secondary)
                        .accessibilityIdentifier("noResultsLabel")
                    Spacer()
                }
            } else {
                if viewModel.showingRecent && !viewModel.displayItems.isEmpty {
                    Label(L10n.tr("Recent Files"), systemImage: "clock")
                        .font(.caption.weight(.medium)).foregroundStyle(.secondary)
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .padding(.horizontal, 16).padding(.vertical, 7)
                }

                if !viewModel.displayItems.isEmpty {
                    if settings.resultDisplayMode == .list {
                        ResultHeaderView(viewModel: viewModel, layoutWidth: $resultColumnWidth)
                            .environmentObject(columnLayout)
                            .padding(.horizontal, 8)
                    }
                }

                ScrollViewReader { scrollProxy in
                    let selectedItems = viewModel.selectedItemsInDisplayOrder()
                    ScrollView {
                        if settings.resultDisplayMode != .grid {
                        LazyVStack(spacing: 0) {
                            ForEach(viewModel.displayItems) { item in
                                ResultRow(
                                    item: item,
                                    layoutWidth: resultColumnWidth,
                                    hints: viewModel.highlightHints,
                                    isSelected: viewModel.selectedItemIDs.contains(item.id),
                                    requestedRename: viewModel.renameRequestedItemID == item.id,
                                    selectedItems: selectedItems,
                                    onSelect: { extending, toggling in
                                        viewModel.select(item, extending: extending, toggling: toggling)
                                        resultListFocused = true
                                        isSearchFieldFocused = false
                                    },
                                    onRenameComplete: {
                                        viewModel.renameRequestedItemID = nil
                                    },
                                    onRenameSuccess: { oldID, newName in
                                        viewModel.updateItemName(oldID: oldID, newName: newName)
                                    },
                                    onDeleteItems: { ids in
                                        for id in ids {
                                            viewModel.removeItemFromResults(id: id)
                                        }
                                    }
                                )
                                    .environmentObject(columnLayout)
                                    .padding(.horizontal, 8)
                                    .padding(.vertical, 2)
                                    .id(item.id)
                            }
                            if viewModel.hasMoreResults {
                                LoadingMoreResultsFooter(onAppear: viewModel.loadMore)
                            }
                        }
                        } else {
                        let cellWidth = settings.gridIconSize + 24
                        let columns = max(1, Int(floor(max(1, gridWidth - 16) / cellWidth)))
                        LazyVGrid(columns: Array(repeating: GridItem(.flexible(), spacing: 8), count: columns), spacing: 8) {
                            ForEach(viewModel.displayItems) { item in
                                ResultGridCell(
                                    item: item,
                                    hints: viewModel.highlightHints,
                                    isSelected: viewModel.selectedItemIDs.contains(item.id),
                                    selectedItems: selectedItems,
                                    onSelect: { extending, toggling in
                                        viewModel.select(item, extending: extending, toggling: toggling)
                                        resultListFocused = true
                                        isSearchFieldFocused = false
                                    },
                                    onDeleteItems: { ids in
                                        for id in ids {
                                            viewModel.removeItemFromResults(id: id)
                                        }
                                    }
                                )
                                .id(item.id)
                            }
                        }
                        .padding(.horizontal, 8)
                        .padding(.vertical, 8)
                        .background(
                            GeometryReader { proxy in
                                Color.clear
                                    .onAppear { gridWidth = proxy.size.width }
                                    .onChange(of: proxy.size.width) { gridWidth = proxy.size.width }
                            }
                        )
                        .onChange(of: columns) { viewModel.gridColumnCount = columns }
                        .onAppear { viewModel.gridColumnCount = columns }
                        if viewModel.hasMoreResults {
                            LoadingMoreResultsFooter(onAppear: viewModel.loadMore)
                        }
                        }
                    }
                    .padding(.vertical, 4)
                    .id(scrollViewID)
                    .accessibilityIdentifier("fileResultsList")
                    .animation(.easeInOut(duration: 0.25), value: viewModel.showingRecent)
                    .background(
                        ResultListKeyHandler(
                            viewModel: viewModel,
                            wantsFocus: $resultListFocused,
                            onReturnFocusToSearch: {
                                resultListFocused = false
                                isSearchFieldFocused = true
                            },
                            onEscape: {
                                handleEscape()
                            },
                            onForwardCharacter: { chars in
                                resultListFocused = false
                                viewModel.searchText += chars
                                isSearchFieldFocused = true
                            }
                        )
                        .frame(width: 0, height: 0)
                    )
                    .onChange(of: viewModel.scrollTargetItemID) {
                        if let id = viewModel.scrollTargetItemID {
                            scrollProxy.scrollTo(id, anchor: .center)
                        }
                    }
                }
            }
                    }
                    .frame(maxWidth: .infinity, maxHeight: .infinity)

                    if inspectorIsVisible(for: proxy.size.width) {
                        Divider()
                        FileInspectorPanel(
                            items: selectedInspectorItems,
                            onRename: viewModel.updateItemName,
                            onRemoveItems: { ids in
                                for id in ids {
                                    viewModel.removeItemFromResults(id: id)
                                }
                            }
                        )
                        .transition(.move(edge: .trailing).combined(with: .opacity))
                    }
                }
                .background(theme.resolvedBackgroundColor)
                .onAppear { resultAreaWidth = proxy.size.width }
                .onChange(of: proxy.size.width) { resultAreaWidth = proxy.size.width }
                .animation(.easeInOut(duration: 0.18), value: inspectorIsVisible(for: proxy.size.width))
            }

            Divider()
            SearchStatusBar(viewModel: viewModel, showingExport: $showingExport,
                            showingAdvancedFilters: $showingAdvancedFilters)
        }
        .frame(minWidth: 640, minHeight: 420)
        .background(.ultraThinMaterial)
        .background(theme.resolvedBackgroundColor)
        .focusedSceneValue(\.exportSearchResults) {
            showingExport = true
        }
        .focusedSceneValue(\.canExportSearchResults, viewModel.totalMatches > 0)
        .focusedSceneValue(\.toggleInformationPanel, toggleInspector)
        .focusedSceneValue(\.informationPanelVisible, inspectorIsVisible(for: resultAreaWidth))
        .onAppear {
            updateSearchWindowTitle()
        }
        .onDisappear {
            if let window = hostWindow {
                viewModel.unregisterActiveWindow(window)
            }
        }
        .onReceive(NotificationCenter.default.publisher(for: .clearContentIndex)) { _ in
            viewModel.clearContentResults()
        }
        .onReceive(NotificationCenter.default.publisher(for: .searchServiceDidRefresh)) { _ in
            if service.scanComplete && hostWindow?.occlusionState.contains(.visible) != true {
                pendingRefresh = true
            } else {
                pendingRefresh = false
                viewModel.refreshForServiceUpdate()
            }
        }
        .onReceive(NotificationCenter.default.publisher(for: NSWindow.didChangeOcclusionStateNotification)) { note in
            guard let window = note.object as? NSWindow, hostWindow === window,
                  window.occlusionState.contains(.visible), pendingRefresh else { return }
            pendingRefresh = false
            viewModel.refreshForServiceUpdate()
        }
        .onReceive(NotificationCenter.default.publisher(for: .searchWindowDidRestore)) { notification in
            guard let window = notification.object as? NSWindow,
                  hostWindow === window else { return }
            restoreSearchFocus()
        }
        .onChange(of: viewModel.quickFilter) {
            viewModel.onQuickFilterChanged()
        }
        .onChange(of: viewModel.pathFilter) {
            viewModel.onPathFilterChanged()
        }
        .onChange(of: settings.inspectorDisplayMode) {
            inspectorVisibilityOverride = nil
        }
        .onChange(of: viewModel.advancedFilters) { oldValue, newValue in
            viewModel.onAdvancedFiltersChanged(from: oldValue, to: newValue)
        }
        .onReceive(NotificationCenter.default.publisher(for: NSApplication.didBecomeActiveNotification)) { _ in
            restoreSearchFocus()
        }
        .onReceive(NotificationCenter.default.publisher(for: NSApplication.didResignActiveNotification)) { _ in
            if !(hostWindow is SearchPanel) { viewModel.recordSearchOnFocusLoss() }
        }
        .onReceive(NotificationCenter.default.publisher(for: .searchPanelDidHide)) { notification in
            guard let panel = notification.object as? SearchPanel, hostWindow === panel else { return }
            showingExport = false
            showingAdvancedFilters = false
            viewModel.recordSearchOnFocusLoss()
        }
        .onReceive(NotificationCenter.default.publisher(for: NSWindow.didDeminiaturizeNotification)) { note in
            guard let window = note.object as? NSWindow, hostWindow === window else { return }
            if !pendingRefresh { restoreSearchFocus() }
        }
        .onReceive(NotificationCenter.default.publisher(for: NSWindow.didBecomeKeyNotification)) { notification in
            guard let window = notification.object as? NSWindow,
                  hostWindow === window else { return }
            restoreSearchFocus()
        }
    }

    private var selectedInspectorItems: [FileItem] {
        viewModel.selectedItemsInDisplayOrder()
    }

    private func inspectorIsVisible(for width: CGFloat) -> Bool {
        if let inspectorVisibilityOverride { return inspectorVisibilityOverride }
        switch settings.inspectorDisplayMode {
        case .adaptive: return width >= 1_080
        case .hidden: return false
        case .always: return true
        }
    }

    private func toggleInspector() {
        inspectorVisibilityOverride = !inspectorIsVisible(for: resultAreaWidth)
    }

    private func restoreSearchInteraction() {
        scrollViewID += 1
        restoreSearchFocus()
        viewModel.refreshAfterWindowRestore()
    }

    private func restoreSearchFocus() {
        resultListFocused = false
        isSearchFieldFocused = false
        searchFieldFocusRequest += 1
        isSearchFieldFocused = true
    }

    private func updateSearchWindowTitle() {
        guard let window = hostWindow,
              SearchWindowSupport.isSearchWindow(window) else { return }
        SearchWindowSupport.updateTitle(window, searchText: viewModel.searchText)
    }

    private func handleEscape() {
        switch SearchEscapeAction.resolve(
            isPanel: hostWindow is SearchPanel,
            hasPopover: showingExport || showingAdvancedFilters,
            hasPreview: SearchPanel.isPreviewVisible,
            listFocused: resultListFocused, showsAI: showsAI,
            hasQuery: !viewModel.searchText.isEmpty
        ) {
        case .dismissPopover:
            showingExport = false
            showingAdvancedFilters = false
        case .dismissPreview:
            QLPreviewPanel.shared().orderOut(nil)
            restoreSearchFocus()
        case .hidePanel:
            hostWindow?.cancelOperation(nil)
        case .focusSearch:
            restoreSearchFocus()
        case .dismissAI:
            showsAI = false
        case .clearQuery:
            viewModel.searchText = ""
        case .hideApp:
            NSApp.hide(nil)
        }
    }
}

private struct WindowReader: NSViewRepresentable {
    var onWindowChange: (NSWindow) -> Void

    final class Coordinator {
        weak var lastWindow: NSWindow?
    }

    func makeCoordinator() -> Coordinator { Coordinator() }

    func makeNSView(context: Context) -> NSView {
        let view = NSView(frame: .zero)
        DispatchQueue.main.async {
            if let window = view.window, context.coordinator.lastWindow !== window {
                context.coordinator.lastWindow = window
                onWindowChange(window)
            }
        }
        return view
    }

    func updateNSView(_ nsView: NSView, context: Context) {
        DispatchQueue.main.async {
            if let window = nsView.window, context.coordinator.lastWindow !== window {
                context.coordinator.lastWindow = window
                onWindowChange(window)
            }
        }
    }
}

private struct LoadingMoreResultsFooter: View {
    let onAppear: () -> Void

    var body: some View {
        HStack {
            Spacer()
            ProgressView()
                .controlSize(.small)
            Text(L10n.tr("Loading more results..."))
                .font(.callout)
                .foregroundColor(.secondary)
            Spacer()
        }
        .padding(.vertical, 8)
        .onAppear(perform: onAppear)
    }
}

private struct ResultHeaderView: View {
    @ObservedObject var viewModel: SearchViewModel
    @Binding var layoutWidth: CGFloat
    @ObservedObject private var settings = AppSettings.shared
    @EnvironmentObject private var columnLayout: ResultColumnLayout

    var body: some View {
        GeometryReader { proxy in
            let widths = columnLayout.resolvedWidths(
                showName: settings.showName,
                showPath: settings.showPath,
                showExtension: settings.showExtension,
                showSize: settings.showSize,
                showCreated: settings.showCreatedDate,
                showModified: settings.showModifiedDate,
                showTime: settings.showDateTime,
                availableWidth: proxy.size.width
            )

            HStack(spacing: 0) {
                if settings.showName {
                columnButton(L10n.tr("Name"), field: .name, width: widths.name)
                    .resizableColumn(width: Binding(
                        get: { widths.name },
                        set: { columnLayout.pathWidth = max(0, widths.path - ($0 - widths.name)) }
                    ), range: ResultColumnLayout.nameWidthRange)
                }

                if settings.showPath {
                    if settings.showName { columnSeparator }
                    columnButton(L10n.tr("Path"), field: .path, width: widths.path)
                        .resizableColumn(width: Binding(
                            get: { widths.path },
                            set: { columnLayout.pathWidth = $0 }
                        ), range: ResultColumnLayout.pathWidthRange)
                }

                if settings.showExtension {
                    if settings.showName || settings.showPath { columnSeparator }
                    columnButton(L10n.tr("Ext"), field: .ext, width: widths.ext)
                        .resizableColumn(width: $columnLayout.extWidth,
                                         range: ResultColumnLayout.extWidthRange)
                }

                if settings.showSize {
                    if settings.showName || settings.showPath || settings.showExtension { columnSeparator }
                    columnButton(L10n.tr("Size"), field: .size, width: widths.size, alignment: .trailing)
                        .resizableColumn(width: $columnLayout.sizeWidth,
                                         range: ResultColumnLayout.sizeWidthRange)
                }

                if settings.showCreatedDate {
                    if settings.showName || settings.showPath || settings.showExtension || settings.showSize { columnSeparator }
                    columnButton(L10n.tr("Date Created"), field: .created, width: widths.created)
                        .resizableColumn(width: $columnLayout.createdWidth, range: ResultColumnLayout.modifiedWidthRange)
                }
                if settings.showModifiedDate {
                    if settings.showName || settings.showPath || settings.showExtension || settings.showSize || settings.showCreatedDate { columnSeparator }
                    columnButton(L10n.tr("Modified Date"), field: .modified, width: widths.modified)
                        .resizableColumn(width: $columnLayout.modifiedWidth, range: ResultColumnLayout.modifiedWidthRange)
                }
            }
            .padding(.horizontal, 6)
            .onAppear { layoutWidth = proxy.size.width }
            .onChange(of: proxy.size.width) { layoutWidth = proxy.size.width }
        }
        .frame(height: 22)
        .background(Color(nsColor: .controlBackgroundColor))
        .overlay(alignment: .bottom) {
            Rectangle()
                .fill(Color(nsColor: .separatorColor).opacity(0.6))
                .frame(height: 1)
        }
    }

    private var columnSeparator: some View {
        ZStack {
            Rectangle()
                .fill(Color(nsColor: .separatorColor).opacity(0.55))
                .frame(width: 1)
                .padding(.vertical, 3)
        }
        .frame(width: 10)
    }

    @ViewBuilder
    private func columnButton(
        _ title: String,
        field: SortField,
        width: CGFloat? = nil,
        alignment: Alignment = .leading
    ) -> some View {
        Button {
            viewModel.sortBy(field)
        } label: {
            HStack(spacing: 4) {
                Text(title)
                    .lineLimit(1)
                if settings.sortField == field {
                    Image(systemName: settings.sortAscending ? "chevron.up" : "chevron.down")
                        .font(.caption2)
                }
            }
            .font(.caption)
            .foregroundColor(.secondary)
            .frame(width: width, alignment: alignment)
            .frame(maxWidth: width == nil ? .infinity : nil, alignment: alignment)
            .frame(height: 22, alignment: alignment)
            .background(settings.sortField == field ? Color.accentColor.opacity(0.10) : Color.clear)
            .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
    }
}

private struct ColumnResizeHandle: ViewModifier {
    @Binding var width: CGFloat
    let range: ClosedRange<CGFloat>
    @State private var dragStartWidth: CGFloat?
    @State private var isCursorPushed = false

    func body(content: Content) -> some View {
        content.overlay(alignment: .trailing) {
            Rectangle()
                .fill(Color.clear)
                .frame(width: 8)
                .contentShape(Rectangle())
                .gesture(
                    DragGesture(minimumDistance: 0)
                        .onChanged { value in
                            let start = dragStartWidth ?? width
                            dragStartWidth = start
                            width = min(max(start + value.translation.width, range.lowerBound), range.upperBound)
                        }
                        .onEnded { _ in
                            dragStartWidth = nil
                        }
                )
                .onHover { hovering in
                    if hovering, !isCursorPushed {
                        NSCursor.resizeLeftRight.push()
                        isCursorPushed = true
                    } else if !hovering, isCursorPushed {
                        NSCursor.pop()
                        isCursorPushed = false
                    }
                }
                .onDisappear {
                    if isCursorPushed {
                        NSCursor.pop()
                        isCursorPushed = false
                    }
                }
        }
    }
}

private extension View {
    func resizableColumn(width: Binding<CGFloat>, range: ClosedRange<CGFloat>) -> some View {
        modifier(ColumnResizeHandle(width: width, range: range))
    }
}

import SwiftUI

struct SearchStatusBar: View {
    @ObservedObject var viewModel: SearchViewModel
    @Binding var showingExport: Bool
    @ObservedObject private var service = SearchServiceModel.shared
    @ObservedObject private var settings = AppSettings.shared
    @Binding var showingAdvancedFilters: Bool

    private static let textFont = Font.system(size: 12).monospacedDigit()
    private static let iconSize: CGFloat = 14
    private static let controlSize: CGFloat = 24

    private func icon(_ symbol: String) -> some View {
        Image(systemName: symbol)
            .resizable()
            .scaledToFit()
            .frame(width: Self.iconSize, height: Self.iconSize)
    }

    var body: some View {
        let advancedFiltersDisabled = !service.scanComplete || viewModel.isContentSearch

        HStack(spacing: 8) {
            HStack(spacing: 8) {
                if service.startupFailed {
                    icon("exclamationmark.shield.fill")
                        .foregroundColor(.red)
                    Text(service.startupFailureReason.isEmpty
                         ? L10n.tr("Search service unavailable")
                         : service.startupFailureReason)
                        .foregroundColor(.red)
                        .fontWeight(.medium)
                } else if service.isScanning {
                    ProgressView()
                        .controlSize(.small)
                    Text(L10n.tr("Scanning... %d items scanned", Int(service.scannedCount)))
                        .foregroundColor(.secondary)
                } else if service.scanComplete {
                    if service.isSyncing {
                        ProgressView()
                            .controlSize(.small)
                        Text(L10n.tr("Syncing..."))
                            .foregroundColor(.orange)
                    } else if service.isMonitoring {
                        Circle()
                            .fill(service.isContentIndexing ? Color.orange : Color.green)
                            .frame(width: 6, height: 6)
                            .accessibilityLabel(L10n.tr("Live"))
                    }

                    Text(L10n.tr("%d files indexed", Int(service.totalRecords)))
                        .foregroundStyle(.secondary)
                        .help(L10n.tr("%d files indexed (memory %@)", Int(service.totalRecords),
                                      formattedIndexMemory(service.indexMemoryBytes)))
                        .accessibilityIdentifier("indexedCount")

                    if service.isContentIndexing, let progress = service.contentIndexProgress {
                        separator
                        ProgressView()
                            .controlSize(.small)
                        Text(L10n.tr("Content indexing %d/%d", Int(progress.indexed), Int(progress.total)))
                            .foregroundColor(.orange)
                    }

                    if viewModel.totalMatches > 0 {
                        separator
                        resultSummary
                            .foregroundColor(.secondary)
                            .accessibilityIdentifier("matchCount")
                        separator
                        Text(String(format: "%.1f ms", viewModel.queryTimeMs))
                            .foregroundColor(.secondary)
                    }
                }
            }
            .lineLimit(1)
            .truncationMode(.tail)

            Spacer(minLength: 8)

            HStack(spacing: 6) {
                if !viewModel.isContentSearch {
                    Menu {
                        ForEach(SortField.allCases) { field in
                            Button {
                                viewModel.sortBy(field)
                            } label: {
                                if field == settings.sortField {
                                    Label(field.title, systemImage: "checkmark")
                                } else { Text(field.title) }
                            }
                        }
                    } label: {
                        HStack(spacing: 5) {
                            Text(settings.sortField.title).font(Self.textFont)
                            Image(systemName: sortSymbol)
                                .font(.system(size: 10, weight: .semibold))
                                .frame(width: 11)
                                .accessibilityHidden(true)
                        }
                        .padding(.horizontal, 5)
                        .frame(height: Self.controlSize)
                        .contentShape(Rectangle())
                    }
                    .menuStyle(.button)
                    .menuIndicator(.hidden)
                    .buttonStyle(.plain)
                    .accessibilityLabel(L10n.tr("Sort Results By"))
                    .accessibilityValue(sortDescription)
                    .help(L10n.tr("Sort Results By"))
                    .accessibilityIdentifier("sortResults")
                }

                Button {
                    showingExport.toggle()
                } label: {
                    icon("square.and.arrow.down")
                }
                .buttonStyle(StatusButtonStyle())
                .accessibilityLabel(L10n.tr("Export"))
                .accessibilityIdentifier("exportResults")
                .help(L10n.tr("Export Search Results"))
                .disabled(viewModel.totalMatches == 0)
                .popover(isPresented: $showingExport, arrowEdge: .bottom) {
                    SearchResultExportPopover(viewModel: viewModel)
                }

                Button {
                    showingAdvancedFilters.toggle()
                } label: {
                    HStack(spacing: 3) {
                        icon(viewModel.advancedFilters.activeFilterCount > 0
                             ? "line.3.horizontal.decrease.circle.fill"
                             : "line.3.horizontal.decrease.circle")
                        if viewModel.advancedFilters.activeFilterCount > 0 {
                            Text("\(viewModel.advancedFilters.activeFilterCount)")
                                .font(Self.textFont)
                        }
                    }
                    .foregroundStyle(viewModel.advancedFilters.activeFilterCount > 0 ? Color.accentColor : Color.secondary)
                }
                .buttonStyle(StatusButtonStyle())
                .accessibilityIdentifier("advancedFilters")
                .disabled(advancedFiltersDisabled)
                .help(L10n.tr("File Size and Modified Date Filters"))
                .accessibilityLabel(L10n.tr("File Size and Modified Date Filters"))
                .accessibilityValue(Text(L10n.tr("%d active filters", viewModel.advancedFilters.activeFilterCount)))
                .popover(isPresented: $showingAdvancedFilters, arrowEdge: .bottom) {
                    AdvancedFilterPopover(viewModel: viewModel)
                }
                Divider().frame(height: Self.iconSize)
                Button {
                    GeneralSettingsWindowController.shared.showWindow()
                } label: {
                    icon("gearshape")
                }
                .buttonStyle(StatusButtonStyle())
                .help(L10n.tr("Settings...") + " (⌘,)")
                .accessibilityLabel(L10n.tr("Settings..."))
                .accessibilityIdentifier("openSettings")
            }
            .foregroundStyle(.secondary)
            .fixedSize(horizontal: true, vertical: false)
        }
        .font(Self.textFont)
        .padding(.horizontal, 14)
        .padding(.vertical, 5)
        .background(.bar)
        .accessibilityElement(children: .contain)
        .accessibilityIdentifier("statusBar")
    }

    // Relevance follows the engine's order and has no ascending/descending state.
    private var sortSymbol: String {
        if settings.sortField == .relevance { return "chevron.up.chevron.down" }
        return settings.sortAscending ? "chevron.up" : "chevron.down"
    }

    private var sortDescription: String {
        let field = settings.sortField.title
        guard settings.sortField != .relevance else { return field }
        return field + " · " + (settings.sortAscending ? L10n.tr("Ascending") : L10n.tr("Descending"))
    }

    private struct StatusButtonStyle: ButtonStyle {
        @Environment(\.isEnabled) private var isEnabled

        func makeBody(configuration: Configuration) -> some View {
            configuration.label
                .frame(minWidth: SearchStatusBar.controlSize, minHeight: SearchStatusBar.controlSize)
                .contentShape(Rectangle())
                .opacity(isEnabled ? (configuration.isPressed ? 0.55 : 1) : 0.4)
        }
    }

    @ViewBuilder
    private var resultSummary: some View {
        let count = viewModel.isContentSearch ? viewModel.contentResults.count : viewModel.displayItems.count
        if viewModel.resultLimitReached && !viewModel.isContentSearch {
            Text(L10n.tr("%d of %d · limit %d", count, viewModel.totalMatches, viewModel.effectiveMaxResults))
        } else if viewModel.resultLimitReached {
            Text(L10n.tr("Result %d, total results limited to %d; add search terms.", count, viewModel.effectiveMaxResults))
        } else if count < viewModel.totalMatches {
            Text(L10n.tr("Showing %d of %d results", count, viewModel.totalMatches))
        } else {
            Text(L10n.tr("%d matches", viewModel.totalMatches))
        }
    }

    private var separator: some View {
        Text("·").foregroundStyle(.tertiary).accessibilityHidden(true)
    }

    private func formattedIndexMemory(_ bytes: UInt64) -> String {
        L10n.formatByteCount(bytes, style: .memory)
    }
}

private struct AdvancedFilterPopover: View {
    @ObservedObject var viewModel: SearchViewModel
    @ObservedObject private var settings = AppSettings.shared

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            Text(L10n.tr("Advanced Filters"))
                .font(.headline)

            filterPicker(
                title: L10n.tr("File Size"),
                selection: $viewModel.advancedFilters.fileSize,
                options: AdvancedFileSizeFilter.allCases
            )

            if viewModel.advancedFilters.fileSize == .custom {
                HStack(spacing: 8) {
                    Text(L10n.tr("From"))
                    TextField("", value: $viewModel.advancedFilters.customMinimumSizeMB, format: .number)
                        .textFieldStyle(.roundedBorder)
                        .frame(width: 64)
                    Text("MB")
                        .foregroundColor(.secondary)
                    Text(L10n.tr("To"))
                    TextField("", value: $viewModel.advancedFilters.customMaximumSizeMB, format: .number)
                        .textFieldStyle(.roundedBorder)
                        .frame(width: 64)
                    Text("MB")
                        .foregroundColor(.secondary)
                }
            }

            Divider()

            filterPicker(
                title: L10n.tr("Modified Date"),
                selection: $viewModel.advancedFilters.modifiedDate,
                options: AdvancedModifiedDateFilter.allCases
            )

            if viewModel.advancedFilters.modifiedDate == .custom {
                VStack(alignment: .leading, spacing: 8) {
                    DatePicker(L10n.tr("From"),
                               selection: $viewModel.advancedFilters.customModifiedFrom,
                               displayedComponents: .date)
                        .environment(\.locale, L10n.formattingLocale)
                    DatePicker(L10n.tr("To"),
                               selection: $viewModel.advancedFilters.customModifiedTo,
                               displayedComponents: .date)
                        .environment(\.locale, L10n.formattingLocale)
                }
            }

            Divider()

            HStack {
                Spacer()
                Button(L10n.tr("Clear Filters")) {
                    viewModel.clearAdvancedFilters()
                }
                .disabled(viewModel.advancedFilters.activeFilterCount == 0)
            }
        }
        .padding(14)
        .frame(width: 320)
    }

    private func filterPicker<Option: Hashable & Identifiable>(
        title: String,
        selection: Binding<Option>,
        options: [Option]
    ) -> some View where Option.ID == String {
        HStack {
            Text(title)
            Spacer()
            Picker("", selection: selection) {
                ForEach(options) { option in
                    Text(optionTitle(option)).tag(option)
                }
            }
            .id(settings.language)
            .labelsHidden()
            .pickerStyle(.menu)
            .frame(width: 160)
        }
    }

    private func optionTitle<Option>(_ option: Option) -> String {
        if let size = option as? AdvancedFileSizeFilter { return size.title }
        if let date = option as? AdvancedModifiedDateFilter { return date.title }
        return ""
    }
}

private extension AdvancedFileSizeFilter {
    var title: String {
        switch self {
        case .any: return L10n.tr("Any Size")
        case .underOneMB: return L10n.tr("Under 1 MB")
        case .oneToHundredMB: return L10n.tr("1–100 MB")
        case .overHundredMB: return L10n.tr("Over 100 MB")
        case .custom: return L10n.tr("Custom...")
        }
    }
}

private extension AdvancedModifiedDateFilter {
    var title: String {
        switch self {
        case .any: return L10n.tr("Any Date")
        case .today: return L10n.tr("Today")
        case .lastSevenDays: return L10n.tr("Last 7 Days")
        case .lastThirtyDays: return L10n.tr("Last 30 Days")
        case .custom: return L10n.tr("Custom...")
        }
    }
}

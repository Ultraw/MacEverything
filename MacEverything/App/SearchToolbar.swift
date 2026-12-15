import SwiftUI

private struct ResultDisplayModeSwitcher: View {
    @ObservedObject private var settings = AppSettings.shared

    var body: some View {
        Picker(L10n.tr("Display Mode"), selection: $settings.resultDisplayMode) {
            Image(systemName: "list.bullet.below.rectangle").tag(ResultDisplayMode.stacked)
                .accessibilityLabel(ResultDisplayMode.stacked.title)
            Image(systemName: "list.bullet").tag(ResultDisplayMode.list)
                .accessibilityLabel(ResultDisplayMode.list.title)
            Image(systemName: "square.grid.2x2").tag(ResultDisplayMode.grid)
                .accessibilityLabel(ResultDisplayMode.grid.title)
        }
        .pickerStyle(.segmented)
        .labelsHidden()
        .help(L10n.tr("Display Mode"))
        .accessibilityIdentifier("resultDisplayModeSwitcher")
    }
}

private struct ResultDisplayControls: View {
    let isDisabled: Bool
    var showsSlider = true
    @ObservedObject private var settings = AppSettings.shared

    var body: some View {
        HStack(spacing: 8) {
            ResultDisplayModeSwitcher()
                .disabled(isDisabled)

            if showsSlider && settings.resultDisplayMode == .grid {
                Divider()
                    .frame(height: 18)
                Image(systemName: "square.grid.3x3")
                    .foregroundColor(.secondary)
                    .accessibilityHidden(true)
                Slider(
                    value: settings.gridIconSizeLevelBinding,
                    in: 0...Double(AppSettings.gridIconSizes.count - 1),
                    step: 1
                )
                    .controlSize(.small)
                    .frame(width: 80)
                    .help(L10n.tr("Thumbnail Size"))
                    .accessibilityLabel(L10n.tr("Thumbnail Size"))
                    .accessibilityValue(Text("\(Int(settings.gridIconSize)) pt"))
                    .accessibilityIdentifier("gridIconSizeSlider")
                    .disabled(isDisabled || settings.resultDisplayMode != .grid)
                Image(systemName: "square.grid.2x2")
                    .foregroundColor(.secondary)
                    .accessibilityHidden(true)
            }
        }
    }
}

struct QuickFilterBar: View {
    @ObservedObject private var settings = AppSettings.shared
    @Binding var quickFilter: QuickFilter
    @Binding var pathFilter: String
    @Binding var showPathFilter: Bool
    let displayControlsDisabled: Bool
    let inspectorVisible: Bool
    let toggleInspector: () -> Void

    private var pathFilterActive: Bool { showPathFilter || !pathFilter.isEmpty }

    var body: some View {
        GeometryReader { proxy in
            let width = proxy.size.width
            let showPath = pathFilterActive
            let remaining = width - (showPath ? 190 : 0)
            filterBar(compact: remaining < 620, showsPathField: showPath, showsSlider: remaining >= 780)
                .frame(width: width, height: proxy.size.height, alignment: .center)
        }
        .frame(height: 32)
    }

    private func filterBar(compact: Bool, showsPathField: Bool, showsSlider: Bool) -> some View {
        HStack(spacing: 8) {
            if compact {
                Picker(L10n.tr("Quick filters"), selection: $quickFilter) {
                    ForEach(QuickFilter.allCases) { filter in Text(filter.title).tag(filter) }
                }
                .labelsHidden().frame(width: 112)
            } else {
                HStack(spacing: 2) {
                    ForEach(QuickFilter.allCases) { filter in
                        let active = filter == quickFilter
                        Button {
                            quickFilter = filter
                        } label: {
                            Text(filter.title)
                                .font(.system(size: 12, weight: active ? .semibold : .regular))
                                .foregroundStyle(active ? Color.accentColor : Color.secondary)
                                .padding(.horizontal, 8).padding(.vertical, 4)
                                .background(Color.accentColor.opacity(active ? 0.12 : 0), in: Capsule())
                                .contentShape(Rectangle())
                        }
                        .buttonStyle(.plain)
                        .accessibilityAddTraits(active ? .isSelected : [])
                    }
                }
                .fixedSize()
            }

            Button {
                if showsPathField {
                    pathFilter = ""
                    showPathFilter = false
                } else {
                    showPathFilter = true
                }
            } label: {
                Image(systemName: showsPathField ? "folder.fill" : "folder")
                    .foregroundStyle(showsPathField ? Color.accentColor : Color.secondary)
                    .font(.system(size: 14, weight: .medium))
            }
            .buttonStyle(.borderless)
            .fixedSize()
            .help(L10n.tr("Path filter"))
            .accessibilityLabel(L10n.tr("Path filter"))
            .accessibilityIdentifier("togglePathFilter")

            if showsPathField {
                HStack(spacing: 6) {
                    Image(systemName: "line.3.horizontal.decrease.circle")
                        .foregroundColor(.secondary)
                    TextField(L10n.tr("Filter by path..."), text: $pathFilter)
                        .textFieldStyle(.plain)
                    Menu {
                        Button {
                            choosePathFilterFolder()
                        } label: {
                            Label(L10n.tr("Choose Folder..."), systemImage: "folder.badge.plus")
                        }
                        if !settings.recentPathFilters.isEmpty {
                            Divider()
                            ForEach(settings.recentPathFilters, id: \.self) { path in
                                Menu(path) {
                                    Button(L10n.tr("Use This Folder")) {
                                        pathFilter = path
                                        settings.recordRecentPathFilter(path)
                                    }
                                    Button(L10n.tr("Remove from Recent"), role: .destructive) {
                                        settings.removeRecentPathFilter(path)
                                    }
                                }
                            }
                        }
                    } label: {
                        Image(systemName: "folder.badge.plus")
                    }
                    .menuStyle(.borderlessButton)
                    .fixedSize()
                    .help(L10n.tr("Choose a folder or use a recent folder"))
                    if !pathFilter.isEmpty {
                        Button {
                            pathFilter = ""
                        } label: {
                            Image(systemName: "xmark.circle.fill")
                                .foregroundColor(.secondary)
                        }
                        .buttonStyle(.plain)
                    }
                }
                .font(.callout)
                .padding(.horizontal, 8)
                .padding(.vertical, 5)
                .background(
                    RoundedRectangle(cornerRadius: 6)
                        .fill(Color(nsColor: .controlBackgroundColor))
                )
                .overlay(
                    RoundedRectangle(cornerRadius: 6)
                        .stroke(Color(nsColor: .separatorColor).opacity(0.7))
                )
                .frame(minWidth: 120, idealWidth: 220, maxWidth: 300)
            }

            Spacer(minLength: 8)

            ResultDisplayControls(isDisabled: displayControlsDisabled, showsSlider: showsSlider)
                .fixedSize(horizontal: true, vertical: false)

            Divider()
                .frame(height: 18)
                .padding(.horizontal, 3)

            Button(action: toggleInspector) {
                Image(systemName: "sidebar.right")
                    .font(.system(size: 14, weight: .medium))
                    .foregroundColor(inspectorVisible ? .accentColor : .secondary)
                    .frame(width: 24, height: 24)
            }
            .buttonStyle(.borderless)
            .fixedSize()
            .help(L10n.tr(inspectorVisible ? "Hide Information Panel" : "Show Information Panel"))
            .accessibilityLabel(L10n.tr(inspectorVisible ? "Hide Information Panel" : "Show Information Panel"))
        }
    }

    private func choosePathFilterFolder() {
        let panel = NSOpenPanel()
        panel.canChooseFiles = false
        panel.canChooseDirectories = true
        panel.allowsMultipleSelection = false
        panel.prompt = L10n.tr("Use This Folder")
        guard panel.runModal() == .OK, let path = panel.url?.standardizedFileURL.path else { return }
        pathFilter = path
        settings.recordRecentPathFilter(path)
    }
}

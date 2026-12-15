import SwiftUI

enum SettingsTab: String, CaseIterable {
    case general, shortcuts, index, content, search, appearance, ai

    var label: (title: String, symbol: String) {
        switch self {
        case .general: return (L10n.tr("General"), "gearshape")
        case .shortcuts: return (L10n.tr("Shortcuts"), "keyboard")
        case .index: return (L10n.tr("Indexes"), "externaldrive")
        case .content: return (L10n.tr("Content"), "doc.text.magnifyingglass")
        case .search: return (L10n.tr("Search"), "magnifyingglass")
        case .appearance: return (L10n.tr("Appearance"), "paintpalette")
        case .ai: return (L10n.tr("AI Search"), "sparkles")
        }
    }
}

@MainActor
final class SettingsNavigation: ObservableObject {
    @Published var tab = SettingsTab.general
}

struct SettingsTabBar: View {
    @ObservedObject var navigation: SettingsNavigation

    var body: some View {
        ViewThatFits(in: .horizontal) {
            tabs(withIcons: true)
            tabs(withIcons: false)
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 10)
        .frame(maxWidth: .infinity)
        .background(.bar)
    }

    private func tabs(withIcons: Bool) -> some View {
        HStack(spacing: 4) {
            ForEach(SettingsTab.allCases, id: \.self) { tab in
                let selected = navigation.tab == tab
                Button {
                    navigation.tab = tab
                } label: {
                    HStack(spacing: 6) {
                        if withIcons {
                            Image(systemName: tab.label.symbol).font(.system(size: 15, weight: .medium))
                        }
                        Text(tab.label.title).font(.system(size: 12.5, weight: .medium))
                    }
                    .padding(.horizontal, 10).padding(.vertical, 7)
                    .foregroundStyle(selected ? Color.accentColor : Color.secondary)
                    .background(Color.accentColor.opacity(selected ? 0.14 : 0), in: RoundedRectangle(cornerRadius: 8))
                    .contentShape(Rectangle())
                }
                .buttonStyle(.plain)
                .accessibilityAddTraits(selected ? .isSelected : [])
                .accessibilityIdentifier("settings." + tab.rawValue)
            }
        }
        .fixedSize()
    }
}

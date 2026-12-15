import SwiftUI
import Combine

@MainActor
class SearchOptions: ObservableObject {
    static let shared = SearchOptions()

    @Published var isRegex: Bool = AppSettings.shared.snapshot.defaultRegex {
        didSet {
            if isRegex {
                isWholeWord = false
                isMatchFilename = false
                RegexHelpWindowController.shared.showFirstUseIfNeeded()
            }
        }
    }
    @Published var isCaseSensitive: Bool = AppSettings.shared.snapshot.defaultCaseSensitive
    @Published var isWholeWord: Bool = AppSettings.shared.snapshot.defaultWholeWord {
        didSet {
            if isWholeWord {
                isRegex = false
                isMatchFilename = false
            }
        }
    }
    @Published var isMatchFilename: Bool = AppSettings.shared.snapshot.defaultMatchFilename {
        didSet {
            if isMatchFilename {
                isRegex = false
                isWholeWord = false
            }
        }
    }

    private init() {}

    var hasActiveOptions: Bool {
        isRegex || isCaseSensitive || isWholeWord || isMatchFilename
    }

    /// Build query string with prefixes for the C++ engine
    func buildQuery(_ keyword: String) -> String {
        guard !keyword.isEmpty else { return keyword }
        if isRegex {
            var flags: [String] = []
            if isCaseSensitive { flags.append("case") }
            if isWholeWord { flags.append("ww") }
            if isMatchFilename { flags.append("wfn") }
            // `regex:` consumes the rest of the query as one pattern.  This
            // private marker carries the other UI flags to QueryFilterParser;
            // it is removed before the pattern reaches RE2.
            let marker = flags.isEmpty ? "" : "(?mace:" + flags.joined(separator: ",") + ")"
            return "regex:" + marker + keyword
        }
        var prefix = ""
        if isCaseSensitive { prefix += "case:" }
        if isWholeWord { prefix += "ww:" }
        if isMatchFilename { prefix += "wfn:" }
        return prefix + keyword
    }
}

struct SearchOptionBadges: View {
    @ObservedObject var options: SearchOptions

    var body: some View {
        if options.hasActiveOptions {
            HStack(spacing: 4) {
                if options.isRegex {
                    badge(".*", title: "Use Regular Expression (Advanced)") { options.isRegex.toggle() }
                }
                if options.isCaseSensitive {
                    badge("Aa", title: "Case Sensitive") { options.isCaseSensitive.toggle() }
                }
                if options.isWholeWord {
                    badge("\\b", title: "Whole Word") { options.isWholeWord.toggle() }
                }
                if options.isMatchFilename {
                    badge("FN", title: "Match Filename") { options.isMatchFilename.toggle() }
                }
            }
        }
    }

    private func badge(_ text: String, title: String, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Text(text)
                .font(.system(size: 11, weight: .medium, design: .monospaced))
                .foregroundStyle(Color.accentColor)
                .padding(.horizontal, 6)
                .padding(.vertical, 2.5)
                .background(
                    RoundedRectangle(cornerRadius: 5, style: .continuous)
                        .fill(Color.accentColor.opacity(0.12))
                )
                .overlay(
                    RoundedRectangle(cornerRadius: 5, style: .continuous)
                        .strokeBorder(Color.accentColor.opacity(0.25), lineWidth: 0.5)
                )
        }
        .buttonStyle(.plain)
        .help(L10n.tr(title))
        .accessibilityLabel(L10n.tr(title))
    }
}

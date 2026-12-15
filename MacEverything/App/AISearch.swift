import SwiftUI
#if canImport(FoundationModels)
import FoundationModels
#endif

private enum LocalQueryModel {
    static var unavailableReason: String? {
        #if canImport(FoundationModels)
        if #available(macOS 26.0, *) {
            switch SystemLanguageModel.default.availability {
            case .available: return nil
            case .unavailable(.appleIntelligenceNotEnabled):
                return L10n.tr("Enable Apple Intelligence in System Settings to use AI search.")
            case .unavailable(.modelNotReady):
                return L10n.tr("The on-device model is not ready. Try again later.")
            default: return L10n.tr("Apple Intelligence is unavailable on this Mac.")
            }
        }
        #endif
        return L10n.tr("AI search requires macOS 26 and Apple Intelligence.")
    }

    static func translate(_ text: String) async throws -> String {
        #if canImport(FoundationModels)
        if #available(macOS 26.0, *), SystemLanguageModel.default.isAvailable {
            let session = LanguageModelSession(instructions: """
                Translate a file search request into one MacEverything query. Output only the query.
                Preserve filename keywords in their original language. Use space separated filters:
                ext:pdf, ext:jpg;png, type:folder, type:file, size:>10mb, dm:today, dm:last7days,
                dm:last30days, doc:, pic:, zip:. Only include filters requested by the user.
                Example: 过去七天修改的项目报告 PDF => 项目报告 ext:pdf dm:last7days
                """)
            let response = try await session.respond(to: text)
            let query = response.content.trimmingCharacters(in: .whitespacesAndNewlines)
            if !query.isEmpty, query.count <= 512, !query.contains(where: { $0.isNewline }) {
                return query
            }
        }
        #endif
        throw CocoaError(.formatting)
    }
}

struct AIQueryBar: View {
    let query: String
    let apply: (String) -> Void
    @State private var suggestion: String?
    @State private var error: String?

    var body: some View {
        HStack(spacing: 8) {
            Text(L10n.tr("AI Search")).fontWeight(.medium).foregroundStyle(.purple)
            if let error {
                Text(error)
            } else if let suggestion {
                Text("→ " + suggestion).monospaced().lineLimit(1).truncationMode(.middle).help(suggestion)
                Button(L10n.tr("Apply")) { apply(suggestion) }.controlSize(.small)
            } else if query.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
                Text(L10n.tr("Describe the files to find."))
            } else {
                ProgressView().controlSize(.small)
            }
            Spacer()
        }
        .font(.caption).foregroundStyle(.secondary)
        .padding(.horizontal, 16).padding(.vertical, 6)
        .background(Color.purple.opacity(0.04))
        .task(id: query) {
            suggestion = nil
            error = LocalQueryModel.unavailableReason
            guard error == nil, !query.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty else { return }
            do {
                try await Task.sleep(for: .milliseconds(450))
                let result = try await LocalQueryModel.translate(query)
                try Task.checkCancellation()
                suggestion = result
            } catch {
                if !Task.isCancelled { self.error = L10n.tr("Could not translate this query. Try different wording.") }
            }
        }
    }
}

struct AISettingsView: View {
    @State private var reason = LocalQueryModel.unavailableReason

    var body: some View {
        Form {
            Section(L10n.tr("AI Search")) {
                LabeledContent("Apple Intelligence") {
                    Image(systemName: reason == nil ? "checkmark.circle.fill" : "exclamationmark.circle")
                        .foregroundStyle(reason == nil ? Color.green : Color.orange)
                    Text(reason ?? L10n.tr("Ready"))
                    Button(L10n.tr("Check")) { reason = LocalQueryModel.unavailableReason }
                        .controlSize(.small)
                }
                Text(L10n.tr("The on-device model suggests filters as you type. Choose Apply to replace the search text."))
                    .foregroundStyle(.secondary)
            }
        }
        .formStyle(.grouped)
    }
}

import SwiftUI

struct ContentSettingsView: View {
    @State private var extensions: [String] = []
    @State private var saved: [String] = []
    @State private var newExtension = ""
    private let bridge = MacSearchBridge.shared()

    var body: some View {
        FlowLayout(spacing: 6) {
            ForEach(extensions, id: \.self) { ext in
                HStack(spacing: 4) {
                    Text("." + ext).font(.system(.caption, design: .monospaced))
                    Button {
                        extensions.removeAll { $0 == ext }
                    } label: {
                        Image(systemName: "xmark.circle.fill").foregroundStyle(.secondary)
                    }
                    .buttonStyle(.plain)
                    .accessibilityLabel(L10n.tr("Remove .%@", ext))
                }
                .padding(.horizontal, 8).padding(.vertical, 4)
                .background(Color.primary.opacity(0.06), in: Capsule())
            }
        }
        HStack {
            TextField(L10n.tr("Add extension..."), text: $newExtension)
                .textFieldStyle(.roundedBorder).onSubmit(addExtension)
            Button(L10n.tr("Add"), action: addExtension).disabled(normalized.isEmpty)
            Spacer()
            Button(L10n.tr("Apply and Rebuild")) {
                bridge.setContentExtensions(extensions)
                saved = extensions
                NotificationCenter.default.post(name: .rebuildContentIndex, object: nil)
            }
            .disabled(extensions == saved)
        }
        .onAppear {
            saved = bridge.contentGetExtensions()
            extensions = saved
        }
    }

    private var normalized: String {
        newExtension.trimmingCharacters(in: .whitespacesAndNewlines)
            .lowercased().replacingOccurrences(of: ".", with: "")
    }

    private func addExtension() {
        guard !normalized.isEmpty, !extensions.contains(normalized) else { return }
        extensions.append(normalized)
        newExtension = ""
    }
}

struct FlowLayout: Layout {
    var spacing: CGFloat = 4

    func sizeThatFits(proposal: ProposedViewSize, subviews: Subviews, cache: inout ()) -> CGSize {
        let result = layout(in: proposal.width ?? 0, subviews: subviews)
        return result.size
    }

    func placeSubviews(in bounds: CGRect, proposal: ProposedViewSize, subviews: Subviews, cache: inout ()) {
        let result = layout(in: bounds.width, subviews: subviews)
        for (index, point) in result.positions.enumerated() {
            subviews[index].place(at: CGPoint(x: bounds.minX + point.x, y: bounds.minY + point.y),
                                  proposal: .unspecified)
        }
    }

    private func layout(in width: CGFloat, subviews: Subviews) -> (size: CGSize, positions: [CGPoint]) {
        var positions: [CGPoint] = []
        var x: CGFloat = 0
        var y: CGFloat = 0
        var rowHeight: CGFloat = 0
        var maxWidth: CGFloat = 0

        for subview in subviews {
            let size = subview.sizeThatFits(.unspecified)
            if x + size.width > width && x > 0 {
                x = 0
                y += rowHeight + spacing
                rowHeight = 0
            }
            positions.append(CGPoint(x: x, y: y))
            rowHeight = max(rowHeight, size.height)
            x += size.width + spacing
            maxWidth = max(maxWidth, x)
        }

        return (CGSize(width: maxWidth, height: y + rowHeight), positions)
    }
}

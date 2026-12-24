import SwiftUI
import UniformTypeIdentifiers

/// Manual text entry attached to a `FileDropRow`, shown in a popover so the list stays one row.
struct FileDropManualEntry {
    let buttonTitle: String
    let placeholder: String
    let addTitle: String
    let onAdd: (String) -> Void
}

struct FileDropRow: View {
    let systemImage: String
    let message: String
    let buttonTitle: String
    let disabled: Bool
    let manualEntry: FileDropManualEntry?
    let onPick: () -> Void
    let onDropURL: (URL) -> Void

    @State private var isTargeted = false
    @State private var showManualEntry = false
    @State private var manualText = ""

    init(
        systemImage: String,
        message: String,
        buttonTitle: String,
        disabled: Bool = false,
        manualEntry: FileDropManualEntry? = nil,
        onPick: @escaping () -> Void,
        onDropURL: @escaping (URL) -> Void
    ) {
        self.systemImage = systemImage
        self.message = message
        self.buttonTitle = buttonTitle
        self.disabled = disabled
        self.manualEntry = manualEntry
        self.onPick = onPick
        self.onDropURL = onDropURL
    }

    var body: some View {
        HStack(spacing: 10) {
            Image(systemName: systemImage)
                .foregroundStyle(isTargeted ? Color.accentColor : Color.secondary)
                .frame(width: 20)
            Text(message)
                .foregroundStyle(.secondary)
            Spacer()
            if let manualEntry {
                Button(manualEntry.buttonTitle) {
                    showManualEntry = true
                }
                .disabled(disabled)
                .popover(isPresented: $showManualEntry, arrowEdge: .bottom) {
                    manualEntryPopover(manualEntry)
                }
            }
            Button(buttonTitle, action: onPick)
                .disabled(disabled)
        }
        .padding(.vertical, 4)
        .padding(.horizontal, 6)
        .background(
            RoundedRectangle(cornerRadius: 6, style: .continuous)
                .fill(isTargeted ? Color.accentColor.opacity(0.12) : Color.clear)
        )
        .overlay(
            RoundedRectangle(cornerRadius: 6, style: .continuous)
                .stroke(isTargeted ? Color.accentColor : Color.clear, lineWidth: 1.5)
        )
        .onDrop(of: [.fileURL], isTargeted: $isTargeted) { providers in
            guard !disabled,
                  let provider = providers.first(where: { $0.hasItemConformingToTypeIdentifier(UTType.fileURL.identifier) }) else {
                return false
            }
            provider.loadItem(forTypeIdentifier: UTType.fileURL.identifier, options: nil) { item, _ in
                let url = (item as? URL) ?? (item as? Data).flatMap { URL(dataRepresentation: $0, relativeTo: nil) }
                guard let url else { return }
                Task { @MainActor in
                    onDropURL(url)
                }
            }
            return true
        }
    }

    private func manualEntryPopover(_ entry: FileDropManualEntry) -> some View {
        HStack(spacing: 8) {
            TextField(entry.placeholder, text: $manualText)
                .textFieldStyle(.roundedBorder)
                .frame(minWidth: 280)
                .onSubmit { submitManualEntry(entry) }
            Button(entry.addTitle) {
                submitManualEntry(entry)
            }
            .keyboardShortcut(.defaultAction)
            .disabled(manualText.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty)
        }
        .padding(12)
    }

    private func submitManualEntry(_ entry: FileDropManualEntry) {
        let value = manualText.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !value.isEmpty else { return }
        manualText = ""
        showManualEntry = false
        entry.onAdd(value)
    }
}

import SwiftUI

struct DescribedExtensionEditor: View {
    @State var draft: DescribedExtensionDraft
    let installed: Bool
    let onCancel: () -> Void
    let onSave: (DescribedExtensionDraft, String) async throws -> Void
    let onDelete: () async throws -> Void

    private enum Field { case name, change }
    @FocusState private var focusedField: Field?
    @State private var change = ""
    @State private var task: Task<Void, Never>?
    @State private var isGenerating = false
    @State private var confirmsDeletion = false
    @State private var errorMessage: String?

    var body: some View {
        VStack(spacing: 0) {
            ScrollView {
                VStack(alignment: .leading, spacing: 16) {
                    Image(systemName: "puzzlepiece.extension.fill")
                        .font(.system(size: 35, weight: .medium))
                        .foregroundStyle(.white)
                        .frame(width: 76, height: 76)
                        .background(.indigo, in: RoundedRectangle(cornerRadius: 19))
                        .frame(maxWidth: .infinity)
                        .accessibilityHidden(true)

                    TextField("Extension name", text: $draft.plan.name)
                        .font(.system(size: 20, weight: .semibold))
                        .multilineTextAlignment(.center)
                        .textFieldStyle(.plain)
                        .focused($focusedField, equals: .name)
                        .describedExtensionGlassField(focused: focusedField == .name)

                    Text(draft.plan.summary).foregroundStyle(.secondary)
                    TextField("Describe a change…", text: $change, axis: .vertical)
                        .textFieldStyle(.plain)
                        .lineLimit(1...5)
                        .focused($focusedField, equals: .change)
                        .describedExtensionGlassField(focused: focusedField == .change)

                    Text("Website Access").font(.headline)
                    VStack(spacing: 9) {
                        ForEach(draft.plan.sites, id: \.self) { host in
                            HStack {
                                Text(DescribedExtension.displayLabel(forSite: host))
                                    .lineLimit(1)
                                    .truncationMode(.middle)
                                Spacer()
                                DescribedExtensionGlassPopup(
                                    label: "Access on \(DescribedExtension.displayLabel(forSite: host))", options: [true, false],
                                    title: { $0 ? "Allow" : "Deny" },
                                    selection: Binding(
                                        get: { draft.allowedSites.contains(host) },
                                        set: { allowed in
                                            if allowed { draft.allowedSites.insert(host) }
                                            else { draft.allowedSites.remove(host) }
                                        }
                                    )
                                )
                            }
                        }
                    }
                    .padding(12)
                    .background(.primary.opacity(0.05), in: RoundedRectangle(cornerRadius: 10))

                    if let errorMessage {
                        Text(errorMessage).foregroundStyle(.red)
                    }
                    if task != nil {
                        HStack(spacing: 8) {
                            ProgressView().controlSize(.small)
                            Text(isGenerating ? "Building your changes…" : "Updating extension…")
                        }
                        .foregroundStyle(.secondary)
                    }
                }
                .padding(24)
            }
            .disabled(task != nil)
            Divider()
            HStack(spacing: 10) {
                DescribedExtensionGlassButton(title: "Delete", emphasis: .destructive, controlSize: .large) { confirmsDeletion = true }
                    .disabled(task != nil)
                Spacer()
                DescribedExtensionGlassButton(title: "Cancel", keyEquivalent: "\u{1b}", controlSize: .large) {
                    task?.cancel()
                    onCancel()
                }
                .disabled(task != nil && !isGenerating)
                DescribedExtensionGlassButton(
                    title: change.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty ? "Done" : "Build Changes",
                    emphasis: .primary, keyEquivalent: "\r", controlSize: .large
                ) {
                    let revised = draft
                    let instruction = change.trimmingCharacters(in: .whitespacesAndNewlines)
                    isGenerating = !instruction.isEmpty
                    perform { try await onSave(revised, instruction) }
                }
                .disabled(task != nil || draft.plan.name.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty)
            }
            .padding(16)
        }
        .frame(width: 410, height: 475)
        .confirmationDialog("Delete “\(draft.plan.name)”?", isPresented: $confirmsDeletion, titleVisibility: .visible) {
            Button("Delete Extension", role: .destructive) { perform(onDelete) }
        } message: {
            Text(installed ? "The extension will be removed from \(BrowserSettings.shared.effectiveAppDisplayName)." : "The draft will be discarded.")
        }
    }

    private func perform(_ operation: @escaping () async throws -> Void) {
        task = Task { @MainActor in
            errorMessage = nil
            defer { task = nil; isGenerating = false }
            do {
                try await operation()
            } catch {
                if !Task.isCancelled { errorMessage = error.localizedDescription }
            }
        }
    }
}

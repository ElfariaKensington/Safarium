import SwiftUI

// MARK: - Model

private struct ExtensionCategory: Identifiable, Hashable {
    let id: String
    let iconName: String
    let iconColor: Color
    let iconSize: CGFloat
    let title: String
    let subtitle: String
    let detailSubtitle: String
    let prompts: [String]
}

private let extensionCategories: [ExtensionCategory] = [
    ExtensionCategory(
        id: "productivity",
        iconName: "gearshape.fill",
        iconColor: Color(red: 0.02, green: 0.49, blue: 0.99),
        iconSize: 24,
        title: "Boost Productivity",
        subtitle: "Streamline the way you read,\nresearch, and reference.",
        detailSubtitle: "Streamline the way you read, research,\nand reference.",
        prompts: [
            "Highlight this word:",
            "Create a citation for the current webpage and copy it to my clipboard",
            "Close duplicate tabs pointing to the same URL when I click the extension",
            "Display a reading time estimate as a badge on the extension"
        ]
    ),
    ExtensionCategory(
        id: "focus",
        iconName: "clock.fill",
        iconColor: Color(red: 0.93, green: 0.51, blue: 0.06),
        iconSize: 23,
        title: "Improve Focus",
        subtitle: "Stay on task and minimize\ndistractions.",
        detailSubtitle: "Stay on task and minimize distractions.",
        prompts: [
            "Create a 3 minute focus timer for the page",
            "Set the minimum font size to 14pt",
            "Make the web page grayscale"
        ]
    ),
    ExtensionCategory(
        id: "creative",
        iconName: "fireworks",
        iconColor: Color(red: 0.14, green: 0.74, blue: 0.30),
        iconSize: 24,
        title: "Get Creative",
        subtitle: "Express yourself with playful\ntwists and creative touches.",
        detailSubtitle: "Express yourself with playful twists\nand creative touches.",
        prompts: [
            "Turn the page into pirate speak",
            "Style webpages like fun 90s websites with bold colors and type",
            "Show a colorful and explosive firework every time I click",
            "Every time I open a new tab, draw me a different flower"
        ]
    ),
    ExtensionCategory(
        id: "develop",
        iconName: "hammer.fill",
        iconColor: Color(red: 0.36, green: 0.33, blue: 0.90),
        iconSize: 22,
        title: "Design & Develop",
        subtitle: "Inspect, measure, and adjust\nwithout missing a beat.",
        detailSubtitle: "Inspect, measure, and adjust without\nmissing a beat.",
        prompts: [
            "Highlight and show the dimensions of webpage elements when I click on them",
            "Show the fonts used in a webpage element when I click on it",
            "Show the Open Graph metadata for the webpage in a popup",
            "Enter design mode for a website so that I can edit the contents"
        ]
    )
]

// MARK: - Selection Target on Detail Screen

private enum DetailFocusTarget: Hashable {
    case prompt(Int)
    case custom
}

// MARK: - Main View

struct DescribeExtensionView: View {
    let currentHost: String?
    let onCancel: () -> Void
    let onSettings: () -> Void
    let onReady: (DescribedExtensionDraft) -> Void

    @State private var submittedPrompt: String?
    @State private var errorMessage: String?
    @State private var buildTask: Task<Void, Never>?
    @FocusState private var isSubmittedPromptFocused: Bool

    private var isBuilding: Bool { buildTask != nil }

    @State private var activeCategory: ExtensionCategory? = nil
    @State private var editablePrompts: [String] = []
    @State private var detailSelection: DetailFocusTarget? = nil
    @State private var customPrompt: String = ""
    @State private var hoveredCategoryID: String? = nil
    @State private var hoveredPromptIndex: Int? = nil
    @State private var isBackHovered: Bool = false

    @FocusState private var isHomeInputFocused: Bool
    @FocusState private var detailFocus: DetailFocusTarget?

    private var activeDetailTarget: DetailFocusTarget? {
        detailFocus ?? detailSelection
    }

    private var canProceed: Bool {
        guard !isBuilding else { return false }
        if let submittedPrompt {
            return !submittedPrompt.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
        }
        if activeCategory != nil {
            switch activeDetailTarget {
            case .prompt(let idx):
                return editablePrompts.indices.contains(idx)
                    && !editablePrompts[idx].trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
            case .custom:
                return !customPrompt.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
            case nil:
                return false
            }
        } else {
            return !customPrompt.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
        }
    }

    var body: some View {
        modalSheet
            .preferredColorScheme(.light)
            .onDisappear { buildTask?.cancel() }
            .onChange(of: detailFocus) { _, newFocus in
                guard let newFocus else { return }
                withAnimation(.easeInOut(duration: 0.15)) {
                    detailSelection = newFocus
                    if case .prompt = newFocus { customPrompt = "" }
                }
            }
    }

    private func proceed() {
        guard canProceed else { return }
        let description: String
        if let submittedPrompt {
            description = submittedPrompt
        } else if activeCategory != nil, case .prompt(let index) = activeDetailTarget {
            description = editablePrompts[index]
        } else {
            description = customPrompt
        }

        isHomeInputFocused = false
        detailFocus = nil
        isSubmittedPromptFocused = false
        errorMessage = nil
        submittedPrompt = description

        buildTask = Task { @MainActor in
            defer { buildTask = nil }
            do {
                let plan = try await DescribedExtensionProvider.selected.generate(
                    description: description.trimmingCharacters(in: .whitespacesAndNewlines),
                    currentHost: currentHost, prior: nil
                )
                try Task.checkCancellation()
                onReady(DescribedExtensionDraft(plan: plan, prior: nil))
            } catch {
                if !Task.isCancelled { errorMessage = error.localizedDescription }
            }
        }
    }

    private var buildScreen: some View {
        VStack(spacing: 16) {
            ZStack(alignment: .leading) {
                Text("Describe an Extension")
                    .font(.system(size: 13.5, weight: .semibold))
                    .frame(maxWidth: .infinity)

                backButton {
                    submittedPrompt = nil
                    errorMessage = nil
                }
                .disabled(isBuilding)
            }
            .frame(height: 36)

            TextField("Description", text: Binding(
                get: { submittedPrompt ?? "" },
                set: { submittedPrompt = $0 }
            ), axis: .vertical)
            .textFieldStyle(.plain)
            .focusEffectDisabled()
            .focused($isSubmittedPromptFocused)
            .font(.system(size: 13.5))
            .lineSpacing(2)
            .lineLimit(1...6)
            .padding(.horizontal, 13)
            .padding(.vertical, 9)
            .background {
                RoundedRectangle(cornerRadius: 17.5)
                    .fill(.black.opacity(0.035))
            }
            .overlay {
                RoundedRectangle(cornerRadius: 17.5)
                    .strokeBorder(
                        isSubmittedPromptFocused ? Color.accentColor.opacity(0.55) : .black.opacity(0.11),
                        lineWidth: isSubmittedPromptFocused ? 2 : 1
                    )
                    .allowsHitTesting(false)
            }
            .disabled(isBuilding)

            if let errorMessage {
                AISetupErrorLabel(message: errorMessage)
            }

            if isBuilding {
                ProgressView()
                    .accessibilityLabel("Building extension")
                    .frame(maxWidth: .infinity, maxHeight: .infinity)
            } else {
                Spacer()
            }
        }
        .padding(.top, 20)
        .padding(.horizontal, 22)
    }

    // MARK: - Modal Sheet Container

    private var modalSheet: some View {
        VStack(spacing: 0) {
            ZStack {
                if submittedPrompt != nil {
                    buildScreen
                } else if let category = activeCategory {
                    detailScreen(for: category)
                        .id("detail-\(category.id)")
                        .transition(
                            .asymmetric(
                                insertion: .move(edge: .trailing).combined(with: .opacity),
                                removal: .move(edge: .trailing).combined(with: .opacity)
                            )
                        )
                } else {
                    homeScreen
                        .id("home")
                        .transition(
                            .asymmetric(
                                insertion: .move(edge: .leading).combined(with: .opacity),
                                removal: .move(edge: .leading).combined(with: .opacity)
                            )
                        )
                }
            }
            .frame(maxWidth: .infinity, maxHeight: .infinity)
            .clipped()

            Rectangle()
                .fill(Color.black.opacity(0.08))
                .frame(height: 0.75)

            footerBar
        }
        .frame(width: 382, height: 590)
        .background(
            RoundedRectangle(cornerRadius: 24, style: .continuous)
                .fill(Color(white: 0.985))
        )
        .overlay(
            RoundedRectangle(cornerRadius: 24, style: .continuous)
                .strokeBorder(Color.black.opacity(0.10), lineWidth: 0.75)
        )
        .shadow(color: Color.black.opacity(0.18), radius: 22, x: 0, y: 8)
    }

    // MARK: - Home Screen

    private var homeScreen: some View {
        VStack(alignment: .leading, spacing: 0) {
            VStack(alignment: .leading, spacing: 7) {
                Text("Describe an Extension")
                    .font(.system(size: 23, weight: .bold))
                    .tracking(-0.35)
                    .foregroundStyle(Color(white: 0.10))

                Text("Create an extension to customize or\nadd to any webpage you visit.")
                    .font(.system(size: 15, weight: .regular))
                    .lineSpacing(2)
                    .foregroundStyle(Color(white: 0.37))
                    .fixedSize(horizontal: false, vertical: true)
            }
            .padding(.top, 30)
            .padding(.horizontal, 28)

            VStack(spacing: 10) {
                ForEach(extensionCategories) { category in
                    categoryRow(category)
                }
            }
            .padding(.top, 20)
            .padding(.horizontal, 28)

            homePromptField
                .padding(.top, 18)
                .padding(.horizontal, 25.5)

            Spacer(minLength: 16)
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
    }

    private func categoryRow(_ category: ExtensionCategory) -> some View {
        let isHovered = hoveredCategoryID == category.id

        return Button {
            isHomeInputFocused = false
            detailFocus = nil
            detailSelection = nil
            customPrompt = ""
            editablePrompts = category.prompts
            withAnimation(.spring(response: 0.32, dampingFraction: 0.88)) {
                activeCategory = category
            }
        } label: {
            HStack(spacing: 11) {
                Image(systemName: category.iconName)
                    .font(.system(size: category.iconSize, weight: .medium))
                    .foregroundStyle(category.iconColor)
                    .frame(width: 38, height: 38)

                VStack(alignment: .leading, spacing: 2) {
                    Text(category.title)
                        .font(.system(size: 14.5, weight: .semibold))
                        .foregroundStyle(Color(white: 0.10))

                    Text(category.subtitle)
                        .font(.system(size: 12.5, weight: .regular))
                        .lineSpacing(1.5)
                        .foregroundStyle(Color(white: 0.38))
                        .multilineTextAlignment(.leading)
                        .fixedSize(horizontal: false, vertical: true)
                }

                Spacer(minLength: 6)

                Image(systemName: "chevron.right")
                    .font(.system(size: 11, weight: .regular))
                    .foregroundStyle(Color.black.opacity(0.30))
                    .padding(.trailing, 3)
            }
            .padding(.horizontal, 13)
            .padding(.vertical, 11)
            .frame(maxWidth: .infinity, alignment: .leading)
            .background(
                RoundedRectangle(cornerRadius: 15, style: .continuous)
                    .fill(isHovered ? Color.black.opacity(0.062) : Color.black.opacity(0.045))
            )
            .contentShape(RoundedRectangle(cornerRadius: 15, style: .continuous))
        }
        .buttonStyle(.plain)
        .onHover { hovering in
            withAnimation(.easeOut(duration: 0.12)) {
                hoveredCategoryID = hovering ? category.id : (hoveredCategoryID == category.id ? nil : hoveredCategoryID)
            }
        }
    }

    private var homePromptField: some View {
        ZStack {
            Capsule(style: .circular)
                .strokeBorder(
                    isHomeInputFocused
                        ? Color(red: 0.35, green: 0.64, blue: 0.98).opacity(0.55)
                        : Color.clear,
                    lineWidth: 3
                )

            ZStack(alignment: .leading) {
                Capsule(style: .circular)
                    .fill(Color.black.opacity(0.045))
                    .overlay(
                        Capsule(style: .circular)
                            .strokeBorder(
                                isHomeInputFocused
                                    ? Color(red: 0.24, green: 0.55, blue: 0.96).opacity(0.58)
                                    : Color.clear,
                                lineWidth: 0.9
                            )
                    )

                if customPrompt.isEmpty {
                    Text("Describe something else...")
                        .font(.system(size: 13.5, weight: .regular))
                        .foregroundStyle(Color(white: 0.50))
                        .padding(.horizontal, 15)
                        .allowsHitTesting(false)
                }

                TextField("", text: $customPrompt)
                    .textFieldStyle(.plain)
                    .focusEffectDisabled()
                    .font(.system(size: 13.5, weight: .regular))
                    .foregroundStyle(Color(white: 0.10))
                    .focused($isHomeInputFocused)
                    .padding(.horizontal, 15)
            }
            .padding(2.5)
        }
        .frame(height: 41)
        .animation(.easeInOut(duration: 0.15), value: isHomeInputFocused)
    }

    // MARK: - Category Detail Screen

    private func backButton(action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Image(systemName: "chevron.left")
                .font(.system(size: 13.5, weight: .semibold))
                .foregroundStyle(Color(white: 0.14))
                .frame(width: 36, height: 36)
                .background(
                    Circle()
                        .fill(isBackHovered ? Color.black.opacity(0.06) : Color.clear)
                )
                .overlay(
                    Circle()
                        .strokeBorder(Color.black.opacity(0.11), lineWidth: 1)
                )
        }
        .buttonStyle(.plain)
        .onHover { hovering in
            withAnimation(.easeOut(duration: 0.12)) {
                isBackHovered = hovering
            }
        }
        .accessibilityLabel("Back")
    }

    private func detailScreen(for category: ExtensionCategory) -> some View {
        VStack(alignment: .leading, spacing: 0) {
            backButton {
                detailFocus = nil
                detailSelection = nil
                customPrompt = ""
                withAnimation(.spring(response: 0.32, dampingFraction: 0.88)) {
                    activeCategory = nil
                }
            }
            .padding(.top, 16)
            .padding(.horizontal, 22)

            ScrollView(.vertical, showsIndicators: true) {
                VStack(alignment: .leading, spacing: 0) {
                    VStack(alignment: .leading, spacing: 6) {
                        Image(systemName: category.iconName)
                            .font(.system(size: 36, weight: .medium))
                            .foregroundStyle(category.iconColor)
                            .padding(.bottom, 6)

                        Text(category.title)
                            .font(.system(size: 23, weight: .bold))
                            .tracking(-0.35)
                            .foregroundStyle(Color(white: 0.10))

                        Text(category.detailSubtitle)
                            .font(.system(size: 15.5, weight: .regular))
                            .lineSpacing(2)
                            .foregroundStyle(Color(white: 0.38))
                            .fixedSize(horizontal: false, vertical: true)
                    }
                    .padding(.top, 18)
                    .padding(.horizontal, 28)

                    // Soft-filled Pill Prompt Rows + "Describe something else..."
                    VStack(spacing: 6) {
                        ForEach(editablePrompts.indices, id: \.self) { index in
                            detailPromptRow(index: index)
                        }

                        detailCustomRow
                            .padding(.top, 12)
                    }
                    .padding(.top, 18)
                    .padding(.horizontal, 25.5)
                    .padding(.bottom, 18)
                }
            }
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
    }

    private func detailPromptRow(index: Int) -> some View {
        let isHovered = (hoveredPromptIndex == index)
        let showBlueRing = (activeDetailTarget == .prompt(index))
        let hasOtherSelection: Bool = {
            if case .prompt(let activeIdx) = activeDetailTarget {
                return activeIdx != index
            }
            return false
        }()

        return ZStack {
            RoundedRectangle(cornerRadius: 20, style: .circular)
                .strokeBorder(
                    showBlueRing
                        ? Color(red: 0.35, green: 0.64, blue: 0.98).opacity(0.55)
                        : Color.clear,
                    lineWidth: 3
                )

            TextField(
                "",
                text: Binding(
                    get: { editablePrompts.indices.contains(index) ? editablePrompts[index] : "" },
                    set: { newValue in
                        if editablePrompts.indices.contains(index) {
                            editablePrompts[index] = newValue
                        }
                    }
                ),
                axis: .vertical
            )
            .textFieldStyle(.plain)
            .focusEffectDisabled()
            .focused($detailFocus, equals: .prompt(index))
            .font(.system(size: 13.5, weight: .regular))
            .lineSpacing(2)
            .foregroundStyle(
                hasOtherSelection
                    ? Color(white: 0.36)
                    : Color(white: 0.11)
            )
            .frame(maxWidth: .infinity, alignment: .leading)
            .padding(.horizontal, 15)
            .padding(.vertical, 10.5)
            .background(
                RoundedRectangle(cornerRadius: 17.5, style: .circular)
                    .fill(
                        showBlueRing
                            ? Color.black.opacity(0.035)
                            : (isHovered ? Color.black.opacity(0.055) : Color.black.opacity(0.045))
                    )
            )
            .overlay(
                RoundedRectangle(cornerRadius: 17.5, style: .circular)
                    .strokeBorder(
                        showBlueRing
                            ? Color(red: 0.24, green: 0.55, blue: 0.96).opacity(0.58)
                            : Color.clear,
                        lineWidth: 0.9
                    )
            )
            .padding(2.5)
        }
        .contentShape(Rectangle())
        .simultaneousGesture(
            TapGesture().onEnded {
                withAnimation(.easeInOut(duration: 0.15)) {
                    detailSelection = .prompt(index)
                    customPrompt = ""
                }
            }
        )
        .onHover { hovering in
            hoveredPromptIndex = hovering ? index : (hoveredPromptIndex == index ? nil : hoveredPromptIndex)
        }
        .animation(.easeInOut(duration: 0.15), value: showBlueRing)
        .animation(.easeOut(duration: 0.12), value: isHovered)
    }

    private var detailCustomRow: some View {
        let isFocused = (detailFocus == .custom || activeDetailTarget == .custom)

        return ZStack {
            Capsule(style: .circular)
                .strokeBorder(
                    isFocused
                        ? Color(red: 0.35, green: 0.64, blue: 0.98).opacity(0.55)
                        : Color.clear,
                    lineWidth: 3
                )

            ZStack(alignment: .leading) {
                Capsule(style: .circular)
                    .fill(Color.black.opacity(0.045))
                    .overlay(
                        Capsule(style: .circular)
                            .strokeBorder(
                                isFocused
                                    ? Color(red: 0.24, green: 0.55, blue: 0.96).opacity(0.58)
                                    : Color.clear,
                                lineWidth: 0.9
                            )
                    )

                if customPrompt.isEmpty {
                    Text("Describe something else...")
                        .font(.system(size: 13.5, weight: .regular))
                        .foregroundStyle(Color(white: 0.50))
                        .padding(.horizontal, 15)
                        .allowsHitTesting(false)
                }

                TextField("", text: $customPrompt)
                    .textFieldStyle(.plain)
                    .focusEffectDisabled()
                    .font(.system(size: 13.5, weight: .regular))
                    .foregroundStyle(Color(white: 0.11))
                    .focused($detailFocus, equals: .custom)
                    .padding(.horizontal, 15)
            }
            .padding(2.5)
        }
        .frame(height: 41)
        .contentShape(Rectangle())
        .simultaneousGesture(
            TapGesture().onEnded {
                withAnimation(.easeInOut(duration: 0.15)) {
                    detailSelection = .custom
                }
            }
        )
        .animation(.easeInOut(duration: 0.15), value: isFocused)
    }

    // MARK: - Footer Bar

    private var footerBar: some View {
        HStack(spacing: 9) {
            Spacer()

            Button {
                buildTask?.cancel()
                onCancel()
            } label: {
                Text("Cancel")
                    .font(.system(size: 13.5, weight: .medium))
                    .foregroundStyle(Color(white: 0.10))
                    .frame(width: 74, height: 30)
                    .background(
                        Capsule(style: .circular)
                            .fill(Color.black.opacity(0.08))
                    )
            }
            .buttonStyle(.plain)
            .keyboardShortcut(.cancelAction)

            Button(action: proceed) {
                Text(submittedPrompt == nil ? "Next" : "Create")
                    .font(.system(size: 13.5, weight: .medium))
                    .foregroundStyle(canProceed ? Color.white : Color.black.opacity(0.24))
                    .frame(width: 74, height: 30)
                    .background(
                        Capsule(style: .circular)
                            .fill(canProceed ? Color(red: 0.00, green: 0.48, blue: 1.00) : Color.black.opacity(0.036))
                    )
            }
            .buttonStyle(.plain)
            .disabled(!canProceed)
            .keyboardShortcut(.defaultAction)
            .animation(.easeInOut(duration: 0.15), value: canProceed)
        }
        .padding(.top, 14)
        .padding(.bottom, 16)
        .padding(.trailing, 20)
    }
}


struct AISetupErrorLabel: View {
    let message: String

    var body: some View {
        Text(message)
            .font(.system(size: 12))
            .foregroundStyle(Color(red: 0.54, green: 0.19, blue: 0.19))
            .fixedSize(horizontal: false, vertical: true)
            .frame(maxWidth: .infinity, alignment: .leading)
    }
}

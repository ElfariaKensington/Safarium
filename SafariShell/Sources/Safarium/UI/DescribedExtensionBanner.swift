import SwiftUI

struct DescribedExtensionBanner: View {
    let draft: DescribedExtensionDraft
    let installing: Bool
    let error: String?
    let onEdit: () -> Void
    let onTry: () -> Void
    let onDismiss: () -> Void

    private var iconSpec: (symbol: String, top: Color, bottom: Color) {
        let lower = (draft.plan.name + " " + draft.plan.summary).lowercased()
        if lower.contains("play") || lower.contains("media") || lower.contains("audio") || lower.contains("video") || lower.contains("music") {
            return ("play.fill", Color(red: 1.00, green: 0.62, blue: 0.20), Color(red: 0.95, green: 0.52, blue: 0.14))
        }
        if lower.contains("color") || lower.contains("background") || lower.contains("theme") || lower.contains("dark") || lower.contains("red") || lower.contains("style") {
            return ("paintbrush.fill", Color(red: 1.00, green: 0.62, blue: 0.20), Color(red: 0.95, green: 0.52, blue: 0.14))
        }
        return ("puzzlepiece.extension.fill", Color(red: 1.00, green: 0.62, blue: 0.20), Color(red: 0.95, green: 0.52, blue: 0.14))
    }

    var body: some View {
        PageSetupBanner(
            spec: iconSpec, title: draft.plan.name, subtitle: subtitleText, error: error,
            disabled: installing, onTitle: onEdit
        ) {
            HStack(spacing: 8) {
                PageSetupBannerButton(
                    title: "Edit",
                    prominent: false,
                    disabled: installing,
                    action: onEdit
                )

                PageSetupBannerButton(
                    title: installing ? "Saving…" : "Save",
                    prominent: true,
                    disabled: installing,
                    action: onTry
                )
            }
        }
    }

    private var subtitleText: String {
        let trimmed = draft.plan.summary.trimmingCharacters(in: .whitespacesAndNewlines)
        if !trimmed.isEmpty { return trimmed }
        let hosts = draft.allowedSites.sorted().map(DescribedExtension.displayLabel(forSite:))
        if hosts.isEmpty { return "Website access is off. Click Edit to adjust access." }
        return "Applies on " + hosts.joined(separator: ", ") + "."
    }
}

struct PageSetupBanner<Actions: View>: View {
    let spec: (symbol: String, top: Color, bottom: Color)
    let title: String
    let subtitle: String
    var error: String? = nil
    var disabled = false
    let onTitle: () -> Void
    @ViewBuilder let actions: () -> Actions

    @Environment(\.colorScheme) private var colorScheme
    @State private var isTitleHovered = false

    var body: some View {
        VStack(spacing: 0) {
            HStack(spacing: 0) {
                ZStack {
                    RoundedRectangle(cornerRadius: 8, style: .continuous)
                        .fill(
                            LinearGradient(
                                colors: [spec.top, spec.bottom],
                                startPoint: .top,
                                endPoint: .bottom
                            )
                        )
                        .overlay {
                            RoundedRectangle(cornerRadius: 8, style: .continuous)
                                .strokeBorder(.white.opacity(colorScheme == .dark ? 0.16 : 0.28), lineWidth: 0.5)
                        }
                        .shadow(color: spec.bottom.opacity(0.22), radius: 2, y: 1)

                    Image(systemName: spec.symbol)
                        .font(.system(size: 15, weight: .semibold))
                        .foregroundStyle(.white)
                        .offset(x: spec.symbol == "play.fill" ? 1 : 0)
                }
                .frame(width: 32, height: 32)
                .accessibilityHidden(true)

                VStack(alignment: .leading, spacing: 2.5) {
                    Button(action: onTitle) {
                        HStack(spacing: 4) {
                            Text(title)
                                .font(.system(size: 13.5, weight: .semibold))
                                .foregroundStyle(.primary)
                                .lineLimit(1)

                            Image(systemName: "chevron.right")
                                .font(.system(size: 10.5, weight: .semibold))
                                .foregroundStyle(isTitleHovered ? .primary : .secondary)
                                .offset(y: 0.5)
                        }
                    }
                    .buttonStyle(.plain)
                    .disabled(disabled)
                    .onHover { isTitleHovered = $0 }

                    Text(error ?? subtitle)
                        .font(.system(size: 11.5, weight: .regular))
                        .foregroundStyle(error == nil ? Color.secondary : Color.red)
                        .lineLimit(1)
                        .truncationMode(.tail)
                }
                .padding(.leading, 12)

                Spacer(minLength: 14)

                actions()
            }
            .padding(.leading, 14)
            .padding(.trailing, 12)
            .frame(maxWidth: .infinity, maxHeight: .infinity)
            .background(colorScheme == .dark ? Color(nsColor: .windowBackgroundColor) : Color.white)

            Rectangle()
                .fill(colorScheme == .dark ? Color.white.opacity(0.10) : Color.black.opacity(0.08))
                .frame(height: 0.5)
        }
    }
}

struct PageSetupBannerButton: View {
    let title: String
    let prominent: Bool
    let disabled: Bool
    var height: CGFloat = 28
    var horizontalPadding: CGFloat = 16
    let action: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @State private var hovered = false

    var body: some View {
        Button(action: action) {
            Text(title)
                .font(.system(size: 13, weight: .medium))
                .foregroundStyle(prominent ? Color.white : Color.primary)
                .padding(.horizontal, horizontalPadding)
                .frame(height: height)
                .background {
                    Capsule().fill(backgroundColor)
                }
                .overlay {
                    if !prominent {
                        Capsule()
                            .strokeBorder(
                                colorScheme == .dark ? Color.white.opacity(0.08) : Color.black.opacity(0.04),
                                lineWidth: 0.5
                            )
                    }
                }
        }
        .buttonStyle(ExtensionBannerCapsulePressStyle())
        .disabled(disabled)
        .opacity(disabled ? 0.55 : 1.0)
        .onHover { hovered = $0 }
    }

    private var backgroundColor: Color {
        if prominent {
            let base = Color(red: 0.16, green: 0.49, blue: 0.98)
            return hovered ? base.opacity(0.90) : base
        } else {
            if colorScheme == .dark {
                return Color.white.opacity(hovered ? 0.18 : 0.13)
            } else {
                return Color.black.opacity(hovered ? 0.10 : 0.068)
            }
        }
    }
}

private struct ExtensionBannerCapsulePressStyle: ButtonStyle {
    func makeBody(configuration: Configuration) -> some View {
        configuration.label
            .brightness(configuration.isPressed ? -0.05 : 0)
            .scaleEffect(configuration.isPressed ? 0.98 : 1.0)
            .animation(.easeOut(duration: 0.08), value: configuration.isPressed)
    }
}

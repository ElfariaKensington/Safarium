import AppKit
import SwiftUI

struct NotifyMeBanner: View {
    static let height: CGFloat = 36

    /// Toolbar color the bar is derived from (`AdaptiveChromeTheme.sampledColor`).
    var toolbarColor: NSColor = .black
    var toolbarIsDark = true
    let task: NotifyMeTask
    let tasks: [NotifyMeTask]
    let error: String?
    let onDismiss: () -> Void
    let onSelect: (NotifyMeTask) -> Void
    let onEdit: () -> Void
    let onDelete: () -> Void

    private var subtitle: String {
        if let error { return error }
        if task.aiDestination != nil { return "AI checks · \(task.schedule.summary)" }
        return task.schedule.summary
    }

    /// The toolbar's hue at a fixed brightness: 0.28 under dark toolbars, 0.94 under light ones (a neutral toolbar
    /// gives exactly that gray; a tinted one gives a muted shade of its tint).
    static func surfaceColor(toolbar: NSColor, isDark: Bool) -> NSColor {
        let c = toolbar.usingColorSpace(.sRGB) ?? .black
        var h: CGFloat = 0, sat: CGFloat = 0, bri: CGFloat = 0, a: CGFloat = 0
        c.getHue(&h, saturation: &sat, brightness: &bri, alpha: &a)
        return NSColor(colorSpace: .sRGB, hue: h, saturation: sat * 0.6, brightness: isDark ? 0.28 : 0.94, alpha: 1)
    }

    var body: some View {
        VStack(spacing: 0) {
            HStack(spacing: 7) {
                Button(action: onDismiss) {
                    Image(systemName: "xmark")
                        .font(.system(size: 10, weight: .semibold))
                        .foregroundStyle(.secondary)
                        .frame(width: 24, height: 26)
                        .contentShape(Rectangle())
                }
                .buttonStyle(.plain)
                .accessibilityLabel("Dismiss Notify Me banner")
                .help("Dismiss Notify Me banner")

                NotifyMeBellBadge(size: 25)
                    .accessibilityHidden(true)

                Text(task.summary)
                    .font(.system(size: 12.5, weight: .semibold))
                    .lineLimit(1)
                    .help(task.summary)
                    .layoutPriority(1)

                if error != nil {
                    Image(systemName: "exclamationmark.circle.fill")
                        .font(.system(size: 11))
                        .foregroundStyle(.orange)
                        .accessibilityHidden(true)
                }
                Text(subtitle)
                    .font(.system(size: 11.5))
                    .foregroundStyle(.secondary)
                    .lineLimit(1)
                    .help(subtitle)

                Spacer(minLength: 3)

                if tasks.count > 1 {
                    Menu("\(tasks.count) Alerts") {
                        ForEach(tasks) { option in
                            Button { onSelect(option) } label: {
                                if option.id == task.id {
                                    Label(option.summary, systemImage: "checkmark")
                                } else {
                                    Text(option.summary)
                                }
                            }
                        }
                    }
                    .controlSize(.small)
                    .fixedSize()
                }

                PageSetupBannerButton(title: "Edit", prominent: true, disabled: false,
                                      height: 23, horizontalPadding: 12, action: onEdit)
                PageSetupBannerButton(title: "Delete", prominent: false, disabled: false,
                                      height: 23, horizontalPadding: 12, action: onDelete)
            }
            .padding(.leading, 5)
            .padding(.trailing, 9)
            .frame(maxWidth: .infinity, maxHeight: .infinity)
            .background(Color(nsColor: Self.surfaceColor(toolbar: toolbarColor, isDark: toolbarIsDark)))

            Rectangle()
                .fill(toolbarIsDark ? Color.white.opacity(0.10) : Color.black.opacity(0.08))
                .frame(height: 0.5)
        }
    }
}

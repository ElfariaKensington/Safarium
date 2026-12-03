import SwiftUI

struct NotifyMeBanner: View {
    static let height: CGFloat = 36

    let task: NotifyMeTask
    let tasks: [NotifyMeTask]
    let error: String?
    let onDismiss: () -> Void
    let onSelect: (NotifyMeTask) -> Void
    let onEdit: () -> Void
    let onDelete: () -> Void

    @Environment(\.colorScheme) private var colorScheme

    private var subtitle: String {
        if let error { return error }
        if task.aiDestination != nil { return "AI checks · \(task.schedule.summary)" }
        return task.schedule.summary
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

                Text(subtitle)
                    .font(.system(size: 11.5))
                    .foregroundStyle(error == nil ? Color.secondary : Color.red)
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
            .background(colorScheme == .dark ? Color(nsColor: .windowBackgroundColor) : Color.white)

            Rectangle()
                .fill(colorScheme == .dark ? Color.white.opacity(0.10) : Color.black.opacity(0.08))
                .frame(height: 0.5)
        }
    }
}
